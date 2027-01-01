/*
 * Copyright (C) 2027 by Thun Lu. All rights reserved.
 * Author: Thun Lu <thun.lu@zohomail.cn>
 * Repo:   https://github.com/thun-res/vlink
 *  _    __   __      _           __
 * | |  / /  / /     (_) ____    / /__
 * | | / /  / /     / / / __ \  / //_/
 * | |/ /  / /___  / / / / / / / ,<
 * |___/  /_____/ /_/ /_/ /_/ /_/|_|
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/**
 * @file time_synchronizer.h
 * @brief Multi-channel sliding-window message time synchronizer with exact and approximate policies.
 *
 * @details
 * @c TimeSynchronizer\<MsgsT...\> aligns messages arriving across two or more asynchronous streams
 * by their nanosecond timestamps and emits matched tuples to a user callback.  Type-independent
 * window indexing and matching live in @c TimeSynchronizerBase::Impl; the variadic template owns
 * per-channel contiguous slot pools in @c TimeSynchronizer::Impl for low-copy payload retention
 * without depending on transport headers.
 *
 * @par Matching policies
 *
 * | Policy                | Behaviour                                                                 |
 * | --------------------- | ------------------------------------------------------------------------- |
 * | @c kPolicyExact       | Emits tuples whose timestamps match identically across all channels.      |
 * | @c kPolicyApproximate | Pivot-based minimax-span matching bounded by optional @c max_interval_ns. |
 *
 * @par Payload retention and buffer reuse
 *
 * | Message category              | Lvalue / borrowed input          | Owned rvalue input        |
 * | ----------------------------- | -------------------------------- | ------------------------- |
 * | @c std::shared_ptr\<T\>       | Retains owner or clones borrowed | Moves owner or clones     |
 * | @c zerocopy::FastBuffer       | @c shallow_copy() handle retain  | @c move_copy() transfer   |
 * | Borrowing @c VLINK_ZEROCOPY   | Reuses slot buffer via deep copy | @c move_copy() transfer   |
 * | @c Bytes                      | Reuses slot buffer capacity      | Moves owned @c Bytes      |
 * | Value types (POD / Protobuf)  | Copies into recycled slot        | Moves into recycled slot  |
 *
 * @par Automatic timestamp extraction order
 * Automatic nanosecond timestamps must be integers.  Use a custom extractor for other units.
 * When @c push\<IndexT\>(msg) is called without an explicit timestamp and no custom extractor is
 * installed on that channel, the timestamp is resolved at compile time in the following order:
 *  -# Unwraps @c std::shared_ptr\<T\> (null pointers are rejected).
 *  -# @c vlink::Frame::timestamp and @c vlink::zerocopy::ProxyData::timestamp() (converted from
 *     microseconds to nanoseconds; negative values are rejected).
 *  -# @c msg.header.time_meas when non-zero, falling back to @c msg.header.time_pub.
 *     Zero is valid if no other timestamp field or method is available.
 *  -# @c msg.header.timestamp data member (negative signed values are rejected).
 *  -# @c msg.timestamp data member (negative signed values are rejected).
 *  -# @c msg.timestamp() member function (negative signed values are rejected).
 *
 * @par Thread safety
 * Every public method is thread-safe.  Payload retention and user callbacks run outside the
 * internal spin locks so concurrent producers on distinct channels do not contend on payload
 * copies or downstream fusion logic.  Subscriptions created by @c bind() synchronize against
 * @c ~TimeSynchronizer() via a shared lifecycle gate so destroying the synchronizer before its
 * upstream @c Subscriber instances never accesses dangling memory.  Callbacks from distinct producer
 * threads may overlap and may arrive out of timestamp order.
 *
 * @par Example
 * @code
 * vlink::TimeSynchronizer<vlink::zerocopy::CameraFrame, vlink::zerocopy::PointCloud, ImuSample> sync(
 *     16U, 15'000'000ULL,
 *     [](const auto& cam, const auto& lidar, const ImuSample& imu) {
 *       fuse(cam, lidar, imu);
 *     });
 *
 * sync.bind(cam_sub, lidar_sub, imu_sub);
 * @endcode
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "./bytes.h"
#include "./condition_variable.h"
#include "./functional.h"
#include "./logger.h"
#include "./macros.h"
#include "./memory_resource.h"
#include "./spin_lock.h"
#include "./traits.h"

namespace vlink {

struct Frame;

namespace zerocopy {
struct ProxyData;
}  // namespace zerocopy

/**
 * @class TimeSynchronizerBase
 * @brief Non-template sliding-window matching engine shared by @c TimeSynchronizer specialisations.
 *
 * @details
 * Encapsulates per-channel power-of-two timestamp ring buffers, preallocated minimax-span solver
 * state and cumulative counters behind an opaque @c Impl pointer.  Payload storage remains in
 * subclasses and is referenced through opaque @c void* slot pointers.
 */
class VLINK_EXPORT TimeSynchronizerBase {
 public:
  /**
   * @brief Timestamp alignment strategy across channels.
   */
  enum Policy : uint8_t {
    kPolicyExact = 0,        ///< Require identical timestamps across all channels.
    kPolicyApproximate = 1,  ///< Select non-reused tuples minimising @c max_ts @c - @c min_ts.
  };

  /**
   * @struct Config
   * @brief Configuration parameters for @c TimeSynchronizer construction.
   */
  struct VLINK_EXPORT Config final {
    /**
     * @brief Constructs default configuration (@c kPolicyApproximate, @c queue_size @c = @c 16).
     */
    Config() noexcept;

    /**
     * @brief Constructs a configuration with explicit policy, window size and span limit.
     *
     * @param _policy           Alignment policy.
     * @param _queue_size       Per-channel sliding-window capacity; must be @c >= @c 1.
     * @param _max_interval_ns  Maximum allowed tuple span in nanoseconds for @c kPolicyApproximate;
     *                          @c 0 disables the span cap.
     */
    explicit Config(Policy _policy, size_t _queue_size = 16U, uint64_t _max_interval_ns = 0U) noexcept;

    Policy policy{kPolicyApproximate};  ///< Alignment policy; defaults to @c kPolicyApproximate.
    size_t queue_size{16U};             ///< Per-channel sliding-window capacity (@c >= @c 1).
    uint64_t max_interval_ns{0U};       ///< Maximum tuple span in nanoseconds; @c 0 means unbounded.
  };

  /**
   * @struct Stats
   * @brief Point-in-time snapshot of synchronizer counters.
   */
  struct Stats final {
    uint64_t matched{0U};  ///< Cumulative number of synchronised tuples emitted.
    uint64_t dropped{0U};  ///< Cumulative number of messages evicted unmatched or on overflow.
  };

