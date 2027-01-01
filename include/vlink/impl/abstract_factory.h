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
 * @file abstract_factory.h
 * @brief Topic-scoped registration store that fans transport callbacks across @c NodeImpl peers.
 *
 * @details
 * This is an internal implementation header used by the public VLink node templates
 * (@c Publisher, @c Subscriber, @c Client, @c Server, @c Setter, @c Getter); it should not
 * be included directly by application code.  The header introduces two co-operating
 * class templates that let several @c NodeImpl instances bound to the same logical
 * topic share one registration record:
 *
 * - @c AbstractObject -- a per-topic record that owns the set of registered
 *   @c NodeImpl pointers together with six callback dictionaries (server connect,
 *   subscriber connect, request/response, serialised message, intra-process message
 *   and transport status).
 * - @c AbstractFactory -- a thread-safe map keyed on @c FilterT (commonly the
 *   topic URL string) that lazily creates an @c AbstractObject for each key and
 *   reuses it via a cached @c std::weak_ptr until the last owner releases it.
 *
 * @par Registration flow
 * @code
 *                    +----------------------+
 *                    | AbstractFactory<K>   |
 *                    |  map<K, weak_ptr<O>> |
 *                    +----------+-----------+
 *                               | get_object<O>(key)
 *                               v
 *                    +----------------------+
 *                    |  AbstractObject<K>   |
 *                    |  ImplList            |
 *                    |  ConnectCallbackMap  |
 *                    |  MsgCallbackMap ...  |
 *                    +----------+-----------+
 *                       ^       |   ^
 *      add_impl(impl)   |       |   | register_msg_callback(impl, cb)
 *      remove_impl(impl)|       |   |
 *                       |       v
 *                +------+--+   +-+--------+   +----------+
 *                | NodeImpl|   | NodeImpl |   | NodeImpl |
 *                +---------+   +----------+   +----------+
 * @endcode
 *
 * @par Registry keys
 * | Map field                       | Callback signature                                |
 * | ------------------------------- | ------------------------------------------------- |
 * | @c server_connect_callback_map_ | @c void(bool) -- server side peer presence change |
 * | @c sub_connect_callback_map_    | @c void(bool) -- subscriber side presence change  |
 * | @c req_resp_callback_map_       | @c void(uint64_t, const Bytes&, Bytes*)           |
 * | @c msg_callback_map_            | @c void(const Bytes&)                             |
 * | @c intra_msg_callback_map_      | @c void(const IntraData&)                         |
 * | @c status_callback_map_         | @c void(const Status::BasePtr&)                   |
 *
 * @par Example
 * @code
 * struct TopicObject final : vlink::AbstractObject<std::string> {
 *   using AbstractObject::AbstractObject;
 * };
 *
 * vlink::AbstractFactory<std::string> factory;
 *
 * auto object = factory.get_object<TopicObject>("dds://my_topic");
 * object->add_impl(impl);
 * object->register_msg_callback(impl, [](const vlink::Bytes& bytes) {
 *   // forward each delivery to the owning node
 * });
 *
 * object->traverse_msg_callback([](vlink::NodeImpl*, const vlink::NodeImpl::MsgCallback& cb) {
 *   cb(payload);
 * });
 * @endcode
 *
 * @note Except for @c has_impl() (atomic read without locking the object mutex),
 *       every public @c AbstractObject method acquires the internal
 *       @c std::recursive_mutex; callbacks invoked through @c traverse_*() execute
 *       under that lock and may re-enter the same @c AbstractObject safely.
 *
 * @tparam FilterT Key type used to identify topics inside the factory map.
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../base/functional.h"
#include "../base/logger.h"
#include "./node_impl.h"

namespace vlink {

/**
 * @class AbstractObject
 * @brief Topic-scoped fan-out store of @c NodeImpl peers and their callbacks.
 *
 * @details
 * Holds the active @c NodeImpl pointer set together with the six callback
 * dictionaries documented at file scope and serialises mutation, traversal and
 * accounting through a @c std::recursive_mutex.  The traversal helpers honour
 * the @c ignore_called() escape hatch so that individual callbacks can opt out
 * of the "any callback was invoked" accounting tracked by @c has_called().
 * Mutations that arrive while a traversal is running on the same thread are
 * deferred: removals queue up and apply once the outermost traversal unwinds,
 * so a handler that removes its own @c NodeImpl keeps executing on a live
 * callable without per-entry copies or shared ownership, while node-based
 * callback storage keeps live traversal iterators valid across registrations.
 *
 * @tparam FilterT Key type used by the owning @c AbstractFactory for this object.
 */
template <typename FilterT>
class AbstractObject : public AbstractNode {
 public:
  using ImplList =
      std::unordered_map<NodeImpl*, uint64_t>;  ///< Active @c NodeImpl peers mapped to monotonic registration tokens.

