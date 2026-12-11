/*
 * Copyright (C) 2026 by Thun Lu. All rights reserved.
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
 * @file component.h
 * @brief Cyber RT-inspired declarative message-driven module base class (@c LauncherComponent).
 *
 * @details
 * @c vlink::LauncherComponent\<Msg0T, AuxMsgT...\> eliminates boilerplate @c Subscriber setup,
 * @c ctx.resolve_url() remapping, single-flight serialization (strand) across @c Mode::kMulti
 * worker pools, @c latest_only drop-oldest back-pressure, and graceful teardown draining.
 * Type-independent synchronization, batch draining, and lifecycle logic live out-of-line in
 * @c vlink::LauncherComponentBase (@c launcher_component.cc) to minimize template bloat.
 *
 * @par Architecture Diagram
 * @code
 *  +-------------------------------------------------------------------+
 *  |                LauncherComponent<Msg0T, AuxMsgT...>               |
 *  |  Primary (Msg0T)  --> Fixed Ring Buffer (latest_only / max_queue) |
 *  |  Aux (AuxMsgT...) --> Decoupled Atomic Snapshot                   |
 *  |                                |                                  |
 *  |                                v                                  |
 *  |  LauncherComponentBase::Impl (Single-Flight Strand + 8-Batch)     |
 *  |                                |                                  |
 *  |                                v                                  |
 *  |               on_proc(ctx, msg0, aux0, aux1, ...)                 |
 *  +-------------------------------------------------------------------+
 * @endcode
 *
 * @par Back-Pressure Modes
 * | Setting            | Behaviour                                                            |
 * | ------------------ | -------------------------------------------------------------------- |
 * | @c latest_only=on  | Keeps only the newest primary sample; older unread samples drop O(1) |
 * | @c latest_only=off | Fixed FIFO ring of @c max_queue samples; overflows evict oldest      |
 *
 * @see module.h, scheduler.h, launcher.h, ../launcher_api.h
 */

#pragma once

#include <array>
#include <cstdint>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "../../base/bytes.h"
#include "../../base/macros.h"
#include "../../subscriber.h"
#include "./module.h"

namespace vlink {

struct ComponentDrainRunner;

/**
 * @class LauncherComponentBase
 * @brief Non-template PIMPL base encapsulating strand synchronization, batching, and teardown for @c LauncherComponent.
 */
class VLINK_LAUNCHER_API_EXPORT LauncherComponentBase : public LauncherModule {
 public:
  /**
   * @brief Destroys the component base.
   */
  ~LauncherComponentBase() override;

  /**
   * @brief Resolves channel URLs and back-pressure parameters, then invokes @c on_component_init().
   *
   * @param ctx  Module execution context.
   * @return @c true on success.
   */
  bool on_init(LauncherContext& ctx) final;

  /**
   * @brief Allocates the bounded strand state, invokes @c on_component_start(), and opens subscribers.
   *
   * @param ctx  Module execution context.
   * @return @c true on success.
   */
  bool on_start(LauncherContext& ctx) final;

  /**
   * @brief Tears down subscribers, drains in-flight @c on_proc() calls, and invokes @c on_component_stop().
   *
   * @param ctx  Module execution context.
   */
  void on_stop(LauncherContext& ctx) final;

  /**
   * @brief Returns the resolved URL for a specific channel index.
   *
   * @param index  Zero-based channel index (@c 0 is primary; @c 1.. are auxiliary).
   * @return Const reference to the resolved URL.
   */
  [[nodiscard]] const std::string& channel_url(size_t index) const noexcept;

  /**
   * @brief Returns the total number of @c on_proc() invocations completed since @c on_start().
   *
   * @return Completed message count.
   */
  [[nodiscard]] uint64_t processed_count() const noexcept;

  /**
   * @brief Returns the total number of primary samples dropped due to back-pressure or shutdown since @c on_start().
   *
   * @return Dropped message count.
   */
  [[nodiscard]] uint64_t dropped_count() const noexcept;