  /**
   * @brief Returns the active alignment policy.
   *
   * @return Configured @c Policy enumerator.
   */
  [[nodiscard]] Policy get_policy() const noexcept;

  /**
   * @brief Returns the number of synchronized input channels.
   *
   * @return Channel count (@c >= @c 2).
   */
  [[nodiscard]] size_t get_channel_count() const noexcept;

  /**
   * @brief Returns the per-channel sliding-window capacity.
   *
   * @return Maximum buffered messages per channel (@c >= @c 1).
   */
  [[nodiscard]] size_t get_queue_size() const noexcept;

  /**
   * @brief Returns the maximum allowed tuple span in nanoseconds.
   *
   * @return Maximum @c max_ts @c - @c min_ts in nanoseconds; @c 0 when unbounded.
   */
  [[nodiscard]] uint64_t get_max_interval_ns() const noexcept;

  /**
   * @brief Updates the maximum allowed tuple span in nanoseconds for @c kPolicyApproximate.
   *
   * @param max_interval_ns  New span limit in nanoseconds; @c 0 disables the limit.
   */
  void set_max_interval_ns(uint64_t max_interval_ns) noexcept;

  /**
   * @brief Sets a minimum inter-message period hint for @p channel under @c kPolicyApproximate.
   *
   * @details
   * When a channel's latest buffered message precedes the current pivot by @c gap and
   * @c lower_bound_ns @c >= @c 2 @c * @c gap, no subsequent message on that channel can be closer
   * to the pivot, allowing the tuple to emit immediately without waiting for the next sample.
   * For three or more channels this is a per-channel hint, not a guarantee of a globally optimal span.
   *
   * @param channel         Zero-based channel index.
   * @param lower_bound_ns  Minimum expected interval between consecutive messages in nanoseconds;
   *                        @c 0 disables early readiness on that channel.
   * @throws std::out_of_range when @p channel @c >= @c get_channel_count().
   */
  void set_inter_message_lower_bound(size_t channel, uint64_t lower_bound_ns);

  /**
   * @brief Returns the configured minimum inter-message period hint for @p channel.
   *
   * @param channel  Zero-based channel index.
   * @return Lower-bound interval in nanoseconds.
   * @throws std::out_of_range when @p channel @c >= @c get_channel_count().
   */
  [[nodiscard]] uint64_t get_inter_message_lower_bound(size_t channel) const;

  /**
   * @brief Returns the number of messages currently buffered in @p channel.
   *
   * @param channel  Zero-based channel index.
   * @return Buffered message count in @c [0, @c get_queue_size()].
   * @throws std::out_of_range when @p channel @c >= @c get_channel_count().
   */
  [[nodiscard]] size_t size(size_t channel) const;

  /**
   * @brief Reports whether all channels have zero buffered messages.
   *
   * @return @c true when every channel queue is empty.
   */
  [[nodiscard]] bool empty() const noexcept;

  /**
   * @brief Captures a thread-safe snapshot of match and drop counters.
   *
   * @return Populated @c Stats aggregate.
   */
  [[nodiscard]] Stats get_stats() const noexcept;

  /**
   * @brief Resets cumulative @c matched and @c dropped counters to zero.
   */
  void reset_stats() noexcept;

 protected:
  static constexpr size_t kInlineChannels{8U};
  static constexpr size_t kInlineMatchedSlots{16U};
  static constexpr size_t kInlineEvicted{16U};

  struct EvictedSlot final {
    size_t channel{0U};
    void* slot{nullptr};
  };

  struct VLINK_EXPORT DispatchPlan final {
    void* inline_matched[kInlineMatchedSlots]{};
    EvictedSlot inline_evicted[kInlineEvicted]{};
    void** overflow_matched{nullptr};
    EvictedSlot* overflow_evicted{nullptr};
    size_t matched_tuples{0U};
    size_t matched_capacity{0U};
    size_t evicted_count{0U};
    size_t evicted_capacity{0U};

    DispatchPlan() noexcept = default;

    ~DispatchPlan() noexcept;

    void reserve_matched(size_t slot_capacity, size_t live_slots);

    void reserve_evicted(size_t slot_capacity);

    void begin_tuple(size_t channel_count);

    void set_tuple_slot(size_t channel_count, size_t tuple_index, size_t channel, void* slot) noexcept;

    [[nodiscard]] void* get_tuple_slot(size_t channel_count, size_t tuple_index, size_t channel) const noexcept;

    void add_evicted(size_t channel, void* slot);

    [[nodiscard]] EvictedSlot get_evicted(size_t index) const noexcept;

   private:
    void release_overflow() const noexcept;

    VLINK_DISALLOW_COPY_AND_ASSIGN(DispatchPlan)
  };

  TimeSynchronizerBase(size_t channel_count, const Config& config);

  ~TimeSynchronizerBase() noexcept;

  void push_slot(size_t channel, uint64_t timestamp_ns, void*& slot, DispatchPlan& plan);

  void flush_slots(DispatchPlan& plan);

  void clear_slots(DispatchPlan& plan) noexcept;

  [[noreturn]] static void throw_invalid_channel_range();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;

  VLINK_DISALLOW_COPY_AND_ASSIGN(TimeSynchronizerBase)
};

/**
 * @class TimeSynchronizer
 * @brief Strongly-typed variadic message time synchronizer for two or more channels.
 *
 * @details
 * Recycles per-channel contiguous message slots inside @c Impl so steady-state delivery avoids
 * heap traffic, retains @c zerocopy::FastBuffer and owned @c std::shared_ptr payloads without
 * copying underlying buffers, clones borrowed @c std::shared_ptr zero-copy views safely via
 * @c MemoryResource, and reuses owned storage for @c Bytes and borrowing zero-copy value containers
 * across callbacks.
 *
 * @tparam MsgsT  Per-channel message types (@c sizeof...(MsgsT) @c >= @c 2).  Raw pointers are
 *                rejected at compile time because borrowed callback views cannot outlive delivery.
 *                Borrowing zero-copy values require a default constructor for owned copies.
 */
template <typename... MsgsT>
class TimeSynchronizer final : public TimeSynchronizerBase {
 public:
  static_assert(sizeof...(MsgsT) >= 2U, "TimeSynchronizer requires at least two message channels.");
  static_assert((!std::is_pointer_v<MsgsT> && ...),
                "TimeSynchronizer does not accept raw pointer message types; use value types or std::shared_ptr.");

  /**
   * @brief Number of synchronized channels fixed by the template argument list.
   */
  static constexpr size_t kChannelCount{sizeof...(MsgsT)};