  using ConnectCallbackMap = std::map<NodeImpl*, NodeImpl::ConnectCallback>;    ///< Connect handlers per impl.
  using ReqRespCallbackMap = std::map<NodeImpl*, NodeImpl::ReqRespCallback>;    ///< Req/resp callbacks, keyed by impl.
  using MsgCallbackMap = std::map<NodeImpl*, NodeImpl::MsgCallback>;            ///< Message callbacks, keyed by impl.
  using IntraMsgCallbackMap = std::map<NodeImpl*, NodeImpl::IntraMsgCallback>;  ///< Intra-message callbacks.
  using StatusCallbackMap = std::map<NodeImpl*, NodeImpl::StatusCallback>;      ///< Status callbacks per impl.

  using FindConnectCallback =
      Function<void(NodeImpl*, const NodeImpl::ConnectCallback&)>;  ///< Visitor invoked for each connect entry.
  using FindReqRespCallback =
      Function<void(NodeImpl*, const NodeImpl::ReqRespCallback&)>;  ///< Visitor invoked for each req/resp entry.
  using FindMsgCallback =
      Function<void(NodeImpl*, const NodeImpl::MsgCallback&)>;  ///< Visitor invoked for each message entry.
  using FindIntraMsgCallback =
      Function<void(NodeImpl*, const NodeImpl::IntraMsgCallback&)>;  ///< Visitor for each intra-message entry.
  using FindStatusCallback =
      Function<void(NodeImpl*, const NodeImpl::StatusCallback&)>;  ///< Visitor invoked for each status entry.

  /**
   * @brief Registers @p impl as an active peer on this topic.
   *
   * @details
   * Inserts @p impl into @c impl_list_ and refreshes the cached @c first_impl_
   * pointer to the latest registrant.  The operation is serialised against all
   * other mutating and mutex-guarded methods.
   *
   * @param impl  Non-owning peer pointer to track.
   * @return The new registration token, or @c 0 if already registered or pending removal.
   */
  uint64_t add_impl(NodeImpl* impl);

  /**
   * @brief Removes @p impl from the peer set and forgets every associated callback.
   *
   * @details
   * Erases the pointer from @c impl_list_, reassigns @c first_impl_ if needed
   * and drops the entry from all six callback dictionaries.  Thread-safe.
   *
   * @param impl  Peer pointer previously passed to @c add_impl().
   * @return @c true if @p impl was found and removed; @c false otherwise.
   */
  bool remove_impl(NodeImpl* impl);

  /**
   * @brief Returns the most recently registered peer.
   *
   * @details
   * The "first" pointer follows the latest successful @c add_impl() call.  After
   * a matching @c remove_impl() the cache is repopulated with an arbitrary
   * remaining peer, or @c nullptr if the set has been drained.
   *
   * @return Pointer to the current cached peer; @c nullptr when no peer is registered.
   */
  [[nodiscard]] NodeImpl* get_first_impl() const;

  /**
   * @brief Tests whether @p impl is currently part of the peer set.
   *
   * @param impl  Pointer to query.
   * @return @c true when @p impl is registered, @c false otherwise.
   */
  [[nodiscard]] bool is_contains_impl(NodeImpl* impl) const;

  /**
   * @brief Returns the monotonic registration token assigned to @p impl.
   *
   * @param impl  Pointer to query.
   * @return Non-zero token when @p impl is active, or @c 0 otherwise.
   */
  [[nodiscard]] uint64_t get_impl_token(NodeImpl* impl) const;

  /**
   * @brief Indicates whether at least one peer has been registered.
   *
   * @return @c true when at least one non-deferred peer is active.
   */
  [[nodiscard]] bool has_impl() const;

  /**
   * @brief Stores @p callback as the server-side connect handler for @p impl.
   *
   * @param impl      Peer that owns @p callback.
   * @param callback  Callable @c void(bool) invoked when a remote client comes or goes.
   * @return @c true if the entry was inserted; @c false when one was already present.
   */
  bool register_server_connect_callback(NodeImpl* impl, NodeImpl::ConnectCallback&& callback);

  /**
   * @brief Stores @p callback as the subscriber-side connect handler for @p impl.
   *
   * @param impl      Peer that owns @p callback.
   * @param callback  Callable @c void(bool) invoked when a subscriber appears or disappears.
   * @return @c true if the entry was inserted; @c false when one was already present.
   */
  bool register_sub_connect_callback(NodeImpl* impl, NodeImpl::ConnectCallback&& callback);

  /**
   * @brief Stores @p callback as the request/response handler for @p impl.
   *
   * @param impl      Peer that owns @p callback.
   * @param callback  Callable invoked for every incoming RPC request.
   * @return @c true on insertion; @c false when already registered.
   */
  bool register_req_resp_callback(NodeImpl* impl, NodeImpl::ReqRespCallback&& callback);