 protected:
  struct StrandState;

  using SlotWriteFn = void (*)(void* user_data, size_t slot, bool overwrite);

  LauncherComponentBase(std::vector<std::string> default_channels, uint16_t dispatch_priority, bool latest_only,
                        size_t max_queue_size);

  /**
   * @brief Optional derived-class initialization hook invoked after channel resolution.
   *
   * @param ctx  Module execution context.
   * @return @c true on success.
   */
  virtual bool on_component_init(LauncherContext& ctx);

  /**
   * @brief Optional derived-class start hook invoked before subscribers begin delivering messages.
   *
   * @param ctx  Module execution context.
   * @return @c true on success.
   */
  virtual bool on_component_start(LauncherContext& ctx);

  /**
   * @brief Optional derived-class stop hook invoked after subscribers are closed and drained.
   *
   * @param ctx  Module execution context.
   */
  virtual void on_component_stop(LauncherContext& ctx);

  virtual void on_channels_resolved(const std::vector<std::string>& channels);

  virtual void init_ring(size_t capacity) = 0;

  virtual bool setup_subscribers(const std::shared_ptr<StrandState>& st) = 0;

  virtual void reset_subscribers() = 0;

  virtual void take_slot_locked(size_t slot) = 0;

  virtual void invoke_active_slot(LauncherContext& ctx) = 0;

  virtual void reset_active_slot() = 0;

  virtual std::shared_ptr<void> detach_ring_locked(size_t head, size_t count, size_t capacity) = 0;

  [[nodiscard]] LauncherContext* context_ptr() const noexcept;

  void log_subscriber_error(std::string_view stage, std::string_view url) const;

  [[nodiscard]] static bool is_strand_active(const std::shared_ptr<StrandState>& st) noexcept;

  static void store_aux_sample(const std::shared_ptr<StrandState>& st, size_t aux_idx,
                               std::shared_ptr<const void> sample) noexcept;

  [[nodiscard]] static bool capture_aux_samples(const std::shared_ptr<StrandState>& st, uint32_t required_mask,
                                                std::shared_ptr<const void>* out_slots, size_t aux_count) noexcept;

  static void enqueue_primary(const std::shared_ptr<StrandState>& st, void* user_data, SlotWriteFn write_fn);

  bool teardown_strand(bool wait_forever = false);

 private:
  friend struct ComponentDrainRunner;

  static void drop_pending_in_strand(const std::shared_ptr<StrandState>& st) noexcept;

  static void drain_batch(const std::shared_ptr<StrandState>& st);

  struct Impl;
  std::unique_ptr<Impl> impl_;

  VLINK_DISALLOW_COPY_AND_ASSIGN(LauncherComponentBase)
};

/**
 * @class LauncherComponent
 * @brief Declarative multi-channel message-driven @c LauncherModule base class.
 *
 * @tparam Msg0T    Primary trigger message type (must be an owning value type, not a raw view pointer).
 * @tparam AuxMsgT  Zero or more auxiliary message types whose latest sample is fused with @p Msg0T.
 */
template <typename Msg0T, typename... AuxMsgT>
class LauncherComponent : public LauncherComponentBase {
  static_assert(!std::is_pointer_v<Msg0T> && (!std::is_pointer_v<AuxMsgT> && ...),
                "LauncherComponent requires owning message types (e.g. vlink::Bytes, std::string, or object types); "
                "raw view pointers cannot safely cross asynchronous scheduler boundaries.");
  static_assert(sizeof...(AuxMsgT) <= 31U, "LauncherComponent supports at most 31 auxiliary channels.");

 public:
  static constexpr size_t kChannelCount = 1U + sizeof...(AuxMsgT);