  /**
   * @brief Resolves the message type of channel @p IndexT.
   *
   * @tparam IndexT  Zero-based channel index in @c [0, @c kChannelCount).
   */
  template <size_t IndexT>
  using MessageType = std::tuple_element_t<IndexT, std::tuple<MsgsT...>>;

  /**
   * @brief User callback invoked for every synchronized message tuple.
   */
  using Callback = Function<void(const MsgsT&...)>;

  /**
   * @brief Optional custom nanosecond timestamp extractor for channel @p IndexT.
   *
   * @tparam IndexT  Zero-based channel index.
   */
  template <size_t IndexT>
  using TimestampExtractor = Function<uint64_t(const MessageType<IndexT>&)>;

  /**
   * @brief Constructs an approximate-policy synchronizer with window size and span limit.
   *
   * @param queue_size       Per-channel sliding-window capacity; must be @c >= @c 1.  Default: @c 16.
   * @param max_interval_ns  Maximum allowed tuple span in nanoseconds; @c 0 disables the limit.
   * @param callback         Optional synchronized tuple callback.
   * @throws std::invalid_argument for a zero queue size or capacity overflow.
   */
  explicit TimeSynchronizer(size_t queue_size = 16U, uint64_t max_interval_ns = 0U, Callback&& callback = nullptr);

  /**
   * @brief Constructs a synchronizer from an explicit @c Config aggregate.
   *
   * @param config    Policy, queue size and span configuration.
   * @param callback  Optional synchronized tuple callback.
   * @throws std::invalid_argument for an invalid policy, zero queue size or capacity overflow.
   */
  explicit TimeSynchronizer(const Config& config, Callback&& callback = nullptr);

  /**
   * @brief Destroys the synchronizer, drains active @c bind() callbacks and releases pooled slots.
   *
   * @warning Destroy the synchronizer outside its own callbacks.
   */
  ~TimeSynchronizer() noexcept;

  /**
   * @brief Installs or replaces the synchronized tuple callback.
   *
   * @param callback  Callable receiving @c (const @c MsgsT&...); empty callable disables delivery.
   */
  void set_callback(Callback&& callback);

  /**
   * @brief Installs or clears a custom timestamp extractor for channel @p IndexT.
   *
   * @tparam IndexT    Zero-based channel index.
   * @param extractor  Callable returning the message timestamp in nanoseconds; empty restores
   *                   automatic compile-time field extraction.
   */
  template <size_t IndexT>
  void set_timestamp_extractor(TimestampExtractor<IndexT>&& extractor);

  /**
   * @brief Pushes a message with an explicit nanosecond timestamp into channel @p IndexT.
   *
   * @tparam IndexT       Zero-based channel index.
   * @tparam ArgT         Forwarded message reference convertible to @c MessageType\<IndexT\>.
   * @param timestamp_ns  Message timestamp in nanoseconds.
   * @param msg           Message payload; owned rvalues transfer storage when supported.
   * @return @c true when the message was accepted; @c false on null shared pointer or copy failure.
   */
  template <size_t IndexT, typename ArgT>
  bool push(uint64_t timestamp_ns, ArgT&& msg);

  /**
   * @brief Extracts the timestamp from @p msg and pushes it into channel @p IndexT.
   *
   * @tparam IndexT  Zero-based channel index.
   * @tparam ArgT    Forwarded message reference convertible to @c MessageType\<IndexT\>.
   * @param msg      Message payload carrying a built-in timestamp or covered by a custom extractor.
   * @return @c true when timestamp extraction and retention succeeded; @c false otherwise.
   */
  template <size_t IndexT, typename ArgT>
  bool push(ArgT&& msg);

  /**
   * @brief Subscribes all channels in order to @p subscribers via their @c listen() methods.
   *
   * @details
   * Compatible with @c vlink::Subscriber, @c vlink::SecuritySubscriber, @c vlink::Getter and any
   * user type exposing @c bool @c listen(Callable&&).  Stops at the first @c listen() failure and
   * activates delivery only after every listener was registered successfully.  Earlier registrations
   * remain inactive on failure. Replace single-use subscribers before retrying.
   *
   * @tparam SubscribersT  Per-channel subscriber types (@c sizeof...(SubscribersT) @c == @c kChannelCount).
   * @param subscribers    Subscriber instances corresponding to channels @c 0..kChannelCount-1.
   * @return @c true when every @c listen() call returned @c true.
   */
  template <typename... SubscribersT>
  bool bind(SubscribersT&... subscribers);

  /**
   * @brief Flushes pending approximate candidates without waiting for future samples.
   *
   * @details
   * Useful at end-of-stream (such as bag replay completion) to emit remaining tuples that satisfy
   * @c get_max_interval_ns().  Has no effect under @c kPolicyExact beyond already-matched entries.
   *
   * @return Number of synchronized tuples emitted during the flush.
   */
  size_t flush();

  /**
   * @brief Clears all buffered messages across every channel and releases held slot buffers.
   */
  void clear() noexcept;

 private:
  template <typename MsgT, typename ArgT>
  [[nodiscard]] static bool retain_into_slot(MsgT& dst, ArgT&& src);

  template <typename MsgT>
  static void scrub_recycled_slot(MsgT& slot) noexcept;

  template <typename MsgT>
  static void release_slot_buffers(MsgT& slot) noexcept;

  template <typename RawT>
  [[nodiscard]] static bool convert_raw_timestamp_ns(RawT raw, uint64_t& timestamp_ns) noexcept;

  [[nodiscard]] static bool convert_micros_to_ns(int64_t timestamp_us, uint64_t& timestamp_ns) noexcept;

  template <typename MsgT>
  [[nodiscard]] static bool extract_builtin_timestamp(const MsgT& msg, uint64_t& timestamp_ns);

  template <size_t... IndicesT>
  void preallocate_slots(std::index_sequence<IndicesT...>);

  template <size_t IndexT>
  void preallocate_channel_slots(size_t pool_capacity);

  template <size_t IndexT>
  [[nodiscard]] MessageType<IndexT>* try_pop_free_slot() noexcept;

  template <size_t IndexT, typename ArgT>
  [[nodiscard]] MessageType<IndexT>* allocate_retained_slot(ArgT&& msg);

  void recycle_evicted_slots(const DispatchPlan& plan) noexcept;

  template <size_t... IndicesT>
  void recycle_evicted_run(const DispatchPlan& plan, size_t channel, size_t begin, size_t end,
                           std::index_sequence<IndicesT...>) noexcept;

  template <size_t IndexT>
  void recycle_typed_evicted_run(const DispatchPlan& plan, size_t begin, size_t end) noexcept;