  /**
   * @brief Stores @p callback as the serialised-message handler for @p impl.
   *
   * @param impl      Peer that owns @p callback.
   * @param callback  Callable @c void(const Bytes&) invoked for every received message.
   * @return @c true on insertion; @c false when already registered.
   */
  bool register_msg_callback(NodeImpl* impl, NodeImpl::MsgCallback&& callback);

  /**
   * @brief Stores @p callback as the intra-process message handler for @p impl.
   *
   * @param impl      Peer that owns @p callback.
   * @param callback  Callable @c void(const IntraData&) invoked for each in-process delivery.
   * @return @c true on insertion; @c false when already registered.
   */
  bool register_intra_msg_callback(NodeImpl* impl, NodeImpl::IntraMsgCallback&& callback);

  /**
   * @brief Stores @p callback as the transport-status handler for @p impl.
   *
   * @param impl      Peer that owns @p callback.
   * @param callback  Callable invoked when the transport reports a status change.
   * @return @c true on insertion; @c false when already registered.
   */
  bool register_status_callback(NodeImpl* impl, NodeImpl::StatusCallback&& callback);

  /**
   * @brief Reports whether the server-connect dictionary is empty.
   *
   * @return @c true when no server-connect callbacks are registered.
   */
  [[nodiscard]] bool server_connect_map_is_empty() const;

  /**
   * @brief Reports whether the subscriber-connect dictionary is empty.
   *
   * @return @c true when no subscriber-connect callbacks are registered.
   */
  [[nodiscard]] bool sub_connect_map_is_empty() const;

  /**
   * @brief Reports whether the request/response dictionary is empty.
   *
   * @return @c true when no req/resp callbacks are registered.
   */
  [[nodiscard]] bool req_resp_map_is_empty() const;

  /**
   * @brief Reports whether the serialised-message dictionary is empty.
   *
   * @return @c true when no message callbacks are registered.
   */
  [[nodiscard]] bool msg_map_is_empty() const;

  /**
   * @brief Reports whether the intra-process message dictionary is empty.
   *
   * @return @c true when no intra-message callbacks are registered.
   */
  [[nodiscard]] bool intra_msg_map_is_empty() const;

  /**
   * @brief Reports whether the transport-status dictionary is empty.
   *
   * @return @c true when no status callbacks are registered.
   */
  [[nodiscard]] bool status_map_is_empty() const;

  /**
   * @brief Walks the server-connect dictionary and invokes @p callback for every entry.
   *
   * @details
   * Iteration is performed while holding the recursive mutex.  Individual visits
   * may call @c ignore_called() to keep the current entry from setting the
   * @c has_called() flag; iteration carries on regardless.
   *
   * @tparam CallbackT  Callable invoked with @c (NodeImpl*, const NodeImpl::ConnectCallback&).
   *
   * @param callback  Visitor receiving each peer pointer and its stored handler.
   */
  template <typename CallbackT>
  void traverse_server_connect_callback(CallbackT&& callback);

  /**
   * @brief Walks the subscriber-connect dictionary and invokes @p callback for every entry.
   *
   * @tparam CallbackT  Callable invoked with @c (NodeImpl*, const NodeImpl::ConnectCallback&).
   *
   * @param callback  Visitor receiving each peer pointer and its stored handler.
   */
  template <typename CallbackT>
  void traverse_sub_connect_callback(CallbackT&& callback);

  /**
   * @brief Walks the request/response dictionary and invokes @p callback for every entry.
   *
   * @tparam CallbackT  Callable invoked with @c (NodeImpl*, const NodeImpl::ReqRespCallback&).
   *
   * @param callback  Visitor receiving each peer pointer and its stored handler.
   */
  template <typename CallbackT>
  void traverse_req_resp_callback(CallbackT&& callback);

  /**
   * @brief Walks the serialised-message dictionary and invokes @p callback for every entry.
   *
   * @tparam CallbackT  Callable invoked with @c (NodeImpl*, const NodeImpl::MsgCallback&).
   *
   * @param callback  Visitor receiving each peer pointer and its stored handler.
   */
  template <typename CallbackT>
  void traverse_msg_callback(CallbackT&& callback);

  /**
   * @brief Walks the intra-process dictionary and invokes @p callback for every entry.
   *
   * @tparam CallbackT  Callable invoked with @c (NodeImpl*, const NodeImpl::IntraMsgCallback&).
   *
   * @param callback  Visitor receiving each peer pointer and its stored handler.
   */
  template <typename CallbackT>
  void traverse_intra_msg_callback(CallbackT&& callback);

  /**
   * @brief Walks the transport-status dictionary and invokes @p callback for every entry.
   *
   * @tparam CallbackT  Callable invoked with @c (NodeImpl*, const NodeImpl::StatusCallback&).
   *
   * @param callback  Visitor receiving each peer pointer and its stored handler.
   */
  template <typename CallbackT>
  void traverse_status_callback(CallbackT&& callback);