  /**
   * @brief Constructs a component with default channel URLs, priority, and back-pressure settings.
   *
   * @param default_channels  Default topic URLs (overridable via @c params.channels or single-channel @c
   * params.channel).
   * @param dispatch_priority Dispatch priority (@c kNoPriority inherits module priority).
   * @param latest_only       When @c true, overwrites the buffered primary sample on backlog.
   * @param max_queue_size    Maximum buffered primary samples (default @c 64).
   */
  explicit LauncherComponent(std::array<std::string, kChannelCount> default_channels = {},
                             uint16_t dispatch_priority = MessageLoop::kNoPriority, bool latest_only = false,
                             size_t max_queue_size = 64U);

  /**
   * @brief Destroys the component after ensuring subscribers and in-flight dispatches are torn down.
   */
  ~LauncherComponent() override;

  /**
   * @brief Returns all resolved channel URLs after @c ctx.resolve_url() remapping.
   *
   * @return Const reference to the resolved URL array.
   */
  [[nodiscard]] const std::array<std::string, kChannelCount>& resolved_channels() const noexcept;

 protected:
  /**
   * @brief Single-flight message callback invoked on the module scheduler when a primary sample arrives.
   *
   * @param ctx   Module execution context.
   * @param msg0  Primary channel message.
   * @param aux   Latest fused samples from auxiliary channels.
   */
  virtual void on_proc(LauncherContext& ctx, const Msg0T& msg0, const AuxMsgT&... aux) = 0;

 private:
  static constexpr size_t kAuxCount = sizeof...(AuxMsgT);
  static constexpr uint32_t kAllAuxReadyMask = (kAuxCount == 0U) ? 0U : ((uint32_t{1} << kAuxCount) - 1U);

  using AuxArray = std::array<std::shared_ptr<const void>, kAuxCount>;

  struct PendingItem final {
    Msg0T primary{};
    AuxArray aux{};
  };

  struct PrimaryWriteArgs final {
    LauncherComponent* self;
    PendingItem incoming;
    PendingItem evicted;
  };

  template <typename T>
  static T copy_owned(const T& msg);

  template <typename T>
  static std::shared_ptr<const void> make_aux_snapshot(const T& msg);

  void on_channels_resolved(const std::vector<std::string>& channels) final;

  void init_ring(size_t capacity) final;

  bool setup_subscribers(const std::shared_ptr<StrandState>& st) final;

  void reset_subscribers() final;

  void take_slot_locked(size_t slot) final;

  void invoke_active_slot(LauncherContext& ctx) final;

  void reset_active_slot() final;

  std::shared_ptr<void> detach_ring_locked(size_t head, size_t count, size_t capacity) final;

  template <size_t... IndicesT>
  void dispatch_tuple(LauncherContext& ctx, const Msg0T& msg0, const AuxArray& aux, std::index_sequence<IndicesT...>);

  template <size_t IdxT, typename AuxT>
  bool setup_one_aux(const std::shared_ptr<StrandState>& st);

  template <size_t... IndicesT>
  bool setup_aux_subscribers(const std::shared_ptr<StrandState>& st, std::index_sequence<IndicesT...>);

  static void write_primary_slot(void* raw_args, size_t slot, bool overwrite);

  bool setup_primary_subscriber(const std::shared_ptr<StrandState>& st);

  template <size_t... IndicesT>
  void reset_aux_subs(std::index_sequence<IndicesT...>);