  template <size_t... IndicesT>
  void recycle_tuple_slots(const DispatchPlan& plan, size_t tuple_index, std::index_sequence<IndicesT...>) noexcept;

  template <size_t IndexT>
  void recycle_typed_slot(void* raw_slot) noexcept;

  template <size_t... IndicesT>
  void release_pooled_buffers_impl(std::index_sequence<IndicesT...>) noexcept;

  void execute_plan(const DispatchPlan& plan);

  template <size_t... IndicesT>
  void invoke_tuple(const DispatchPlan& plan, size_t tuple_index, const Callback& callback,
                    std::index_sequence<IndicesT...>);

  template <typename GatePtrT, size_t... IndicesT, typename... SubscribersT>
  bool bind_impl(const GatePtrT& gate, std::index_sequence<IndicesT...>, SubscribersT&... subscribers);

  struct Impl;
  std::unique_ptr<Impl> impl_;

  VLINK_DISALLOW_COPY_AND_ASSIGN(TimeSynchronizer)
};

////////////////////////////////////////////////////////////////
/// Details
////////////////////////////////////////////////////////////////

inline TimeSynchronizerBase::DispatchPlan::~DispatchPlan() noexcept {
  if VUNLIKELY (overflow_matched != nullptr || overflow_evicted != nullptr) {
    release_overflow();
  }
}

inline void* TimeSynchronizerBase::DispatchPlan::get_tuple_slot(size_t channel_count, size_t tuple_index,
                                                                size_t channel) const noexcept {
  const size_t idx = tuple_index * channel_count + channel;

  if VLIKELY (idx < kInlineMatchedSlots) {
    return inline_matched[idx];
  }

  return overflow_matched[idx - kInlineMatchedSlots];
}

inline TimeSynchronizerBase::EvictedSlot TimeSynchronizerBase::DispatchPlan::get_evicted(size_t index) const noexcept {
  if VLIKELY (index < kInlineEvicted) {
    return inline_evicted[index];
  }

  return overflow_evicted[index - kInlineEvicted];
}

/// @cond INTERNAL
template <typename T, typename = void>
struct TimeSyncIsBorrowingZerocopy : std::false_type {};

template <typename T>
struct TimeSyncIsBorrowingZerocopy<
    T, std::void_t<decltype(T::ZerocopyType::kZerocopyTypes), decltype(T::ZerocopyType::kMayBorrowWireData)>>
    : std::bool_constant<T::ZerocopyType::kZerocopyTypes && T::ZerocopyType::kMayBorrowWireData> {};

template <typename T, typename = void>
struct TimeSyncCanMoveZerocopy : std::false_type {};

template <typename T>
struct TimeSyncCanMoveZerocopy<
    T, std::void_t<decltype(static_cast<bool>(std::declval<const T&>().is_owner())),
                   decltype(static_cast<bool>(std::declval<T&>().move_copy(std::declval<T&>())))>> : std::true_type {};

template <typename T, typename = void>
struct TimeSyncIsSharedHandleZerocopy : std::false_type {};

template <typename T>
struct TimeSyncIsSharedHandleZerocopy<
    T, std::void_t<decltype(T::ZerocopyType::kZerocopyTypes), decltype(T::ZerocopyType::kMayBorrowWireData),
                   decltype(static_cast<bool>(std::declval<const T&>().is_valid())),
                   decltype(static_cast<bool>(std::declval<T&>().shallow_copy(std::declval<const T&>()))),
                   decltype(static_cast<bool>(std::declval<T&>().move_copy(std::declval<T&>()))),
                   decltype(std::declval<T&>().clear())>>
    : std::bool_constant<T::ZerocopyType::kZerocopyTypes && !T::ZerocopyType::kMayBorrowWireData> {};

template <typename T, typename = void>
struct TimeSyncHasHeaderTimestamp : std::false_type {};

template <typename T>
struct TimeSyncHasHeaderTimestamp<
    T, std::void_t<decltype(static_cast<uint64_t>(std::declval<const T&>().header.timestamp))>> : std::true_type {};

template <typename T, typename = void>
struct TimeSyncHasTimestampMethod : std::false_type {};

template <typename T>
struct TimeSyncHasTimestampMethod<T, std::void_t<decltype(static_cast<uint64_t>(std::declval<const T&>().timestamp()))>>
    : std::true_type {};

template <typename T, typename = void>
struct TimeSyncHasTimestampMember : std::false_type {};

template <typename T>
struct TimeSyncHasTimestampMember<T, std::void_t<decltype(static_cast<uint64_t>(std::declval<const T&>().timestamp))>>
    : std::bool_constant<!TimeSyncHasTimestampMethod<T>::value> {};

template <typename SyncT>
struct TimeSyncBindGate final {
  std::mutex mtx;
  ConditionVariable cv;
  size_t active{0U};
  SyncT* owner{nullptr};
};

template <typename MsgT>
struct TimeSyncChannelStorage final {
  static_assert(!TimeSyncIsBorrowingZerocopy<MsgT>::value || std::is_default_constructible_v<MsgT>,
                "Borrowing zero-copy values must be default constructible for deep_copy.");
  static constexpr bool kUseReceiveClear = []() {
    if constexpr (TimeSyncIsBorrowingZerocopy<MsgT>::value || TimeSyncIsSharedHandleZerocopy<MsgT>::value) {
      return MsgT::kEnableReceiveReuse;
    }

    return false;
  }();
  static constexpr bool kCanReset =
      kUseReceiveClear || std::is_trivially_copyable_v<MsgT> ||
      (std::is_nothrow_default_constructible_v<MsgT> && std::is_nothrow_move_assignable_v<MsgT>);

  alignas(64) SpinLock slot_lock;
  std::atomic_bool has_extractor{false};
  std::shared_ptr<const Function<uint64_t(const MsgT&)>> extractor;
  std::unique_ptr<MsgT[]> primary_slab;
  size_t primary_count{0U};
  std::vector<std::unique_ptr<MsgT>> overflow_slots;
  std::vector<MsgT*> free_slots;
};
/// @endcond

template <typename... MsgsT>
struct TimeSynchronizer<MsgsT...>::Impl final {
  SpinLock callback_lock;
  std::mutex bind_lock;
  std::tuple<TimeSyncChannelStorage<MsgsT>...> channels;
  std::shared_ptr<const Callback> callback;
  std::vector<std::shared_ptr<TimeSyncBindGate<TimeSynchronizer<MsgsT...>>>> bind_gates;
  bool closing{false};
};