  /**
   * @brief Invokes a registered owner's message handler without copying its state.
   *
   * @param owner  Node whose message handler is invoked.
   * @param bytes  Payload forwarded to the handler.
   * @return @c true when the owner is registered and the handler ran.
   */
  bool invoke_msg_callback(NodeImpl* owner, const Bytes& bytes);

  /**
   * @brief Visits a registered owner's request handler while keeping its registration live.
   *
   * @tparam CallbackT  Callable invoked with @c (NodeImpl*, const NodeImpl::ReqRespCallback&).
   *
   * @param owner     Node whose request handler is visited.
   * @param callback  Visitor receiving the owner and its handler.
   * @return @c true when the owner is registered and the visitor ran.
   */
  template <typename CallbackT>
  bool invoke_req_resp_callback(NodeImpl* owner, CallbackT&& callback);

  /**
   * @brief Runs a callback only while its owner remains registered.
   *
   * @param owner     Node that must still be registered.
   * @param callback  Work to run under the registration guard.
   * @return @c true when the owner is registered and the callback ran.
   */
  template <typename CallbackT>
  bool invoke_callback(NodeImpl* owner, CallbackT&& callback);

  /**
   * @brief Runs a callback only while @p owner remains registered with @p expected_token.
   *
   * @param owner           Node that must still be registered.
   * @param expected_token  Registration token captured when the operation started.
   * @param callback        Work to run under the registration guard.
   * @return @c true when the owner and token still match and the callback ran.
   */
  template <typename CallbackT>
  bool invoke_callback(NodeImpl* owner, uint64_t expected_token, CallbackT&& callback);

 protected:
  struct LoopRoute final {
    MessageLoop* loop{nullptr};
    NodeImpl::LoopGatePtr gate;

    bool operator==(const MessageLoop* target) const noexcept { return loop == target; }
  };

  template <typename DataT = Bytes>
  bool post_to_subscriber_loop(const LoopRoute& route, MoveFunction<void()>&& task);

  AbstractObject();

  ~AbstractObject() override;

  [[nodiscard]] bool has_called() const;

  void ignore_called();

 private:
  struct TraverseGuard final {
    AbstractObject& object;

    ~TraverseGuard() {
      --object.traverse_depth_;

      if VLIKELY (object.traverse_depth_ == 0) {
        object.apply_deferred_removals();
      }
    }
  };

  template <typename CallbackMapT, typename CallbackT>
  bool register_internal_callback(CallbackMapT& map, NodeImpl* impl, CallbackT&& callback);

  template <typename CallbackMapT>
  [[nodiscard]] bool is_map_effectively_empty(const CallbackMapT& map) const;

  template <typename CallbackMapT, typename CallbackT>
  void traverse_internal_callback(const CallbackMapT& map, CallbackT&& callback);

  template <typename CallbackMapT, typename CallbackT>
  bool invoke_internal_callback(const CallbackMapT& map, NodeImpl* owner, CallbackT&& callback);

  [[nodiscard]] bool is_deferred_removed(NodeImpl* impl) const;

  void erase_impl_callbacks(NodeImpl* impl);

 protected:
  [[nodiscard]] std::recursive_mutex& object_mutex() const noexcept;

  [[nodiscard]] typename ReqRespCallbackMap::node_type extract_req_resp_callback(NodeImpl* impl);

 private:
  void apply_deferred_removals();

  bool has_called_{false};
  bool ignore_called_{false};
  size_t traverse_depth_{0};
  size_t callback_traverse_depth_{0};
  std::atomic<size_t> active_impl_count_{0};
  uint64_t next_impl_token_{1U};
  ImplList impl_list_;
  std::vector<NodeImpl*> deferred_remove_list_;
  mutable std::recursive_mutex mtx_;
  ConnectCallbackMap server_connect_callback_map_;
  ConnectCallbackMap sub_connect_callback_map_;
  ReqRespCallbackMap req_resp_callback_map_;
  MsgCallbackMap msg_callback_map_;
  IntraMsgCallbackMap intra_msg_callback_map_;
  StatusCallbackMap status_callback_map_;
  NodeImpl* first_impl_{nullptr};

  VLINK_DISALLOW_COPY_AND_ASSIGN(AbstractObject)
};

/**
 * @class AbstractFactory
 * @brief Lazily allocates and caches @c AbstractObject instances keyed by @c FilterT.
 *
 * @details
 * Holds a @c std::map<FilterT, std::weak_ptr<Object>> so that multiple node
 * peers requesting the same key reuse the same registration record.  The
 * returned @c std::shared_ptr carries a custom deleter that erases the map
 * entry when the last owner releases the object, which keeps the lookup map
 * free of stale @c weak_ptr slots.
 *
 * @note The factory itself is non-copyable and non-movable; share it through a
 *       singleton or a per-transport static instance.
 *
 * @tparam FilterT Topic-key type (typically @c std::string).
 */
template <typename FilterT>
class AbstractFactory {
  using Object = AbstractObject<FilterT>;
  using Map = std::map<FilterT, std::weak_ptr<Object>>;
  using Set = std::unordered_set<Object*>;