  std::array<std::string, kChannelCount> resolved_channels_;
  std::vector<PendingItem> ring_;
  PendingItem active_item_{};
  std::unique_ptr<Subscriber<Msg0T>> primary_sub_;
  std::tuple<std::unique_ptr<Subscriber<AuxMsgT>>...> aux_subs_;
};

////////////////////////////////////////////////////////////////
/// Details
////////////////////////////////////////////////////////////////

template <typename Msg0T, typename... AuxMsgT>
inline LauncherComponent<Msg0T, AuxMsgT...>::LauncherComponent(std::array<std::string, kChannelCount> default_channels,
                                                               uint16_t dispatch_priority, bool latest_only,
                                                               size_t max_queue_size)
    : LauncherComponentBase(std::vector<std::string>(std::make_move_iterator(default_channels.begin()),
                                                     std::make_move_iterator(default_channels.end())),
                            dispatch_priority, latest_only, max_queue_size) {}

template <typename Msg0T, typename... AuxMsgT>
inline LauncherComponent<Msg0T, AuxMsgT...>::~LauncherComponent() {
  (void)teardown_strand(true);
}

template <typename Msg0T, typename... AuxMsgT>
inline const std::array<std::string, LauncherComponent<Msg0T, AuxMsgT...>::kChannelCount>&
LauncherComponent<Msg0T, AuxMsgT...>::resolved_channels() const noexcept {
  return resolved_channels_;
}

template <typename Msg0T, typename... AuxMsgT>
template <typename T>
inline T LauncherComponent<Msg0T, AuxMsgT...>::copy_owned(const T& msg) {
  if constexpr (std::is_same_v<T, Bytes>) {
    return Bytes::deep_copy(msg.data(), msg.size());
  } else {
    return msg;
  }
}

template <typename Msg0T, typename... AuxMsgT>
template <typename T>
inline std::shared_ptr<const void> LauncherComponent<Msg0T, AuxMsgT...>::make_aux_snapshot(const T& msg) {
  if constexpr (std::is_same_v<T, Bytes>) {
    return std::make_shared<const Bytes>(Bytes::deep_copy(msg.data(), msg.size()));
  } else {
    return std::make_shared<const T>(msg);
  }
}

template <typename Msg0T, typename... AuxMsgT>
inline void LauncherComponent<Msg0T, AuxMsgT...>::on_channels_resolved(const std::vector<std::string>& channels) {
  for (size_t i = 0; i < kChannelCount && i < channels.size(); ++i) {
    resolved_channels_[i] = channels[i];
  }
}

template <typename Msg0T, typename... AuxMsgT>
inline void LauncherComponent<Msg0T, AuxMsgT...>::init_ring(size_t capacity) {
  ring_.clear();
  ring_.resize(capacity);
}

template <typename Msg0T, typename... AuxMsgT>
inline bool LauncherComponent<Msg0T, AuxMsgT...>::setup_subscribers(const std::shared_ptr<StrandState>& st) {
  return setup_aux_subscribers(st, std::index_sequence_for<AuxMsgT...>{}) && setup_primary_subscriber(st);
}

template <typename Msg0T, typename... AuxMsgT>
inline void LauncherComponent<Msg0T, AuxMsgT...>::reset_subscribers() {
  primary_sub_.reset();
  reset_aux_subs(std::index_sequence_for<AuxMsgT...>{});
}

template <typename Msg0T, typename... AuxMsgT>
inline void LauncherComponent<Msg0T, AuxMsgT...>::take_slot_locked(size_t slot) {
  active_item_ = std::move(ring_[slot]);
  ring_[slot] = PendingItem{};
}

template <typename Msg0T, typename... AuxMsgT>
inline void LauncherComponent<Msg0T, AuxMsgT...>::invoke_active_slot(LauncherContext& ctx) {
  dispatch_tuple(ctx, active_item_.primary, active_item_.aux, std::index_sequence_for<AuxMsgT...>{});
}

template <typename Msg0T, typename... AuxMsgT>
inline void LauncherComponent<Msg0T, AuxMsgT...>::reset_active_slot() {
  active_item_ = PendingItem{};
}

template <typename Msg0T, typename... AuxMsgT>
inline std::shared_ptr<void> LauncherComponent<Msg0T, AuxMsgT...>::detach_ring_locked(size_t head, size_t count,
                                                                                      size_t capacity) {
  auto discarded = std::make_shared<std::vector<PendingItem>>();
  discarded->reserve(count);

  for (size_t i = 0; i < count; ++i) {
    const size_t pos = (head + i) % capacity;
    discarded->push_back(std::move(ring_[pos]));
    ring_[pos] = PendingItem{};
  }

  return discarded;
}

template <typename Msg0T, typename... AuxMsgT>
template <size_t... IndicesT>
inline void LauncherComponent<Msg0T, AuxMsgT...>::dispatch_tuple(LauncherContext& ctx, const Msg0T& msg0,
                                                                 const AuxArray& aux,
                                                                 std::index_sequence<IndicesT...>) {
  on_proc(ctx, msg0, (*static_cast<const AuxMsgT*>(aux[IndicesT].get()))...);
}

template <typename Msg0T, typename... AuxMsgT>
template <size_t IdxT, typename AuxT>
inline bool LauncherComponent<Msg0T, AuxMsgT...>::setup_one_aux(const std::shared_ptr<StrandState>& st) {
  const std::string& url = resolved_channels_[1U + IdxT];
  auto sub = std::make_unique<Subscriber<AuxT>>(url);

  if VUNLIKELY (!sub->has_inited()) {
    log_subscriber_error("Failed to init aux subscriber", url);
    return false;
  }

  sub->set_safety_quit(true);
  const bool ok = sub->listen([st](const AuxT& msg) {
    if VUNLIKELY (!is_strand_active(st)) {
      return;
    }

    store_aux_sample(st, IdxT, make_aux_snapshot(msg));
  });

  if VUNLIKELY (!ok) {
    log_subscriber_error("Failed to listen on aux channel", url);
    return false;
  }

  std::get<IdxT>(aux_subs_) = std::move(sub);
  return true;
}

template <typename Msg0T, typename... AuxMsgT>
template <size_t... IndicesT>
inline bool LauncherComponent<Msg0T, AuxMsgT...>::setup_aux_subscribers(const std::shared_ptr<StrandState>& st,
                                                                        std::index_sequence<IndicesT...>) {
  return (setup_one_aux<IndicesT, AuxMsgT>(st) && ...);
}

template <typename Msg0T, typename... AuxMsgT>
inline void LauncherComponent<Msg0T, AuxMsgT...>::write_primary_slot(void* raw_args, size_t slot, bool overwrite) {
  auto* args = static_cast<PrimaryWriteArgs*>(raw_args);

  if (overwrite) {
    args->evicted = std::move(args->self->ring_[slot]);
  }

  args->self->ring_[slot] = std::move(args->incoming);
}

template <typename Msg0T, typename... AuxMsgT>
inline bool LauncherComponent<Msg0T, AuxMsgT...>::setup_primary_subscriber(const std::shared_ptr<StrandState>& st) {
  const std::string& url = resolved_channels_[0U];
  auto sub = std::make_unique<Subscriber<Msg0T>>(url);

  if VUNLIKELY (!sub->has_inited()) {
    log_subscriber_error("Failed to init primary subscriber", url);
    return false;
  }

  sub->set_safety_quit(true);
  const bool ok = sub->listen([this, st](const Msg0T& msg) {
    if VUNLIKELY (!is_strand_active(st)) {
      return;
    }

    AuxArray aux_copy;

    if constexpr (kAuxCount > 0U) {
      if VUNLIKELY (!capture_aux_samples(st, kAllAuxReadyMask, aux_copy.data(), kAuxCount)) {
        return;
      }
    }

    PrimaryWriteArgs args{this, PendingItem{copy_owned(msg), std::move(aux_copy)}, PendingItem{}};
    enqueue_primary(st, &args, &LauncherComponent::write_primary_slot);
  });

  if VUNLIKELY (!ok) {
    log_subscriber_error("Failed to listen on primary channel", url);
    return false;
  }

  primary_sub_ = std::move(sub);
  return true;
}

template <typename Msg0T, typename... AuxMsgT>
template <size_t... IndicesT>
inline void LauncherComponent<Msg0T, AuxMsgT...>::reset_aux_subs(std::index_sequence<IndicesT...>) {
  (std::get<IndicesT>(aux_subs_).reset(), ...);
}

}  // namespace vlink