template <typename... MsgsT>
inline TimeSynchronizer<MsgsT...>::TimeSynchronizer(size_t queue_size, uint64_t max_interval_ns, Callback&& callback)
    : TimeSynchronizer(Config(kPolicyApproximate, queue_size, max_interval_ns), std::move(callback)) {}

template <typename... MsgsT>
inline TimeSynchronizer<MsgsT...>::TimeSynchronizer(const Config& config, Callback&& callback)
    : TimeSynchronizerBase(kChannelCount, config), impl_(std::make_unique<Impl>()) {
  if (callback) {
    set_callback(std::move(callback));
  }

  preallocate_slots(std::make_index_sequence<kChannelCount>{});
}

template <typename... MsgsT>
inline TimeSynchronizer<MsgsT...>::~TimeSynchronizer() noexcept {
  {
    std::lock_guard guard(impl_->bind_lock);
    impl_->closing = true;
  }

  const auto& gates = impl_->bind_gates;

  for (const auto& gate : gates) {
    std::lock_guard lock(gate->mtx);
    gate->owner = nullptr;
  }

  for (const auto& gate : gates) {
    std::unique_lock lock(gate->mtx);
    gate->cv.wait(lock, [&gate]() { return gate->active == 0U; });
  }
}

template <typename... MsgsT>
inline void TimeSynchronizer<MsgsT...>::set_callback(Callback&& callback) {
  std::shared_ptr<const Callback> next =
      callback ? MemoryResource::make_shared<Callback>(std::move(callback)) : nullptr;

  SpinLockGuard guard(impl_->callback_lock);
  impl_->callback.swap(next);
}

template <typename... MsgsT>
template <size_t IndexT>
inline void TimeSynchronizer<MsgsT...>::set_timestamp_extractor(TimestampExtractor<IndexT>&& extractor) {
  static_assert(IndexT < kChannelCount, "Channel index out of range.");
  using ExtractFn = TimestampExtractor<IndexT>;

  std::shared_ptr<const ExtractFn> next =
      extractor ? MemoryResource::make_shared<ExtractFn>(std::move(extractor)) : nullptr;

  const bool active = next != nullptr;
  auto& ch = std::get<IndexT>(impl_->channels);
  SpinLockGuard guard(ch.slot_lock);
  ch.extractor.swap(next);
  ch.has_extractor.store(active, std::memory_order_release);
}

template <typename... MsgsT>
template <size_t IndexT, typename ArgT>
inline bool TimeSynchronizer<MsgsT...>::push(uint64_t timestamp_ns, ArgT&& msg) {
  static_assert(IndexT < kChannelCount, "Channel index out of range.");
  using Msg = MessageType<IndexT>;
  static_assert(std::is_constructible_v<Msg, ArgT> || std::is_assignable_v<Msg&, ArgT> ||
                    std::is_same_v<Traits::RemoveCvref<ArgT>, Msg>,
                "Argument type is incompatible with the target TimeSynchronizer channel.");

  Msg* slot = try_pop_free_slot<IndexT>();

  if VLIKELY (slot != nullptr) {
    auto recycle = [this](Msg* value) noexcept { recycle_typed_slot<IndexT>(value); };
    std::unique_ptr<Msg, decltype(recycle)> guard(slot, recycle);

    if VUNLIKELY (!retain_into_slot(*slot, std::forward<ArgT>(msg))) {
      return false;
    }

    guard.release();
  } else {
    slot = allocate_retained_slot<IndexT>(std::forward<ArgT>(msg));

    if VUNLIKELY (slot == nullptr) {
      return false;
    }
  }

  DispatchPlan plan;
  void* pending = slot;

  try {
    push_slot(IndexT, timestamp_ns, pending, plan);
  } catch (const std::exception&) {
    if (pending) {
      recycle_typed_slot<IndexT>(pending);
    }

    if (plan.evicted_count > 0U) {
      recycle_evicted_slots(plan);
    }

    for (size_t idx = 0U; idx < plan.matched_tuples; ++idx) {
      recycle_tuple_slots(plan, idx, std::make_index_sequence<kChannelCount>{});
    }

    throw;
  }

  execute_plan(plan);
  return true;
}

template <typename... MsgsT>
template <size_t IndexT, typename ArgT>
inline bool TimeSynchronizer<MsgsT...>::push(ArgT&& msg) {
  static_assert(IndexT < kChannelCount, "Channel index out of range.");
  using Msg = MessageType<IndexT>;
  static_assert(std::is_same_v<Traits::RemoveCvref<ArgT>, Msg> || std::is_convertible_v<const ArgT&, const Msg&>,
                "Argument type must match the target TimeSynchronizer channel.");

  if constexpr (Traits::IsSharedPtr<Msg>::value) {
    if VUNLIKELY (!msg) {
      return false;
    }
  }

  auto& ch = std::get<IndexT>(impl_->channels);
  uint64_t timestamp_ns = 0U;

  if (ch.has_extractor.load(std::memory_order_acquire)) {
    std::shared_ptr<const TimestampExtractor<IndexT>> custom_extractor;

    {
      SpinLockGuard guard(ch.slot_lock);
      custom_extractor = ch.extractor;
    }

    if VLIKELY (custom_extractor) {
      timestamp_ns = (*custom_extractor)(msg);
      return push<IndexT>(timestamp_ns, std::forward<ArgT>(msg));
    }
  }

  if VUNLIKELY (!extract_builtin_timestamp<Msg>(msg, timestamp_ns)) {
    VLOG_E_EVERY_MS(1000, "TimeSynchronizer: channel ", IndexT,
                    " requires a valid non-negative timestamp or set_timestamp_extractor().");
    return false;
  }

  return push<IndexT>(timestamp_ns, std::forward<ArgT>(msg));
}

template <typename... MsgsT>
template <typename... SubscribersT>
inline bool TimeSynchronizer<MsgsT...>::bind(SubscribersT&... subscribers) {
  static_assert(sizeof...(SubscribersT) == kChannelCount,
                "Subscriber count passed to TimeSynchronizer::bind() must equal kChannelCount.");

  auto gate = MemoryResource::make_shared<TimeSyncBindGate<TimeSynchronizer>>();

  if VUNLIKELY (!bind_impl(gate, std::make_index_sequence<kChannelCount>{}, subscribers...)) {
    return false;
  }

  std::lock_guard guard(impl_->bind_lock);

  if VUNLIKELY (impl_->closing) {
    return false;
  }

  impl_->bind_gates.push_back(gate);
  std::lock_guard lock(gate->mtx);
  gate->owner = this;
  return true;
}

template <typename... MsgsT>
inline size_t TimeSynchronizer<MsgsT...>::flush() {
  DispatchPlan plan;

  flush_slots(plan);
  execute_plan(plan);
  return plan.matched_tuples;
}