 public:
  /**
   * @brief Tests whether @p ptr corresponds to a live object created by this factory.
   *
   * @param ptr  Raw pointer to validate.
   * @return @c true when the object is still alive in this factory; @c false otherwise.
   */
  [[nodiscard]] bool has_object(Object* ptr) const;

  /**
   * @brief Looks up or creates the @c ObjectT registered against @p filter.
   *
   * @details
   * If the cached @c weak_ptr is still valid, the existing instance is shared
   * with the caller.  Otherwise a new @c ObjectT is allocated (outside the
   * factory lock so its constructor can re-enter VLink safely), the resulting
   * @c shared_ptr is given a deleter that removes the cache entry on
   * destruction, and the value is stored back into the map.
   *
   * @tparam ObjectT Concrete subclass of @c AbstractObject<FilterT> to allocate.
   *
   * @param filter  Key identifying the topic.
   * @return Shared ownership handle for the cached object.
   */
  template <typename ObjectT>
  [[nodiscard]] std::shared_ptr<ObjectT> get_object(const FilterT& filter);

 protected:
  /**
   * @brief Constructs an empty factory.
   */
  AbstractFactory();

  /**
   * @brief Releases the factory's ownership of the cache.
   */
  virtual ~AbstractFactory();

 private:
  struct Registry final {
    Set objects;
    Map entries;
    std::mutex mtx;
  };

  std::shared_ptr<Registry> registry_{std::make_shared<Registry>()};

