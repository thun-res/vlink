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

#include "./extension/bag_plugin_interface.h"

#include <atomic>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

#include "./base/condition_variable.h"
#include "./base/logger.h"

namespace vlink {

// BagPluginInterface::Binding
struct BagPluginInterface::Binding final {
  Binding(Callback&& callback, const std::shared_ptr<Gate>& gate) : callback(std::move(callback)), gate(gate) {}

  bool in_callback() const {
    for (auto* call = Gate::Call::current_; call; call = call->previous) {
      if (call->binding.gate == gate) {
        return true;
      }
    }

    return false;
  }

  void close() {
    std::unique_lock lock(gate->mtx);
    closed = true;

    if (!in_callback()) {
      gate->cv.wait(lock, [this]() { return active == 0; });
    }
  }

  Callback callback;
  std::shared_ptr<Gate> gate;
  size_t active{0};
  bool closed{false};
  std::atomic<std::thread::id> flush_thread{std::thread::id{}};
};

// BagPluginInterface
BagPluginInterface::BagPluginInterface() = default;

void BagPluginInterface::bind_direction(Direction direction) {
  std::lock_guard lock(binding_mtx_);

  if (!host_binding_.expired()) {
    throw std::runtime_error("Bag plugin is already bound to a reader or writer.");
  }

  direction_.store(direction, std::memory_order_relaxed);
}

void BagPluginInterface::register_callback(Callback&& callback) {
  auto next = callback ? std::make_shared<Binding>(std::move(callback), nullptr) : nullptr;
  std::lock_guard lock(binding_mtx_);

  if (!host_binding_.expired()) {
    throw std::runtime_error("Bag plugin is already bound to a reader or writer.");
  }

  binding_.swap(next);
}

void BagPluginInterface::do_callback(const Frame& frame) {
  BindingPtr snapshot;
  {
    std::lock_guard lock(binding_mtx_);
    snapshot = binding_;
  }

  if VUNLIKELY (!snapshot) {
    return;
  }

  if (!snapshot->gate) {
    snapshot->callback(frame);
    return;
  }

  Gate::Call call(*snapshot);

  if VLIKELY (call.entered) {
    snapshot->callback(frame);
  }
}

// Call
thread_local BagPluginInterface::Gate::Call* BagPluginInterface::Gate::Call::current_ = nullptr;

BagPluginInterface::Gate::Call::Call(Binding& value) : binding(value) {
  auto& gate = *binding.gate;
  std::lock_guard lock(gate.mtx);

  entered = !gate.closed && !binding.closed;

  if VLIKELY (entered) {
    ++gate.active;
    ++binding.active;

    previous = current_;
    current_ = this;
  }
}

BagPluginInterface::Gate::Call::~Call() {
  if VLIKELY (entered) {
    current_ = previous;

    auto& gate = *binding.gate;
    std::lock_guard lock(gate.mtx);

    --gate.active;
    --binding.active;

    if VUNLIKELY (gate.closed || binding.closed) {
      gate.cv.notify_all();
    }
  }
}

void BagPluginInterface::Gate::Call::enter_output_callback() { current_->in_output_callback = true; }

// Gate
std::unique_lock<std::recursive_mutex> BagPluginInterface::Gate::lock_binding(const Binding* binding) {
  std::unique_lock lock(binding_mtx, std::try_to_lock);

  if (!lock) {
    throw std::runtime_error("Bag plugin binding is being changed by another thread.");
  }

  if (binding) {
    const auto flush_thread = binding->flush_thread.load(std::memory_order_acquire);

    if (flush_thread != std::thread::id() && flush_thread != std::this_thread::get_id() && !binding->in_callback()) {
      throw std::runtime_error("Bag plugin is being flushed by another thread.");
    }
  }

  return lock;
}

void BagPluginInterface::Gate::close() {
  size_t local_outputs = 0;

  for (auto* call = Call::current_; call; call = call->previous) {
    if (call->binding.gate.get() == this && call->in_output_callback) {
      ++local_outputs;
    }
  }

  std::unique_lock lock(mtx);
  closed = true;
  cv.wait(lock, [this, local_outputs] { return active == local_outputs; });
}

// BagPluginInterface
BagPluginInterface::BindingPtr BagPluginInterface::prepare_binding(const std::shared_ptr<Gate>& gate) {
  auto next = std::make_shared<Binding>(Callback{}, gate);
  std::lock_guard lock(binding_mtx_);
  const auto host = host_binding_.lock();

  if ((binding_ && binding_->gate != gate) || (host && host->gate != gate)) {
    throw std::runtime_error("Bag plugin already has a different binding.");
  }

  if (host && host->flush_thread.load(std::memory_order_relaxed) != std::thread::id{}) {
    throw std::runtime_error("Cannot rebind a bag plugin during flush.");
  }

  if (!binding_) {
    host_binding_ = next;
  }

  return next;
}

BagPluginInterface::BindingPtr BagPluginInterface::replace_callback(Callback&& callback, const BindingPtr& next,
                                                                    Direction direction) {
  next->callback = std::move(callback);
  std::lock_guard lock(binding_mtx_);

  direction_.store(direction, std::memory_order_relaxed);
  binding_ = next;
  host_binding_ = next;
  return next;
}

void BagPluginInterface::retire_callback(const BindingPtr& binding) {
  if (!binding) {
    return;
  }

  binding->close();

  std::lock_guard lock(binding_mtx_);

  if (binding_ == binding) {
    binding_.reset();

    if (binding->flush_thread.load(std::memory_order_relaxed) == std::thread::id{}) {
      host_binding_.reset();
    }
  }
}

void BagPluginInterface::flush_binding(const BindingPtr& binding) {
  {
    std::unique_lock gate_lock(binding->gate->binding_mtx, std::try_to_lock);

    if (!gate_lock || binding->flush_thread.load(std::memory_order_acquire) != std::thread::id{}) {
      return;
    }

    std::lock_guard lock(binding_mtx_);

    if (binding_ != binding) {
      return;
    }

    binding->flush_thread.store(std::this_thread::get_id(), std::memory_order_release);
  }

  struct FlushGuard final {
    BagPluginInterface& plugin;
    const BindingPtr& binding;

    ~FlushGuard() {
      std::lock_guard lock(plugin.binding_mtx_);
      binding->flush_thread.store(std::thread::id{}, std::memory_order_release);

      if (!plugin.binding_ && plugin.host_binding_.lock() == binding) {
        plugin.host_binding_.reset();
      }
    }
  };

  FlushGuard guard{*this, binding};
  flush();
}

void BagPluginInterface::flush_before_destroy(const BindingPtr& binding) {
  try {
    flush_binding(binding);
  } catch (const std::exception& e) {
    CLOG_E("BagPluginInterface: Failed to flush during teardown: %s.", e.what());
  } catch (...) {
    VLOG_E("BagPluginInterface: Failed to flush during teardown.");
  }
}

}  // namespace vlink