template <typename... MsgsT>
inline void TimeSynchronizer<MsgsT...>::clear() noexcept {
  for (;;) {
    DispatchPlan plan;
    clear_slots(plan);
    recycle_evicted_slots(plan);

    if (plan.evicted_count < kInlineEvicted) {
      break;
    }
  }

  release_pooled_buffers_impl(std::make_index_sequence<kChannelCount>{});
}

template <typename... MsgsT>
template <typename MsgT, typename ArgT>
inline bool TimeSynchronizer<MsgsT...>::retain_into_slot(MsgT& dst, ArgT&& src) {
  constexpr bool kIsMutableRvalue =
      !std::is_lvalue_reference_v<ArgT> && !std::is_const_v<std::remove_reference_t<ArgT>>;

  if constexpr (Traits::IsSharedPtr<MsgT>::value && std::is_null_pointer_v<Traits::RemoveCvref<ArgT>>) {
    return false;
  } else if constexpr (Traits::IsSharedPtr<MsgT>::value) {
    if VUNLIKELY (!src) {
      return false;
    }

    using RawElem = typename Traits::RemoveSharedPtr<MsgT>::Type;
    using Elem = std::remove_cv_t<RawElem>;

    if constexpr (TimeSyncIsBorrowingZerocopy<Elem>::value) {
      static_assert(std::is_same_v<Elem, typename Elem::ZerocopyType>,
                    "Declare VLINK_ZEROCOPY_TYPE on the concrete message class.");

      if constexpr (VLINK_HAS_MEMBER(Elem, is_owner())) {
        if VLIKELY (src->is_owner()) {
          dst = std::forward<ArgT>(src);
          return static_cast<bool>(dst);
        }
      }

      auto owned = MemoryResource::make_shared<Elem>();

      if VUNLIKELY (!owned || !owned->deep_copy(*src)) {
        return false;
      }

      dst = std::move(owned);
      return true;
    } else if constexpr (std::is_same_v<Elem, Frame>) {
      if (!src->data.is_owner() && !src->data.empty()) {
        if VUNLIKELY (src->data.is_ptr()) {
          return false;
        }

        auto owned = MemoryResource::make_shared<Elem>(*src);

        if VUNLIKELY (owned->data.real_size() != src->data.real_size()) {
          return false;
        }

        dst = std::move(owned);
      } else {
        dst = std::forward<ArgT>(src);
      }

      return true;
    } else if constexpr (std::is_same_v<Elem, Bytes>) {
      if VLIKELY (src->is_owner() || src->empty()) {
        dst = std::forward<ArgT>(src);
        return static_cast<bool>(dst);
      }

      if VUNLIKELY (src->is_ptr()) {
        return false;
      }

      dst = MemoryResource::make_shared<Bytes>(*src);
      return dst->real_size() == src->real_size();
    } else {
      dst = std::forward<ArgT>(src);
      return static_cast<bool>(dst);
    }
  } else if constexpr (std::is_same_v<MsgT, Frame>) {
    if VUNLIKELY (!retain_into_slot(dst.data, std::forward<ArgT>(src).data)) {
      return false;
    }

    dst.timestamp = src.timestamp;
    dst.url = std::forward<ArgT>(src).url;
    dst.ser_type = std::forward<ArgT>(src).ser_type;
    dst.schema_type = src.schema_type;
    dst.action_type = src.action_type;
    return true;
  } else if constexpr (std::is_same_v<MsgT, Bytes> && std::is_same_v<Traits::RemoveCvref<ArgT>, std::vector<uint8_t>>) {
    return retain_into_slot(dst, Bytes::shallow_copy(src.data(), src.size()));
  } else if constexpr (std::is_same_v<MsgT, Bytes>) {
    if constexpr (kIsMutableRvalue) {
      if (src.is_owner()) {
        dst = std::forward<ArgT>(src);
        return true;
      }
    }

    if (src.size() > 0U && src.offset() == 0U && dst.is_owner() && dst.offset() == 0U && src.size() <= dst.capacity()) {
      if VUNLIKELY (!dst.resize(src.size())) {
        return false;
      }

      std::memmove(dst.data(), src.data(), src.size());
      return true;
    }

    if VUNLIKELY (src.is_ptr()) {
      return false;
    }

    dst = src;
    return dst.real_size() == src.real_size();
  } else if constexpr (TimeSyncIsSharedHandleZerocopy<MsgT>::value) {
    static_assert(std::is_same_v<MsgT, typename MsgT::ZerocopyType>,
                  "Declare VLINK_ZEROCOPY_TYPE on the concrete message class.");

    if constexpr (kIsMutableRvalue) {
      if (src.is_valid()) {
        return dst.move_copy(src);
      }

      if VUNLIKELY (!dst.shallow_copy(src)) {
        return false;
      }

      src.clear();
      return true;
    } else {
      return dst.shallow_copy(src);
    }
  } else if constexpr (TimeSyncIsBorrowingZerocopy<MsgT>::value) {
    static_assert(std::is_same_v<MsgT, typename MsgT::ZerocopyType>,
                  "Declare VLINK_ZEROCOPY_TYPE on the concrete message class.");

    if constexpr (kIsMutableRvalue && TimeSyncCanMoveZerocopy<MsgT>::value) {
      if (src.is_owner()) {
        return dst.move_copy(src) && dst.is_owner();
      }
    }

    return dst.deep_copy(src);
  } else {
    dst = std::forward<ArgT>(src);
    return true;
  }
}

template <typename... MsgsT>
template <typename MsgT>
inline void TimeSynchronizer<MsgsT...>::scrub_recycled_slot(MsgT& slot) noexcept {
  if constexpr (Traits::IsSharedPtr<MsgT>::value) {
    slot.reset();
  } else if constexpr (TimeSyncIsSharedHandleZerocopy<MsgT>::value) {
    if constexpr (noexcept(slot.clear())) {
      slot.clear();
    }
  } else if constexpr (TimeSyncChannelStorage<MsgT>::kUseReceiveClear && VLINK_HAS_MEMBER(MsgT, is_owner())) {
    if constexpr (noexcept(!slot.is_owner())) {
      if VUNLIKELY (!slot.is_owner()) {
        MsgT::clear_received_value(slot);
      }
    }
  } else if constexpr (std::is_same_v<MsgT, Bytes>) {
    if VUNLIKELY (!slot.is_owner()) {
      slot.clear();
    }
  }
}

