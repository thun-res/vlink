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

#include "./base/graph_task.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <sstream>
#include <stack>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "./base/helpers.h"
#include "./base/logger.h"
#include "./base/memory_resource.h"

namespace vlink {

static std::atomic<uint32_t> global_graph_task_count = 0;
static std::atomic<uint64_t> global_graph_exec_epoch = 0;

static std::recursive_mutex& topology_mutex() {
  static std::recursive_mutex mtx;
  return mtx;
}

// GraphTask::Impl
struct GraphTask::Impl final {  // NOLINT(clang-analyzer-optin.performance.Padding)
  alignas(64) std::atomic<size_t> pending_index{0};
  alignas(64) std::atomic<size_t> active_index{0};
  alignas(64) std::atomic<bool> is_ready{false};
  std::atomic<uint64_t> exec_epoch{0};
  std::atomic<GraphTask::Status> status{GraphTask::kStatusInActive};

  std::atomic<uint32_t> max_recursion_depth{10'000};
  std::atomic<GraphTask::Policy> policy{GraphTask::kPolicyOnce};
  std::atomic<uint16_t> priority{100};
  std::atomic<int> condition_number{0};

  std::vector<std::weak_ptr<GraphTask>> precede_task_list;
  std::vector<std::weak_ptr<GraphTask>> succeed_task_list;

  mutable std::mutex mtx;
  GraphTask::Callback ready_callback;

  std::shared_mutex shared_mtx;

  std::string name;
  std::string group_name;

  GraphTask::Callback callback;
  GraphTask::ConditionCallback condition_callback;

  std::mutex status_callbacks_mtx;
  std::atomic<uint32_t> next_status_callback_id{1};
  std::unordered_map<uint32_t, std::shared_ptr<GraphTask::StatusCallback>> status_callbacks;

  bool is_condition_task{false};

  void notify_status_callbacks(const GraphTask& task, GraphTask::Status status_value) {
#ifdef VLINK_ENABLE_BASE_MEMORY_RESOURCE
    std::pmr::vector<std::shared_ptr<GraphTask::StatusCallback>> callbacks(&MemoryResource::global_instance());
#else
    std::vector<std::shared_ptr<GraphTask::StatusCallback>> callbacks;
#endif

    {
      std::lock_guard lock(status_callbacks_mtx);

      callbacks.reserve(status_callbacks.size());

      for (auto& [id, cb] : status_callbacks) {
        (void)id;

        if VLIKELY (cb) {
          callbacks.emplace_back(cb);
        }
      }
    }

    if (callbacks.empty()) {
      return;
    }

    const auto name_copy = task.get_name();

    for (auto& cb : callbacks) {
      try {
        (*cb)(name_copy, status_value);
      } catch (const std::exception& e) {
        CLOG_E("GraphTask: status_callback (%s) threw an exception: %s.", name_copy.c_str(), e.what());
      } catch (...) {
        CLOG_E("GraphTask: status_callback (%s) threw a non-std exception.", name_copy.c_str());
      }
    }
  }
};

template <typename TypeT>
struct GraphTask::SharedAllocator {
  using value_type = TypeT;
  using is_always_equal = std::true_type;

  SharedAllocator() noexcept = default;

  template <typename OtherT>
  // NOLINTNEXTLINE(google-explicit-constructor)
  SharedAllocator(const SharedAllocator<OtherT>&) noexcept {}

  [[nodiscard]] TypeT* allocate(std::size_t count) { return std::allocator<TypeT>{}.allocate(count); }

  void deallocate(TypeT* ptr, std::size_t count) noexcept { std::allocator<TypeT>{}.deallocate(ptr, count); }

  template <typename OtherT, typename... ArgsT>
  void construct(OtherT* ptr, ArgsT&&... args) {
    ::new (static_cast<void*>(ptr)) OtherT(std::forward<ArgsT>(args)...);
  }

  template <typename OtherT>
  void destroy(OtherT* ptr) noexcept {
    ptr->~OtherT();
  }

  template <typename OtherT>
  // NOLINTNEXTLINE(readability-identifier-naming)
  struct rebind {
    using other = SharedAllocator<OtherT>;
  };

  template <typename OtherT>
  constexpr bool operator==(const SharedAllocator<OtherT>&) const noexcept {
    return true;
  }