  VLINK_DISALLOW_COPY_AND_ASSIGN(AbstractFactory)
};

////////////////////////////////////////////////////////////////
/// Details
////////////////////////////////////////////////////////////////

template <typename FilterT>
inline uint64_t AbstractObject<FilterT>::add_impl(NodeImpl* impl) {
  std::lock_guard lock(mtx_);

  if VUNLIKELY (is_deferred_removed(impl)) {
    impl->init_state.store(NodeImpl::InitState::kFailed, std::memory_order_release);
    return 0U;
  }

  first_impl_ = impl;

  const auto [iter, inserted] = impl_list_.try_emplace(impl, next_impl_token_);

  if (inserted) {
    ++next_impl_token_;
    active_impl_count_.fetch_add(1U, std::memory_order_release);
  }

  return inserted ? iter->second : 0U;
}

template <typename FilterT>
inline bool AbstractObject<FilterT>::remove_impl(NodeImpl* impl) {
  std::lock_guard lock(mtx_);

  if VUNLIKELY (traverse_depth_ != 0) {
    if VUNLIKELY (impl_list_.find(impl) == impl_list_.end() || is_deferred_removed(impl)) {
      return false;
    }

    deferred_remove_list_.push_back(impl);
    active_impl_count_.fetch_sub(1U, std::memory_order_release);

    if (first_impl_ == impl) {
      first_impl_ = nullptr;
    }

    return true;
  }

  if VUNLIKELY (impl_list_.erase(impl) == 0) {
    return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  active_impl_count_.fetch_sub(1U, std::memory_order_release);

  if (first_impl_ == impl) {
    first_impl_ = impl_list_.empty() ? nullptr : impl_list_.begin()->first;
  }

  erase_impl_callbacks(impl);

  return true;
}

template <typename FilterT>
NodeImpl* AbstractObject<FilterT>::get_first_impl() const {
  std::lock_guard lock(mtx_);
  return first_impl_;
}

template <typename FilterT>
inline bool AbstractObject<FilterT>::is_contains_impl(NodeImpl* impl) const {
  std::lock_guard lock(mtx_);
  return impl_list_.find(impl) != impl_list_.end() && !is_deferred_removed(impl);
}

template <typename FilterT>
inline uint64_t AbstractObject<FilterT>::get_impl_token(NodeImpl* impl) const {
  std::lock_guard lock(mtx_);

  if VUNLIKELY (is_deferred_removed(impl)) {
    return 0U;
  }

  const auto iter = impl_list_.find(impl);
  return iter != impl_list_.end() ? iter->second : 0U;
}

template <typename FilterT>
inline bool AbstractObject<FilterT>::has_impl() const {
  return active_impl_count_.load(std::memory_order_acquire) != 0;
}

template <typename FilterT>
inline bool AbstractObject<FilterT>::register_server_connect_callback(NodeImpl* impl,
                                                                      NodeImpl::ConnectCallback&& callback) {
  return register_internal_callback(server_connect_callback_map_, impl, std::move(callback));
}

template <typename FilterT>
inline bool AbstractObject<FilterT>::register_sub_connect_callback(NodeImpl* impl,
                                                                   NodeImpl::ConnectCallback&& callback) {
  return register_internal_callback(sub_connect_callback_map_, impl, std::move(callback));
}

template <typename FilterT>
inline bool AbstractObject<FilterT>::register_req_resp_callback(NodeImpl* impl, NodeImpl::ReqRespCallback&& callback) {
  return register_internal_callback(req_resp_callback_map_, impl, std::move(callback));
}

template <typename FilterT>
inline bool AbstractObject<FilterT>::register_msg_callback(NodeImpl* impl, NodeImpl::MsgCallback&& callback) {
  return register_internal_callback(msg_callback_map_, impl, std::move(callback));
}

template <typename FilterT>
inline bool AbstractObject<FilterT>::register_intra_msg_callback(NodeImpl* impl,
                                                                 NodeImpl::IntraMsgCallback&& callback) {
  return register_internal_callback(intra_msg_callback_map_, impl, std::move(callback));
}

template <typename FilterT>
inline bool AbstractObject<FilterT>::register_status_callback(NodeImpl* impl, NodeImpl::StatusCallback&& callback) {
  return register_internal_callback(status_callback_map_, impl, std::move(callback));
}

template <typename FilterT>
inline bool AbstractObject<FilterT>::server_connect_map_is_empty() const {
  std::lock_guard lock(this->mtx_);
  return is_map_effectively_empty(server_connect_callback_map_);
}

template <typename FilterT>
inline bool AbstractObject<FilterT>::sub_connect_map_is_empty() const {
  std::lock_guard lock(this->mtx_);
  return is_map_effectively_empty(sub_connect_callback_map_);
}

template <typename FilterT>
inline bool AbstractObject<FilterT>::req_resp_map_is_empty() const {
  std::lock_guard lock(this->mtx_);
  return is_map_effectively_empty(req_resp_callback_map_);
}

template <typename FilterT>
inline bool AbstractObject<FilterT>::msg_map_is_empty() const {
  std::lock_guard lock(this->mtx_);
  return is_map_effectively_empty(msg_callback_map_);
}

template <typename FilterT>
inline bool AbstractObject<FilterT>::intra_msg_map_is_empty() const {
  std::lock_guard lock(this->mtx_);
  return is_map_effectively_empty(intra_msg_callback_map_);
}

template <typename FilterT>
inline bool AbstractObject<FilterT>::status_map_is_empty() const {
  std::lock_guard lock(this->mtx_);
  return is_map_effectively_empty(status_callback_map_);
}

template <typename FilterT>
template <typename CallbackT>
inline void AbstractObject<FilterT>::traverse_server_connect_callback(CallbackT&& callback) {
  this->traverse_internal_callback(server_connect_callback_map_, std::forward<CallbackT>(callback));
}

template <typename FilterT>
template <typename CallbackT>
inline void AbstractObject<FilterT>::traverse_sub_connect_callback(CallbackT&& callback) {
  this->traverse_internal_callback(sub_connect_callback_map_, std::forward<CallbackT>(callback));
}

template <typename FilterT>
template <typename CallbackT>
inline void AbstractObject<FilterT>::traverse_req_resp_callback(CallbackT&& callback) {
  this->traverse_internal_callback(req_resp_callback_map_, std::forward<CallbackT>(callback));
}

template <typename FilterT>
template <typename CallbackT>
inline void AbstractObject<FilterT>::traverse_msg_callback(CallbackT&& callback) {
  this->traverse_internal_callback(msg_callback_map_, std::forward<CallbackT>(callback));
}

template <typename FilterT>
template <typename CallbackT>
inline void AbstractObject<FilterT>::traverse_intra_msg_callback(CallbackT&& callback) {
  this->traverse_internal_callback(intra_msg_callback_map_, std::forward<CallbackT>(callback));
}

template <typename FilterT>
template <typename CallbackT>
inline void AbstractObject<FilterT>::traverse_status_callback(CallbackT&& callback) {
  this->traverse_internal_callback(status_callback_map_, std::forward<CallbackT>(callback));
}

template <typename FilterT>
inline bool AbstractObject<FilterT>::invoke_msg_callback(NodeImpl* owner, const Bytes& bytes) {
  return invoke_internal_callback(msg_callback_map_, owner, [&bytes](const auto& callback) { callback(bytes); });
}

template <typename FilterT>
template <typename CallbackT>
inline bool AbstractObject<FilterT>::invoke_req_resp_callback(NodeImpl* owner, CallbackT&& callback) {
  return invoke_internal_callback(req_resp_callback_map_, owner, [owner, &callback](const auto& target) {
    std::forward<CallbackT>(callback)(owner, target);
  });
}

template <typename FilterT>
template <typename CallbackT>
inline bool AbstractObject<FilterT>::invoke_callback(NodeImpl* owner, CallbackT&& callback) {
  std::lock_guard lock(mtx_);

  if VUNLIKELY (impl_list_.find(owner) == impl_list_.end() || is_deferred_removed(owner)) {
    return false;
  }

  std::forward<CallbackT>(callback)();

  return true;
}

template <typename FilterT>
template <typename CallbackT>
inline bool AbstractObject<FilterT>::invoke_callback(NodeImpl* owner, uint64_t expected_token, CallbackT&& callback) {
  std::lock_guard lock(mtx_);

  const auto iter = impl_list_.find(owner);

  if VUNLIKELY (iter == impl_list_.end() || iter->second != expected_token || is_deferred_removed(owner)) {
    return false;
  }

  std::forward<CallbackT>(callback)();

  return true;
}

template <typename FilterT>
template <typename DataT>
inline bool AbstractObject<FilterT>::post_to_subscriber_loop(const LoopRoute& route, MoveFunction<void()>&& task) {
  const int post_status = NodeImpl::post_to_loop_gate_status(route.gate, route.loop, std::move(task));

  if VLIKELY (post_status != 0) {
    return post_status > 0;
  }

  std::vector<NodeImpl::LoopGatePtr> gates;
  auto collect = [&route, &gates](NodeImpl* impl, const auto&) {
    if (impl->get_message_loop() == route.loop) {
      auto gate = impl->get_loop_gate();

      if (gate != route.gate) {
        gates.emplace_back(std::move(gate));
      }
    }
  };

  if constexpr (std::is_same_v<std::decay_t<DataT>, Bytes>) {
    traverse_msg_callback(collect);
  } else {
    traverse_intra_msg_callback(collect);
  }

  for (const auto& gate : gates) {
    const int fallback_status = NodeImpl::post_to_loop_gate_status(gate, route.loop, std::move(task));

    if (fallback_status != 0) {
      return fallback_status > 0;
    }
  }

  return false;
}

template <typename FilterT>
inline AbstractObject<FilterT>::AbstractObject() = default;

template <typename FilterT>
inline AbstractObject<FilterT>::~AbstractObject() = default;

template <typename FilterT>
inline bool AbstractObject<FilterT>::has_called() const {
  return has_called_;
}

template <typename FilterT>
inline void AbstractObject<FilterT>::ignore_called() {
  ignore_called_ = true;
}

template <typename FilterT>
template <typename CallbackMapT, typename CallbackT>
inline bool AbstractObject<FilterT>::register_internal_callback(CallbackMapT& map, NodeImpl* impl,
                                                                CallbackT&& callback) {
  std::lock_guard lock(mtx_);

  if VUNLIKELY (is_deferred_removed(impl)) {
    return false;
  }

  return map.try_emplace(impl, std::forward<CallbackT>(callback)).second;
}

template <typename FilterT>
template <typename CallbackMapT>
inline bool AbstractObject<FilterT>::is_map_effectively_empty(const CallbackMapT& map) const {
  if VLIKELY (deferred_remove_list_.empty()) {
    return map.empty();
  }

  for (const auto& item : map) {
    if (!is_deferred_removed(item.first)) {
      return false;
    }
  }

  return true;
}

template <typename FilterT>
template <typename CallbackMapT, typename CallbackT>
inline void AbstractObject<FilterT>::traverse_internal_callback(const CallbackMapT& map, CallbackT&& callback) {
  std::lock_guard lock(mtx_);

  struct CallStateGuard final {
    AbstractObject& object;
    bool prev_has_called{false};
    bool prev_ignore_called{false};
    bool restore{false};

    ~CallStateGuard() {
      --object.callback_traverse_depth_;

      if VUNLIKELY (restore) {
        object.has_called_ = prev_has_called;
        object.ignore_called_ = prev_ignore_called;
      }
    }
  };

  CallStateGuard state_guard{*this, this->has_called_, this->ignore_called_, this->callback_traverse_depth_ != 0};

  ++this->callback_traverse_depth_;

  this->ignore_called_ = false;
  this->has_called_ = false;

  ++traverse_depth_;

  TraverseGuard guard{*this};

  for (const auto& [impl, target_callback] : map) {
    if VUNLIKELY (is_deferred_removed(impl)) {
      continue;
    }

    callback(impl, target_callback);

    if VUNLIKELY (this->ignore_called_) {
      this->ignore_called_ = false;
    } else {
      this->has_called_ = true;
    }
  }
}

template <typename FilterT>
template <typename CallbackMapT, typename CallbackT>
inline bool AbstractObject<FilterT>::invoke_internal_callback(const CallbackMapT& map, NodeImpl* owner,
                                                              CallbackT&& callback) {
  std::lock_guard lock(mtx_);

  auto iter = map.find(owner);

  if VUNLIKELY (iter == map.end() || is_deferred_removed(owner)) {
    return false;
  }

  ++traverse_depth_;

  TraverseGuard guard{*this};

  std::forward<CallbackT>(callback)(iter->second);

  return true;
}

template <typename FilterT>
inline bool AbstractObject<FilterT>::is_deferred_removed(NodeImpl* impl) const {
  for (auto* target : deferred_remove_list_) {
    if (target == impl) {
      return true;
    }
  }

  return false;
}

template <typename FilterT>
inline void AbstractObject<FilterT>::erase_impl_callbacks(NodeImpl* impl) {
  server_connect_callback_map_.erase(impl);
  sub_connect_callback_map_.erase(impl);
  req_resp_callback_map_.erase(impl);
  msg_callback_map_.erase(impl);
  intra_msg_callback_map_.erase(impl);
  status_callback_map_.erase(impl);
}

template <typename FilterT>
inline std::recursive_mutex& AbstractObject<FilterT>::object_mutex() const noexcept {
  return mtx_;
}

template <typename FilterT>
inline typename AbstractObject<FilterT>::ReqRespCallbackMap::node_type
AbstractObject<FilterT>::extract_req_resp_callback(NodeImpl* impl) {
  std::lock_guard lock(mtx_);
  return req_resp_callback_map_.extract(impl);
}

template <typename FilterT>
inline void AbstractObject<FilterT>::apply_deferred_removals() {
  if VLIKELY (deferred_remove_list_.empty()) {
    return;
  }

  auto deferred = std::move(deferred_remove_list_);
  deferred_remove_list_.clear();

  std::vector<typename ConnectCallbackMap::node_type> connect_nodes;
  std::vector<typename ReqRespCallbackMap::node_type> req_resp_nodes;
  std::vector<typename MsgCallbackMap::node_type> msg_nodes;
  std::vector<typename IntraMsgCallbackMap::node_type> intra_msg_nodes;
  std::vector<typename StatusCallbackMap::node_type> status_nodes;

  auto detach = [](auto& map, auto& out, NodeImpl* impl) {
    auto node = map.extract(impl);

    if (node) {
      out.push_back(std::move(node));
    }
  };

  for (auto* impl : deferred) {
    impl_list_.erase(impl);
    detach(server_connect_callback_map_, connect_nodes, impl);
    detach(sub_connect_callback_map_, connect_nodes, impl);
    detach(req_resp_callback_map_, req_resp_nodes, impl);
    detach(msg_callback_map_, msg_nodes, impl);
    detach(intra_msg_callback_map_, intra_msg_nodes, impl);
    detach(status_callback_map_, status_nodes, impl);
  }

  if (first_impl_ == nullptr && !impl_list_.empty()) {
    first_impl_ = impl_list_.begin()->first;
  }
}

template <typename FilterT>
inline bool AbstractFactory<FilterT>::has_object(Object* ptr) const {
  std::lock_guard lock(registry_->mtx);
  return registry_->objects.count(ptr) > 0;
}

template <typename FilterT>
template <typename ObjectT>
inline std::shared_ptr<ObjectT> AbstractFactory<FilterT>::get_object(const FilterT& filter) {
  static_assert(std::is_base_of_v<Object, ObjectT>, "ObjectT must be derived from AbstractObject");

  {
    std::lock_guard lock(registry_->mtx);
    auto iter = registry_->entries.find(filter);

    if (iter != registry_->entries.end()) {
      auto obj = std::static_pointer_cast<ObjectT>(iter->second.lock());

      if VLIKELY (obj) {
        return obj;
      }
    }
  }

  auto deleter = [registry = registry_, filter = filter](ObjectT* obj) {
    {
      std::lock_guard lock(registry->mtx);
      registry->objects.erase(obj);

      auto iter = registry->entries.find(filter);

      if VUNLIKELY (iter != registry->entries.end() && iter->second.expired()) {
        registry->entries.erase(iter);
      }
    }

    delete obj;
  };

  Function<void(ObjectT*), sizeof(deleter)> cleanup(std::move(deleter));
  auto obj = std::shared_ptr<ObjectT>(new ObjectT(filter), std::move(cleanup));
  std::lock_guard lock(registry_->mtx);
  auto [iter, inserted] = registry_->entries.try_emplace(filter);

  if (!inserted) {
    auto existing = std::static_pointer_cast<ObjectT>(iter->second.lock());

    if (existing) {
      return existing;
    }
  }

  registry_->objects.emplace(obj.get());
  iter->second = obj;
  return obj;
}  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

template <typename FilterT>
inline AbstractFactory<FilterT>::AbstractFactory() = default;

template <typename FilterT>
inline AbstractFactory<FilterT>::~AbstractFactory() = default;

}  // namespace vlink