template <typename... MsgsT>
template <typename MsgT>
inline void TimeSynchronizer<MsgsT...>::release_slot_buffers(MsgT& slot) noexcept {
  if constexpr (Traits::IsSharedPtr<MsgT>::value) {
    slot.reset();
  } else if constexpr (std::is_same_v<MsgT, Bytes>) {
    slot.clear();
  } else if constexpr (TimeSyncChannelStorage<MsgT>::kUseReceiveClear) {
    MsgT::clear_received_value(slot);
  } else if constexpr (!std::is_trivially_copyable_v<MsgT>) {
    slot = MsgT{};
  }
}

template <typename... MsgsT>
template <typename RawT>
inline bool TimeSynchronizer<MsgsT...>::convert_raw_timestamp_ns(RawT raw, uint64_t& timestamp_ns) noexcept {
  if constexpr (!Traits::is_integer<RawT>()) {
    return false;
  } else {
    if constexpr (std::is_signed_v<RawT>) {
      if VUNLIKELY (raw < 0) {
        return false;
      }
    }

    timestamp_ns = static_cast<uint64_t>(raw);
    return true;
  }
}

template <typename... MsgsT>
inline bool TimeSynchronizer<MsgsT...>::convert_micros_to_ns(int64_t timestamp_us, uint64_t& timestamp_ns) noexcept {
  if VUNLIKELY (timestamp_us < 0) {
    return false;
  }

  const auto us = static_cast<uint64_t>(timestamp_us);
  static constexpr uint64_t kMaxMicros = ~static_cast<uint64_t>(0U) / 1000ULL;

  if VUNLIKELY (us > kMaxMicros) {
    return false;
  }

  timestamp_ns = us * 1000ULL;
  return true;
}

template <typename... MsgsT>
template <typename MsgT>
inline bool TimeSynchronizer<MsgsT...>::extract_builtin_timestamp(const MsgT& msg, uint64_t& timestamp_ns) {
  using CleanT = std::remove_cv_t<MsgT>;
  constexpr bool kHasTimeMeas = VLINK_HAS_MEMBER(const CleanT, header.time_meas);

  if constexpr (Traits::IsSharedPtr<CleanT>::value) {
    if VUNLIKELY (!msg) {
      return false;
    }

    using Element = std::remove_cv_t<typename Traits::RemoveSharedPtr<CleanT>::Type>;
    return extract_builtin_timestamp<Element>(*msg, timestamp_ns);
  } else if constexpr (std::is_same_v<CleanT, Frame>) {
    return convert_micros_to_ns(msg.timestamp, timestamp_ns);
  } else if constexpr (std::is_same_v<CleanT, zerocopy::ProxyData>) {
    return convert_micros_to_ns(msg.timestamp(), timestamp_ns);
  } else if constexpr (kHasTimeMeas) {
    if VUNLIKELY (!convert_raw_timestamp_ns(msg.header.time_meas, timestamp_ns)) {
      return false;
    }

    if (timestamp_ns != 0U) {
      return true;
    }

    if constexpr (VLINK_HAS_MEMBER(const CleanT, header.time_pub)) {
      return convert_raw_timestamp_ns(msg.header.time_pub, timestamp_ns);
    }
  }

  if constexpr (TimeSyncHasHeaderTimestamp<CleanT>::value) {
    return convert_raw_timestamp_ns(msg.header.timestamp, timestamp_ns);
  } else if constexpr (TimeSyncHasTimestampMember<CleanT>::value) {
    return convert_raw_timestamp_ns(msg.timestamp, timestamp_ns);
  } else if constexpr (TimeSyncHasTimestampMethod<CleanT>::value) {
    return convert_raw_timestamp_ns(msg.timestamp(), timestamp_ns);
  } else {
    (void)msg;
    (void)timestamp_ns;
    return kHasTimeMeas;
  }
}

template <typename... MsgsT>
template <size_t... IndicesT>
inline void TimeSynchronizer<MsgsT...>::preallocate_slots(std::index_sequence<IndicesT...>) {
  static constexpr size_t kExtraInFlightSlots = 4U;
  const size_t pool_capacity = get_queue_size() + kExtraInFlightSlots;
  (preallocate_channel_slots<IndicesT>(pool_capacity), ...);
}

template <typename... MsgsT>
template <size_t IndexT>
inline void TimeSynchronizer<MsgsT...>::preallocate_channel_slots(size_t pool_capacity) {
  using Msg = MessageType<IndexT>;
  auto& ch = std::get<IndexT>(impl_->channels);
  ch.free_slots.reserve(pool_capacity);

  if constexpr (std::is_default_constructible_v<Msg> && TimeSyncChannelStorage<Msg>::kCanReset) {
    ch.primary_slab = std::make_unique<Msg[]>(pool_capacity);
    ch.primary_count = pool_capacity;

    for (size_t i = pool_capacity; i > 0U; --i) {
      ch.free_slots.push_back(&ch.primary_slab[i - 1U]);
    }
  }
}

template <typename... MsgsT>
template <size_t IndexT>
inline typename TimeSynchronizer<MsgsT...>::template MessageType<IndexT>*
TimeSynchronizer<MsgsT...>::try_pop_free_slot() noexcept {
  auto& ch = std::get<IndexT>(impl_->channels);
  SpinLockGuard guard(ch.slot_lock);

  if VLIKELY (!ch.free_slots.empty()) {
    auto* slot = ch.free_slots.back();
    ch.free_slots.pop_back();
    return slot;
  }

  return nullptr;
}

template <typename... MsgsT>
template <size_t IndexT, typename ArgT>
inline typename TimeSynchronizer<MsgsT...>::template MessageType<IndexT>*
TimeSynchronizer<MsgsT...>::allocate_retained_slot(ArgT&& msg) {
  using Msg = MessageType<IndexT>;
  std::unique_ptr<Msg> extra;

  if constexpr (std::is_default_constructible_v<Msg>) {
    extra = std::make_unique<Msg>();

    if VUNLIKELY (!retain_into_slot(*extra, std::forward<ArgT>(msg))) {
      return nullptr;
    }
  } else {
    extra = std::make_unique<Msg>(std::forward<ArgT>(msg));
  }

  Msg* raw = extra.get();
  auto& ch = std::get<IndexT>(impl_->channels);
  SpinLockGuard guard(ch.slot_lock);
  ch.free_slots.reserve(ch.primary_count + ch.overflow_slots.size() + 1U);
  ch.overflow_slots.emplace_back(std::move(extra));
  return raw;
}