  template <typename OtherT>
  constexpr bool operator!=(const SharedAllocator<OtherT>&) const noexcept {
    return false;
  }
};

// GraphTask
std::shared_ptr<GraphTask> GraphTask::create(Callback&& callback, int condition_number) {
  return std::allocate_shared<GraphTask>(SharedAllocator<GraphTask>{}, PrivateToken{}, std::move(callback),
                                         condition_number);
}

std::shared_ptr<GraphTask> GraphTask::create(const std::string& name, Callback&& callback, int condition_number) {
  return std::allocate_shared<GraphTask>(SharedAllocator<GraphTask>{}, PrivateToken{}, name, std::move(callback),
                                         condition_number);
}

std::shared_ptr<GraphTask> GraphTask::create_condition(ConditionCallback&& callback, int condition_number) {
  return std::allocate_shared<GraphTask>(SharedAllocator<GraphTask>{}, PrivateToken{}, std::move(callback),
                                         condition_number);
}

std::shared_ptr<GraphTask> GraphTask::create_condition(const std::string& name, ConditionCallback&& callback,
                                                       int condition_number) {
  return std::allocate_shared<GraphTask>(SharedAllocator<GraphTask>{}, PrivateToken{}, name, std::move(callback),
                                         condition_number);
}

GraphTask::GraphTask(PrivateToken, Callback&& callback, int condition_number) : impl_(std::make_unique<Impl>()) {
  impl_->name = "Task_" + std::to_string(global_graph_task_count.fetch_add(1, std::memory_order_relaxed));
  impl_->condition_number.store(condition_number, std::memory_order_relaxed);
  impl_->is_condition_task = false;
  impl_->callback = std::move(callback);
}

GraphTask::GraphTask(PrivateToken, const std::string& name, Callback&& callback, int condition_number)
    : impl_(std::make_unique<Impl>()) {
  impl_->name = name;
  impl_->condition_number.store(condition_number, std::memory_order_relaxed);
  impl_->is_condition_task = false;
  impl_->callback = std::move(callback);
}

GraphTask::GraphTask(PrivateToken, ConditionCallback&& callback, int condition_number)
    : impl_(std::make_unique<Impl>()) {
  impl_->name = "Task_" + std::to_string(global_graph_task_count.fetch_add(1, std::memory_order_relaxed));
  impl_->condition_number.store(condition_number, std::memory_order_relaxed);
  impl_->is_condition_task = true;
  impl_->condition_callback = std::move(callback);
}

GraphTask::GraphTask(PrivateToken, const std::string& name, ConditionCallback&& callback, int condition_number)
    : impl_(std::make_unique<Impl>()) {
  impl_->name = name;
  impl_->condition_number.store(condition_number, std::memory_order_relaxed);
  impl_->is_condition_task = true;
  impl_->condition_callback = std::move(callback);
}

GraphTask::~GraphTask() = default;

void GraphTask::cancel() {
  std::vector<std::shared_ptr<GraphTask>> cancelled_nodes;

  {
    std::lock_guard topology_lock(topology_mutex());
    std::stack<std::shared_ptr<GraphTask>> task_stack;
    task_stack.emplace(shared_from_this());

    while (!task_stack.empty()) {
      auto current_task = task_stack.top();
      task_stack.pop();

      std::vector<std::weak_ptr<GraphTask>> succ_snapshot;
      Callback dropped_ready_cb;

      {
        std::lock_guard lock(current_task->impl_->mtx);

        if (current_task->impl_->status.exchange(kStatusInActive, std::memory_order_acq_rel) == kStatusInActive) {
          continue;
        }

        current_task->impl_->is_ready.store(true, std::memory_order_release);
        dropped_ready_cb = std::move(current_task->impl_->ready_callback);
        succ_snapshot = current_task->impl_->succeed_task_list;
      }

      (void)dropped_ready_cb;
      cancelled_nodes.push_back(std::move(current_task));

      for (const auto& weak_task : succ_snapshot) {
        auto task_ptr = weak_task.lock();

        if (task_ptr) {
          task_stack.emplace(std::move(task_ptr));
        }
      }
    }
  }

  for (const auto& node : cancelled_nodes) {
    node->impl_->notify_status_callbacks(*node, kStatusInActive);
  }
}

void GraphTask::precede(const std::shared_ptr<GraphTask>& task) {
  if VUNLIKELY (!task || task.get() == this) {
    VLOG_F("GraphTask: Invalid task for precede.");
    return;
  }

  std::lock_guard topology_lock(topology_mutex());

  std::unique_lock lock1(this->impl_->mtx, std::defer_lock);
  std::unique_lock lock2(task->impl_->mtx, std::defer_lock);
  std::lock(lock1, lock2);

  if (std::find_if(impl_->succeed_task_list.begin(), impl_->succeed_task_list.end(), [&task](const auto& weak_task) {
        return weak_task.lock() == task;
      }) != impl_->succeed_task_list.end()) {
    VLOG_F("GraphTask: Task already added.");
    return;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  if VUNLIKELY (reaches_via_successors(task.get(), task->impl_->succeed_task_list, this)) {
    VLOG_E("GraphTask: precede would create a cycle; edge rejected.");
    return;
  }

  impl_->succeed_task_list.emplace_back(task);
  task->impl_->precede_task_list.emplace_back(shared_from_this());
}

void GraphTask::succeed(const std::shared_ptr<GraphTask>& task) {
  if VUNLIKELY (!task || task.get() == this) {
    VLOG_F("GraphTask: Invalid task for succeed.");
    return;
  }

  std::lock_guard topology_lock(topology_mutex());

  std::unique_lock lock1(this->impl_->mtx, std::defer_lock);
  std::unique_lock lock2(task->impl_->mtx, std::defer_lock);
  std::lock(lock1, lock2);

  if (std::find_if(impl_->precede_task_list.begin(), impl_->precede_task_list.end(), [&task](const auto& weak_task) {
        return weak_task.lock() == task;
      }) != impl_->precede_task_list.end()) {
    VLOG_F("GraphTask: Task already added.");
    return;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  if VUNLIKELY (reaches_via_successors(this, impl_->succeed_task_list, task.get())) {
    VLOG_E("GraphTask: succeed would create a cycle; edge rejected.");
    return;
  }

  impl_->precede_task_list.emplace_back(task);
  task->impl_->succeed_task_list.emplace_back(shared_from_this());
}

uint32_t GraphTask::register_status_callback(StatusCallback&& callback) {
  if VUNLIKELY (!callback) {
    return 0;
  }

  std::lock_guard lock(impl_->status_callbacks_mtx);

  uint32_t id = 0;

  for (uint32_t attempts = 0; attempts < std::numeric_limits<uint32_t>::max();
       ++attempts) {  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    id = impl_->next_status_callback_id.fetch_add(1, std::memory_order_relaxed);

    if VUNLIKELY (id == 0) {
      continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    if VLIKELY (impl_->status_callbacks.find(id) == impl_->status_callbacks.end()) {
      break;
    }
  }

  if VUNLIKELY (id == 0) {
    VLOG_E("GraphTask: status_callback id space exhausted.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    return 0;                                                  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  impl_->status_callbacks.emplace(id, MemoryResource::make_shared<StatusCallback>(std::move(callback)));

  return id;
}

bool GraphTask::unregister_status_callback(uint32_t id) {
  std::lock_guard lock(impl_->status_callbacks_mtx);
  return impl_->status_callbacks.erase(id) > 0;
}

void GraphTask::clear_status_callbacks() {
  std::lock_guard lock(impl_->status_callbacks_mtx);
  impl_->status_callbacks.clear();
}

void GraphTask::set_name(const std::string& name) {
  std::lock_guard lock(impl_->shared_mtx);
  impl_->name = name;
}

void GraphTask::set_group_name(const std::string& name) {
  std::lock_guard lock(impl_->shared_mtx);
  impl_->group_name = name;
}

void GraphTask::set_condition_number(int condition_number) {
  impl_->condition_number.store(condition_number, std::memory_order_relaxed);
}

void GraphTask::set_priority(uint16_t priority) { impl_->priority.store(priority, std::memory_order_relaxed); }

void GraphTask::set_max_recursion_depth(uint32_t depth) {
  impl_->max_recursion_depth.store(depth, std::memory_order_relaxed);
}

void GraphTask::set_policy(Policy policy) { impl_->policy.store(policy, std::memory_order_relaxed); }

std::string GraphTask::get_name() const {
  std::shared_lock lock(impl_->shared_mtx);
  return impl_->name;
}

std::string GraphTask::get_group_name() const {
  std::shared_lock lock(impl_->shared_mtx);
  return impl_->group_name;
}

int GraphTask::get_condition_number() const { return impl_->condition_number.load(std::memory_order_relaxed); }

uint16_t GraphTask::get_priority() const { return impl_->priority.load(std::memory_order_relaxed); }

uint32_t GraphTask::get_max_recursion_depth() const {
  return impl_->max_recursion_depth.load(std::memory_order_relaxed);
}

GraphTask::Policy GraphTask::get_policy() const { return impl_->policy.load(std::memory_order_relaxed); }

GraphTask::Status GraphTask::get_status() const { return impl_->status.load(std::memory_order_acquire); }

void GraphTask::remove_precede_task(const std::shared_ptr<GraphTask>& task) {
  if VUNLIKELY (!task || task.get() == this) {
    VLOG_F("GraphTask: Invalid task provided to remove_precede_task.");
    return;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  std::lock_guard topology_lock(topology_mutex());

  std::unique_lock lock1(this->impl_->mtx, std::defer_lock);
  std::unique_lock lock2(task->impl_->mtx, std::defer_lock);
  std::lock(lock1, lock2);

  auto iter_succeed = std::remove_if(impl_->succeed_task_list.begin(), impl_->succeed_task_list.end(),
                                     [&task](const std::weak_ptr<GraphTask>& weak_task) {
                                       auto locked_task = weak_task.lock();
                                       return locked_task == task;
                                     });

  if VLIKELY (iter_succeed != impl_->succeed_task_list.end()) {
    impl_->succeed_task_list.erase(iter_succeed, impl_->succeed_task_list.end());
  } else {
    VLOG_F("GraphTask: Task not found in succeed_task_list.");
  }

  auto iter_precede = std::remove_if(task->impl_->precede_task_list.begin(), task->impl_->precede_task_list.end(),
                                     [this](const std::weak_ptr<GraphTask>& weak_task) {
                                       auto locked_task = weak_task.lock();
                                       return locked_task.get() == this;
                                     });

  if VLIKELY (iter_precede != task->impl_->precede_task_list.end()) {
    task->impl_->precede_task_list.erase(iter_precede, task->impl_->precede_task_list.end());
  } else {
    VLOG_F("GraphTask: Current task not found in task's precede_task_list.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }
}

void GraphTask::remove_succeed_task(const std::shared_ptr<GraphTask>& task) {
  if VUNLIKELY (!task) {
    VLOG_F("GraphTask: Invalid task provided to remove_succeed_task.");
    return;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  if (task.get() == this) {
    return;
  }

  std::lock_guard topology_lock(topology_mutex());

  std::unique_lock lock1(this->impl_->mtx, std::defer_lock);
  std::unique_lock lock2(task->impl_->mtx, std::defer_lock);
  std::lock(lock1, lock2);

  auto iter_precede = std::remove_if(impl_->precede_task_list.begin(), impl_->precede_task_list.end(),
                                     [&task](const auto& weak_task) { return weak_task.lock() == task; });

  if (iter_precede != impl_->precede_task_list.end()) {
    impl_->precede_task_list.erase(iter_precede, impl_->precede_task_list.end());
  }

  auto iter_succeed = std::remove_if(task->impl_->succeed_task_list.begin(), task->impl_->succeed_task_list.end(),
                                     [this](const auto& weak_task) { return weak_task.lock().get() == this; });

  if (iter_succeed != task->impl_->succeed_task_list.end()) {
    task->impl_->succeed_task_list.erase(iter_succeed, task->impl_->succeed_task_list.end());
  }
}

std::vector<std::weak_ptr<GraphTask>> GraphTask::get_precede_task_list() const {
  std::lock_guard lock(impl_->mtx);
  return impl_->precede_task_list;
}

std::vector<std::weak_ptr<GraphTask>> GraphTask::get_succeed_task_list() const {
  std::lock_guard lock(impl_->mtx);
  return impl_->succeed_task_list;
}

bool GraphTask::is_condition_task() const { return impl_->is_condition_task; }

bool GraphTask::has_cycle() const {
  std::unordered_set<const GraphTask*> visited;
  std::unordered_set<const GraphTask*> recursion_stack;
  uint32_t depth = 0;
  const uint32_t max_depth = impl_->max_recursion_depth.load(std::memory_order_relaxed);

  return detect_cycle(this, visited, recursion_stack, depth, max_depth);
}

std::string GraphTask::export_to_dot() const {
  std::ostringstream dot_stream;

  dot_stream << "digraph TaskGraph {\n";

  dot_stream << "  node [fontname=\"Arial\"];\n";

  std::unordered_map<std::string, std::vector<std::shared_ptr<const GraphTask>>> groups;

  std::unordered_set<const GraphTask*> visited;

  std::stack<std::shared_ptr<const GraphTask>> task_stack;
  task_stack.emplace(shared_from_this());

  while (!task_stack.empty()) {
    auto task = std::move(task_stack.top());
    task_stack.pop();

    if (visited.count(task.get())) {
      continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    visited.insert(task.get());
    groups[task->get_group_name()].emplace_back(task);

    std::vector<std::weak_ptr<GraphTask>> succ_copy;

    {
      std::lock_guard lock(task->impl_->mtx);
      succ_copy = task->impl_->succeed_task_list;
    }

    const std::string task_name = task->get_name();
    const bool is_condition = task->is_condition_task();
    std::vector<std::shared_ptr<GraphTask>> valid_successors;
    valid_successors.reserve(succ_copy.size());

    for (const auto& succeed_task_weak : succ_copy) {
      auto succeed_task = succeed_task_weak.lock();

      if VUNLIKELY (!succeed_task) {
        continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if (is_condition) {
        dot_stream << "  \"" << task_name << "\" -> \"" << succeed_task->get_name()
                   << "\" [style=dashed, arrowhead=vee];\n";
      } else {
        dot_stream << "  \"" << task_name << "\" -> \"" << succeed_task->get_name() << "\";\n";
      }

      valid_successors.emplace_back(std::move(succeed_task));
    }

    while (!valid_successors.empty()) {
      task_stack.emplace(std::move(valid_successors.back()));
      valid_successors.pop_back();
    }
  }

  std::string title_label;
  std::string extra_label;
  std::string color_label;

  for (const auto& [group_name, tasks] : groups) {
    if (!group_name.empty()) {
      dot_stream << "  subgraph cluster_" << group_name << " {\n";
      dot_stream << "    label = \"" << group_name << "\";\n";
      dot_stream << "    style = filled;\n";
      dot_stream << "    color = lightgray;\n";
    }

    for (const auto& task : tasks) {
      const std::string& name = task->get_name();

      if (task->impl_->policy.load(std::memory_order_relaxed) == kPolicyOnce) {
        extra_label.clear();
        color_label = "lightgray";
      } else if (task->impl_->policy.load(std::memory_order_relaxed) == kPolicyMultiple) {
        extra_label = "\\n[Multiple]";
        color_label = "lightgreen";
      } else if (task->impl_->policy.load(std::memory_order_relaxed) ==
                 kPolicyWaitAll) {  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        extra_label = "\\n[Waitfor]";
        color_label = "lightblue";
      } else {
        extra_label.clear();        // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        color_label = "lightgray";  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if (task->is_condition_task()) {
        title_label = "style=dashed, shape=diamond, style=filled";
        Helpers::replace_string(color_label, "light", "");
      } else {
        title_label = "style=ellipse, style=filled";
      }

      dot_stream << "    \"";
      dot_stream << name;
      dot_stream << "\" [";
      dot_stream << title_label;
      dot_stream << ", color=";
      dot_stream << color_label;
      dot_stream << ", label=\"";
      dot_stream << name;
      dot_stream << extra_label;
      dot_stream << "\"];\n";
    }

    if (!group_name.empty()) {
      dot_stream << "  }\n";
    }
  }

  dot_stream << "}\n";

  return dot_stream.str();
}

std::vector<std::shared_ptr<GraphTask>> GraphTask::prepare_execution(uint64_t& out_epoch) {
  std::vector<std::shared_ptr<GraphTask>> top_task_list;
  std::vector<GraphTask*> changed_tasks;
  uint64_t epoch = 0U;

  {
    std::lock_guard topology_lock(topology_mutex());
    epoch = global_graph_exec_epoch.fetch_add(1U, std::memory_order_relaxed) + 1U;
    out_epoch = epoch;

    uint32_t recursion_count = 0;
    std::stack<std::shared_ptr<GraphTask>> task_stack;
    task_stack.emplace(shared_from_this());
    std::unordered_map<GraphTask*, int> pending_count_map;

    while (!task_stack.empty()) {
      auto current_task = task_stack.top();
      task_stack.pop();

      {
        std::lock_guard lock(current_task->impl_->mtx);

        clear_invalid_task(current_task);

        if (recursion_count == 0) {
          auto& sub_pending_count = pending_count_map[current_task.get()];
          ++sub_pending_count;
          top_task_list.emplace_back(current_task);
        }

        for (const auto& task : current_task->impl_->succeed_task_list) {
          auto task_ptr = task.lock();

          if VUNLIKELY (!task_ptr) {
            continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }

          const bool first_seen = (pending_count_map.find(task_ptr.get()) == pending_count_map.end());

          auto& sub_pending_count = pending_count_map[task_ptr.get()];
          ++sub_pending_count;

          if (first_seen) {
            top_task_list.emplace_back(task_ptr);
            task_stack.emplace(task_ptr);
          }

          if VUNLIKELY (recursion_count++ >= impl_->max_recursion_depth.load(std::memory_order_relaxed)) {
            CLOG_F("GraphTask: Recursion detection exceeds the upper limit (%d).",  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
                   impl_->max_recursion_depth.load(std::memory_order_relaxed));
            return {};  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }
        }
      }
    }

    changed_tasks.reserve(top_task_list.size());

    for (const auto& top_task : top_task_list) {
      const int pending_count = pending_count_map[top_task.get()];
      Callback old_ready_cb;

      {
        std::lock_guard lock(top_task->impl_->mtx);
        top_task->impl_->exec_epoch.store(epoch, std::memory_order_release);
        top_task->impl_->is_ready.store(false, std::memory_order_release);
        top_task->impl_->active_index.store(0U, std::memory_order_release);
        top_task->impl_->pending_index.store(static_cast<size_t>(pending_count), std::memory_order_release);
        old_ready_cb = std::move(top_task->impl_->ready_callback);

        if (top_task->impl_->status.exchange(kStatusPending, std::memory_order_acq_rel) != kStatusPending) {
          changed_tasks.push_back(top_task.get());
        }
      }

      (void)old_ready_cb;
    }
  }

  for (GraphTask* changed_task : changed_tasks) {
    if (changed_task->impl_->exec_epoch.load(std::memory_order_acquire) == epoch) {
      changed_task->impl_->notify_status_callbacks(*changed_task, kStatusPending);
    }
  }

  return top_task_list;
}

void GraphTask::cancel_dropped(uint64_t expected_epoch) noexcept {
  if VUNLIKELY (expected_epoch == 0U || impl_->exec_epoch.load(std::memory_order_acquire) != expected_epoch) {
    return;
  }

  auto try_deactivate_pending = [expected_epoch](GraphTask& node) -> bool {
    Callback dropped_ready_cb;

    {
      std::lock_guard lock(node.impl_->mtx);

      if VUNLIKELY (node.impl_->exec_epoch.load(std::memory_order_acquire) != expected_epoch) {
        return false;
      }

      Status expected = kStatusPending;

      if (!node.impl_->status.compare_exchange_strong(expected, kStatusInActive, std::memory_order_acq_rel,
                                                      std::memory_order_acquire)) {
        return false;
      }

      node.impl_->is_ready.store(true, std::memory_order_release);
      dropped_ready_cb = std::move(node.impl_->ready_callback);
    }

    (void)dropped_ready_cb;
    node.impl_->notify_status_callbacks(node, kStatusInActive);
    return true;
  };

  if (!try_deactivate_pending(*this)) {
    return;
  }

  std::stack<std::shared_ptr<GraphTask>> stack;
  stack.emplace(shared_from_this());

  while (!stack.empty()) {
    auto cur = std::move(stack.top());
    stack.pop();

    std::vector<std::weak_ptr<GraphTask>> succ_snapshot;

    {
      std::lock_guard lock(cur->impl_->mtx);
      succ_snapshot = cur->impl_->succeed_task_list;
    }

    for (const auto& weak_succ : succ_snapshot) {
      auto succ = weak_succ.lock();

      if VUNLIKELY (!succ || succ->impl_->exec_epoch.load(std::memory_order_acquire) != expected_epoch) {
        continue;
      }

      if (succ->impl_->policy.load(std::memory_order_relaxed) == kPolicyWaitAll) {
        if (try_deactivate_pending(*succ)) {
          stack.push(std::move(succ));
        }
      } else {
        Callback dropped_ready_cb;
        bool deactivated = false;

        {
          std::lock_guard lock(succ->impl_->mtx);

          if (succ->impl_->exec_epoch.load(std::memory_order_acquire) == expected_epoch) {
            bool has_active = false;
            const bool all_satisfied = succ->mark_predecessor_satisfied(false, &has_active);

            if (all_satisfied && !has_active && !succ->impl_->is_ready.load(std::memory_order_acquire)) {
              Status expected = kStatusPending;

              if (succ->impl_->status.compare_exchange_strong(expected, kStatusInActive, std::memory_order_acq_rel,
                                                              std::memory_order_acquire)) {
                succ->impl_->is_ready.store(true, std::memory_order_release);
                dropped_ready_cb = std::move(succ->impl_->ready_callback);
                deactivated = true;
              }
            }
          }
        }

        (void)dropped_ready_cb;

        if (deactivated) {
          succ->impl_->notify_status_callbacks(*succ, kStatusInActive);
          stack.push(std::move(succ));
        }
      }
    }
  }
}

std::optional<int> GraphTask::invoke(bool once, uint64_t expected_epoch) {
  bool transitioned_to_running = false;

  {
    std::lock_guard lock(impl_->mtx);

    if VUNLIKELY (impl_->exec_epoch.load(std::memory_order_acquire) != expected_epoch) {
      return std::nullopt;
    }

    const auto status = impl_->status.load(std::memory_order_acquire);

    if (status == kStatusInActive || (once && status != kStatusPending)) {
      return std::nullopt;
    }

    if (status != kStatusRunning) {
      impl_->status.store(kStatusRunning, std::memory_order_release);
      transitioned_to_running = true;
    }
  }

  if (transitioned_to_running) {
    impl_->notify_status_callbacks(*this, kStatusRunning);
  }

  auto finish_if_running = [this, expected_epoch]() -> bool {
    bool finished = false;

    {
      std::lock_guard lock(impl_->mtx);

      if VUNLIKELY (impl_->exec_epoch.load(std::memory_order_acquire) != expected_epoch) {
        return false;
      }

      auto expected = kStatusRunning;

      if (impl_->status.compare_exchange_strong(expected, kStatusDone, std::memory_order_acq_rel,
                                                std::memory_order_acquire)) {
        finished = true;
      }
    }

    if (finished) {
      impl_->notify_status_callbacks(*this, kStatusDone);
    }

    return true;
  };

  if (!impl_->is_condition_task && impl_->callback) {
    try {
      impl_->callback();
    } catch (const std::exception& e) {
      CLOG_E("GraphTask: callback (%s) threw an exception: %s.", get_name().c_str(), e.what());
    } catch (...) {
      CLOG_E("GraphTask: callback (%s) threw a non-std exception.", get_name().c_str());
    }

    if VUNLIKELY (!finish_if_running()) {
      return std::nullopt;
    }

    return 0;
  }

  if (impl_->is_condition_task && impl_->condition_callback) {
    int ret = 0;
    bool failed = false;

    try {
      ret = impl_->condition_callback();
    } catch (const std::exception& e) {
      failed = true;
      CLOG_E("GraphTask: condition_callback (%s) threw an exception: %s.", get_name().c_str(), e.what());
    } catch (...) {
      failed = true;
      CLOG_E("GraphTask: condition_callback (%s) threw a non-std exception.", get_name().c_str());
    }

    if VUNLIKELY (!finish_if_running()) {
      return std::nullopt;
    }

    if (failed) {
      return std::numeric_limits<int>::max();
    }

    return ret;
  }

  if VUNLIKELY (!finish_if_running()) {
    return std::nullopt;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  return std::nullopt;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
}

void GraphTask::set_ready_callback(uint64_t expected_epoch, Callback&& callback) {
  Callback dropped;

  {
    std::lock_guard lock(impl_->mtx);

    if VLIKELY (impl_->exec_epoch.load(std::memory_order_acquire) == expected_epoch) {
      dropped = std::exchange(impl_->ready_callback, std::move(callback));
    } else {
      dropped = std::move(callback);
    }
  }

  (void)dropped;
}

void GraphTask::notify(int condition_number, bool first_invocation, uint64_t expected_epoch) {
  std::vector<std::pair<std::weak_ptr<GraphTask>, bool>> invoke_list;
  std::vector<std::shared_ptr<GraphTask>> skip_list;
  std::vector<std::weak_ptr<GraphTask>> successors;

  {
    std::lock_guard lock(impl_->mtx);

    if VUNLIKELY (impl_->exec_epoch.load(std::memory_order_acquire) != expected_epoch) {
      return;
    }

    successors = impl_->succeed_task_list;
  }

  for (const auto& task : successors) {
    auto task_ptr = task.lock();

    if VUNLIKELY (!task_ptr) {
      continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    bool matches = false;
    bool has_active = false;
    bool ready = false;
    Policy succ_policy = kPolicyOnce;

    {
      std::lock_guard lock(task_ptr->impl_->mtx);

      if VUNLIKELY (task_ptr->impl_->exec_epoch.load(std::memory_order_acquire) != expected_epoch) {
        continue;
      }

      succ_policy = task_ptr->impl_->policy.load(std::memory_order_relaxed);
      matches = (condition_number == task_ptr->impl_->condition_number.load(std::memory_order_relaxed));
      ready = task_ptr->mark_predecessor_satisfied(matches, &has_active, first_invocation);
    }

    if (!matches) {
      if (ready && !has_active) {
        if (task_ptr->mark_ready(false, expected_epoch)) {
          skip_list.emplace_back(task_ptr);
        }
      } else if (ready && succ_policy == kPolicyWaitAll) {
        task_ptr->mark_ready(true, expected_epoch);
      }

      continue;
    }

    if (succ_policy == kPolicyOnce) {
      task_ptr->mark_ready(true, expected_epoch);
    } else if (succ_policy == kPolicyMultiple) {
      invoke_list.emplace_back(task, task_ptr->mark_ready(false, expected_epoch));
    } else if (succ_policy == kPolicyWaitAll) {  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      if (!ready || !has_active) {
        continue;
      }

      task_ptr->mark_ready(true, expected_epoch);
    }
  }

  for (const auto& task_ptr : skip_list) {
    bool deactivated = false;

    {
      std::lock_guard lock(task_ptr->impl_->mtx);

      if (task_ptr->impl_->exec_epoch.load(std::memory_order_acquire) == expected_epoch) {
        deactivated = (task_ptr->impl_->status.exchange(kStatusInActive, std::memory_order_acq_rel) != kStatusInActive);
      }
    }

    if (deactivated) {
      task_ptr->impl_->notify_status_callbacks(*task_ptr, kStatusInActive);
      task_ptr->notify_skip(expected_epoch);
    }
  }

  for (const auto& [task, first] : invoke_list) {
    auto task_ptr = task.lock();

    if VUNLIKELY (!task_ptr) {
      continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    auto result = task_ptr->invoke(false, expected_epoch);

    if (result.has_value()) {
      task_ptr->notify(*result, first, expected_epoch);
    }
  }
}

void GraphTask::notify_skip(uint64_t expected_epoch) {
  std::vector<std::weak_ptr<GraphTask>> succ_snapshot;
  std::vector<std::shared_ptr<GraphTask>> skip_list;

  {
    std::lock_guard lock(impl_->mtx);

    if VUNLIKELY (impl_->exec_epoch.load(std::memory_order_acquire) != expected_epoch) {
      return;
    }

    succ_snapshot = impl_->succeed_task_list;
  }

  for (const auto& task : succ_snapshot) {
    auto task_ptr = task.lock();

    if VUNLIKELY (!task_ptr) {
      continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    bool has_active = false;
    bool ready = false;
    Policy succ_policy = kPolicyOnce;

    {
      std::lock_guard lock(task_ptr->impl_->mtx);

      if VUNLIKELY (task_ptr->impl_->exec_epoch.load(std::memory_order_acquire) != expected_epoch) {
        continue;
      }

      succ_policy = task_ptr->impl_->policy.load(std::memory_order_relaxed);
      ready = task_ptr->mark_predecessor_satisfied(false, &has_active);
    }

    if (!ready) {
      continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    if (!has_active) {
      if (task_ptr->mark_ready(false, expected_epoch)) {
        skip_list.emplace_back(task_ptr);
      }
      // LCOV_EXCL_START GCOVR_EXCL_START
    } else if (succ_policy == kPolicyWaitAll) {
      task_ptr->mark_ready(true, expected_epoch);
    }
    // LCOV_EXCL_STOP GCOVR_EXCL_STOP
  }

  for (const auto& task_ptr : skip_list) {
    bool deactivated = false;

    {
      std::lock_guard lock(task_ptr->impl_->mtx);

      if (task_ptr->impl_->exec_epoch.load(std::memory_order_acquire) == expected_epoch) {
        deactivated = (task_ptr->impl_->status.exchange(kStatusInActive, std::memory_order_acq_rel) != kStatusInActive);
      }
    }

    if (deactivated) {
      task_ptr->impl_->notify_status_callbacks(*task_ptr, kStatusInActive);
      task_ptr->notify_skip(expected_epoch);
    }
  }
}

bool GraphTask::mark_predecessor_satisfied(bool active, bool* has_active, bool first_invocation) {
  if (active) {
    impl_->active_index.fetch_add(1U, std::memory_order_acq_rel);
  }

  size_t expected = impl_->pending_index.load(std::memory_order_acquire);

  while (first_invocation && expected > 0U) {
    const size_t desired = expected - 1U;

    if (impl_->pending_index.compare_exchange_weak(expected, desired,
                                                   std::memory_order_acq_rel,  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
                                                   std::memory_order_acquire)) {
      if (has_active != nullptr) {
        *has_active = impl_->active_index.load(std::memory_order_acquire) > 0U;
      }

      return desired == 0U;
    }
  }

  if (has_active != nullptr) {
    *has_active = impl_->active_index.load(std::memory_order_acquire) > 0U;
  }

  return expected == 0U;
}

bool GraphTask::mark_ready(bool enable, uint64_t expected_epoch) {
  Callback callback;
  bool first = false;

  {
    std::lock_guard lock(impl_->mtx);

    if VUNLIKELY (impl_->exec_epoch.load(std::memory_order_acquire) != expected_epoch) {
      return false;
    }

    first = !impl_->is_ready.exchange(true, std::memory_order_acq_rel);

    if (first && enable) {
      callback = std::move(impl_->ready_callback);
    }
  }

  if (callback) {
    callback();
  }

  return first;
}

bool GraphTask::detect_cycle(const GraphTask* task, std::unordered_set<const GraphTask*>& visited,
                             std::unordered_set<const GraphTask*>& recursion_stack, uint32_t& depth,
                             uint32_t max_depth) const {
  if VUNLIKELY (recursion_stack.count(task)) {
    return true;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  if (visited.count(task)) {
    return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  if VUNLIKELY (++depth > max_depth) {
    CLOG_F("GraphTask: detect_cycle exceeded max_recursion_depth (%u).", max_depth);
    return true;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  visited.insert(task);
  recursion_stack.insert(task);

  std::vector<std::weak_ptr<GraphTask>> succ_copy;
  {
    std::lock_guard lock(task->impl_->mtx);
    succ_copy = task->impl_->succeed_task_list;
  }

  for (const auto& weak_task : succ_copy) {
    auto next_task = weak_task.lock();

    if VUNLIKELY (!next_task) {
      continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    if VUNLIKELY (detect_cycle(next_task.get(), visited, recursion_stack, depth, max_depth)) {
      return true;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }
  }

  recursion_stack.erase(task);
  --depth;

  return false;
}

bool GraphTask::reaches_via_successors(const GraphTask* start_node,
                                       const std::vector<std::weak_ptr<GraphTask>>& start_successors,
                                       const GraphTask* target) const {
  std::unordered_set<const GraphTask*> visited;
  visited.insert(start_node);
  visited.insert(target);

  std::stack<std::shared_ptr<GraphTask>> stack;

  for (const auto& w : start_successors) {
    auto p = w.lock();

    if VUNLIKELY (!p) {
      continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    if (p.get() == target) {
      return true;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    if (visited.insert(p.get()).second) {
      stack.push(std::move(p));
    }
  }

  const uint32_t max_depth = impl_->max_recursion_depth.load(std::memory_order_relaxed);
  uint32_t visit_count = 0;

  while (!stack.empty()) {
    auto cur = std::move(stack.top());
    stack.pop();

    if VUNLIKELY (++visit_count > max_depth) {
      CLOG_F("GraphTask: reaches() exceeded max_recursion_depth (%u).", max_depth);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      return true;                                                                   // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    std::vector<std::weak_ptr<GraphTask>> succ_copy;
    {
      std::lock_guard lock(cur->impl_->mtx);
      succ_copy = cur->impl_->succeed_task_list;
    }

    for (const auto& w : succ_copy) {
      auto p = w.lock();

      if VUNLIKELY (!p) {
        continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if (p.get() == target) {
        return true;
      }

      if (visited.insert(p.get()).second) {  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        stack.push(std::move(p));            // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }
    }
  }

  return false;
}

void GraphTask::clear_invalid_task(const std::shared_ptr<GraphTask>& task) {
  {
    task->impl_->precede_task_list.erase(
        std::remove_if(task->impl_->precede_task_list.begin(), task->impl_->precede_task_list.end(),
                       [](const std::weak_ptr<GraphTask>& weak_task) { return weak_task.expired(); }),
        task->impl_->precede_task_list.end());

    task->impl_->succeed_task_list.erase(
        std::remove_if(task->impl_->succeed_task_list.begin(), task->impl_->succeed_task_list.end(),
                       [](const std::weak_ptr<GraphTask>& weak_task) { return weak_task.expired(); }),
        task->impl_->succeed_task_list.end());
  }
}

}  // namespace vlink