template <typename... MsgsT>
inline void TimeSynchronizer<MsgsT...>::recycle_evicted_slots(const DispatchPlan& plan) noexcept {
  size_t begin = 0U;

  while (begin < plan.evicted_count) {
    const size_t channel = plan.get_evicted(begin).channel;
    size_t end = begin + 1U;

    while (end < plan.evicted_count && plan.get_evicted(end).channel == channel) {
      ++end;
    }

    recycle_evicted_run(plan, channel, begin, end, std::make_index_sequence<kChannelCount>{});
    begin = end;
  }
}

template <typename... MsgsT>
template <size_t... IndicesT>
inline void TimeSynchronizer<MsgsT...>::recycle_evicted_run(const DispatchPlan& plan, size_t channel, size_t begin,
                                                            size_t end, std::index_sequence<IndicesT...>) noexcept {
  ((channel == IndicesT ? (recycle_typed_evicted_run<IndicesT>(plan, begin, end), 0) : 0), ...);
}

template <typename... MsgsT>
template <size_t IndexT>
inline void TimeSynchronizer<MsgsT...>::recycle_typed_evicted_run(const DispatchPlan& plan, size_t begin,
                                                                  size_t end) noexcept {
  using Msg = MessageType<IndexT>;

  for (size_t i = begin; i < end; ++i) {
    scrub_recycled_slot(*static_cast<Msg*>(plan.get_evicted(i).slot));
  }

  auto& ch = std::get<IndexT>(impl_->channels);
  SpinLockGuard guard(ch.slot_lock);

  for (size_t i = begin; i < end; ++i) {
    ch.free_slots.push_back(static_cast<Msg*>(plan.get_evicted(i).slot));
  }
}

template <typename... MsgsT>
template <size_t... IndicesT>
inline void TimeSynchronizer<MsgsT...>::recycle_tuple_slots(const DispatchPlan& plan, size_t tuple_index,
                                                            std::index_sequence<IndicesT...>) noexcept {
  (recycle_typed_slot<IndicesT>(plan.get_tuple_slot(kChannelCount, tuple_index, IndicesT)), ...);
}

template <typename... MsgsT>
template <size_t IndexT>
inline void TimeSynchronizer<MsgsT...>::recycle_typed_slot(void* raw_slot) noexcept {
  using Msg = MessageType<IndexT>;
  auto* slot = static_cast<Msg*>(raw_slot);

  scrub_recycled_slot(*slot);

  auto& ch = std::get<IndexT>(impl_->channels);
  SpinLockGuard guard(ch.slot_lock);
  ch.free_slots.push_back(slot);
}

template <typename... MsgsT>
template <size_t... IndicesT>
inline void TimeSynchronizer<MsgsT...>::release_pooled_buffers_impl(std::index_sequence<IndicesT...>) noexcept {
  (
      [this]() noexcept {
        using Storage = TimeSyncChannelStorage<MessageType<IndicesT>>;

        if constexpr (std::is_trivially_copyable_v<MessageType<IndicesT>> && !Storage::kUseReceiveClear) {
          return;
        }

        auto& ch = std::get<IndicesT>(impl_->channels);
        std::unique_lock lock(ch.slot_lock);

        if constexpr (!Storage::kCanReset) {
          if (ch.free_slots.size() == ch.overflow_slots.size()) {
            ch.free_slots.clear();
            auto retired = std::move(ch.overflow_slots);
            lock.unlock();
            return;
          }
        }

        for (size_t i = ch.free_slots.size(); i > 0U;) {
          auto* slot = ch.free_slots[--i];
          ch.free_slots[i] = ch.free_slots.back();
          ch.free_slots.pop_back();

          if constexpr (Storage::kCanReset) {
            lock.unlock();
            release_slot_buffers(*slot);
            lock.lock();
            i = std::min(i, ch.free_slots.size());
            ch.free_slots.push_back(slot);
          } else {
            auto& slots = ch.overflow_slots;
            auto it = std::find_if(slots.begin(), slots.end(), [slot](const auto& p) { return p.get() == slot; });
            auto retired = std::move(*it);
            *it = std::move(slots.back());
            slots.pop_back();
            lock.unlock();
            retired.reset();
            lock.lock();
            i = std::min(i, ch.free_slots.size());
          }
        }
      }(),
      ...);
}

template <typename... MsgsT>
inline void TimeSynchronizer<MsgsT...>::execute_plan(const DispatchPlan& plan) {
  if (plan.evicted_count > 0U) {
    recycle_evicted_slots(plan);
  }

  if VLIKELY (plan.matched_tuples == 0U) {
    return;
  }

  struct RecycleGuard final {
    TimeSynchronizer& owner;
    const DispatchPlan& plan;
    size_t next{0U};

    ~RecycleGuard() {
      for (size_t i = next; i < plan.matched_tuples; ++i) {
        owner.recycle_tuple_slots(plan, i, std::make_index_sequence<kChannelCount>{});
      }
    }
  } guard{*this, plan};

  std::shared_ptr<const Callback> target_callback;

  {
    SpinLockGuard lock(impl_->callback_lock);
    target_callback = impl_->callback;
  }

  if VUNLIKELY (target_callback == nullptr) {
    return;
  }

  for (size_t t = 0U; t < plan.matched_tuples; ++t) {
    invoke_tuple(plan, t, *target_callback, std::make_index_sequence<kChannelCount>{});
    recycle_tuple_slots(plan, t, std::make_index_sequence<kChannelCount>{});
    guard.next = t + 1U;
  }
}

template <typename... MsgsT>
template <size_t... IndicesT>
inline void TimeSynchronizer<MsgsT...>::invoke_tuple(const DispatchPlan& plan, size_t tuple_index,
                                                     const Callback& callback, std::index_sequence<IndicesT...>) {
  callback(*static_cast<const MessageType<IndicesT>*>(plan.get_tuple_slot(kChannelCount, tuple_index, IndicesT))...);
}

template <typename... MsgsT>
template <typename GatePtrT, size_t... IndicesT, typename... SubscribersT>
inline bool TimeSynchronizer<MsgsT...>::bind_impl(const GatePtrT& gate, std::index_sequence<IndicesT...>,
                                                  SubscribersT&... subscribers) {
  return (subscribers.listen([gate](const MessageType<IndicesT>& msg) {
    std::unique_lock lock(gate->mtx);
    auto* owner = gate->owner;

    if VUNLIKELY (!owner) {
      return;
    }

    ++gate->active;
    lock.unlock();

    struct Guard final {
      TimeSyncBindGate<TimeSynchronizer>& gate;

      ~Guard() {
        std::lock_guard lock(gate.mtx);

        if VUNLIKELY (--gate.active == 0U && !gate.owner) {
          gate.cv.notify_one();
        }
      }
    };

    Guard guard{*gate};
    (void)owner->template push<IndicesT>(msg);
  }) && ...);
}

}  // namespace vlink
