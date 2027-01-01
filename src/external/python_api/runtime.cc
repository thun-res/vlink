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

#include <nanobind/stl/string.h>
#include <nanobind/stl/string_view.h>
#include <nanobind/stl/vector.h>
#include <vlink/base/clock.h>
#include <vlink/base/cpu_profiler.h>
#include <vlink/base/cpu_profiler_guard.h>
#include <vlink/base/deadline_timer.h>
#include <vlink/base/elapsed_timer.h>
#include <vlink/base/memory_pool.h>
#include <vlink/base/memory_resource.h>
#include <vlink/base/multi_loop.h>
#include <vlink/base/spin_lock.h>
#include <vlink/base/thread_pool.h>
#include <vlink/base/time_synchronizer.h>
#include <vlink/base/timer.h>
#include <vlink/base/wheel_timer.h>
#include <vlink/impl/types.h>
#include <vlink/zerocopy/audio_frame.h>
#include <vlink/zerocopy/camera_frame.h>
#include <vlink/zerocopy/fast_buffer.h>
#include <vlink/zerocopy/header.h>
#include <vlink/zerocopy/object_array.h>
#include <vlink/zerocopy/occupancy_grid.h>
#include <vlink/zerocopy/point_cloud.h>
#include <vlink/zerocopy/proxy_data.h>
#include <vlink/zerocopy/raw_data.h>
#include <vlink/zerocopy/tensor.h>

#include <deque>
#include <exception>
#include <stdexcept>
#include <vector>

#include "callbacks.h"

namespace vlink::python {

using nb::literals::operator""_a;

// PythonWheelTimer
struct PythonWheelTimer final {
  PythonWheelTimer(uint32_t slots, uint32_t interval_ms)
      : timer(std::make_unique<vlink::WheelTimer>(slots, interval_ms)) {}

  PythonWheelTimer(const PythonWheelTimer&) = delete;
  PythonWheelTimer& operator=(const PythonWheelTimer&) = delete;

  ~PythonWheelTimer() {
    if (!timer) {
      return;
    }

    if (is_python_runtime_available() && PyGILState_Check()) {
      nb::gil_scoped_release release;
      timer.reset();
    } else {
      timer.reset();
    }
  }

  std::unique_ptr<vlink::WheelTimer> timer;
};

// PythonTimer
struct PythonTimer final {
  PythonTimer() : PythonTimer(std::make_unique<vlink::Timer>()) {}

  explicit PythonTimer(std::unique_ptr<vlink::Timer> native, nb::callable callback = {})
      : activity(std::make_shared<PythonCallbackActivity>()), timer(std::move(native)) {
    auto* loop = timer->get_message_loop();

    if (loop != nullptr) {
      activity->loop_owner = nb::find(loop);
    }

    if (callback.is_valid()) {
      timer->set_callback(make_callback(std::move(callback), "vlink::Timer.__init__"));
    }
  }

  PythonTimer(const PythonTimer&) = delete;
  PythonTimer& operator=(const PythonTimer&) = delete;

  ~PythonTimer() { destroy_python_callback_owner(timer, activity); }

  vlink::Timer::Callback make_callback(nb::callable callback, const char* context) const {
    struct Handler final : GilSafePyFunction {
      Handler(const std::shared_ptr<PythonCallbackActivity>& state, nb::callable callback)
          : GilSafePyFunction(std::move(callback)), activity(state) {
        std::lock_guard lock(activity->mtx);
        ++activity->pending_cleanup;
      }

      ~Handler() {
        {
          PythonCallbackScope active(activity);
          GilSafePyFunction retired(std::move(fn));
        }

        activity->finish_cleanup();
      }

      std::shared_ptr<PythonCallbackActivity> activity;
    };

    return make_stateful_void_callback(activity, std::make_shared<Handler>(activity, std::move(callback)), context);
  }

  static void ensure_exit_hook(nb::handle instance) {
    ensure_python_finalizer(
        instance,
        [instance] {
          auto& self = nb::cast<PythonTimer&>(instance);
          self.activity->stopping.store(true, std::memory_order_release);
          auto loop_owner = std::move(self.activity->loop_owner);

          {
            nb::gil_scoped_release release;
            self.timer->detach();
            self.activity->wait();
            self.timer->set_callback({});

            std::unique_lock lock(self.activity->mtx);
            self.activity->cv.wait(lock, [&self] { return self.activity->pending_cleanup == 0; });
          }

          release_python_loop_owner(loop_owner.release());
        },
        true);
  }

  std::shared_ptr<PythonCallbackActivity> activity;
  std::unique_ptr<vlink::Timer> timer;
};

static void acquire_spin_lock(vlink::SpinLock& lock) {
  if (lock.try_lock()) {
    return;
  }

  nb::gil_scoped_release release;
  lock.lock();
}

template <typename ZerocopyT>
static nb::object retain_borrowing_zerocopy(nb::handle msg) {
  const auto& typed = nb::cast<const ZerocopyT&>(msg);

  if VLIKELY (typed.is_owner()) {
    return nb::borrow<nb::object>(msg);
  }

  ZerocopyT owned;

  if VUNLIKELY (!owned.deep_copy(typed)) {
    throw std::runtime_error("TimeSynchronizer.push: failed to retain borrowed zero-copy payload");
  }

  return nb::cast(std::move(owned));
}

static nb::object retain_python_sync_payload(nb::handle msg) {
  if (!nb::inst_check(msg)) {
    return nb::borrow<nb::object>(msg);
  }

  if (nb::isinstance<vlink::Bytes>(msg)) {
    const auto& bytes = nb::cast<const vlink::Bytes&>(msg);

    if VLIKELY (bytes.is_owner()) {
      return nb::borrow<nb::object>(msg);
    }

    auto owned = vlink::Bytes::deep_copy(bytes.data(), bytes.size());

    if VUNLIKELY (owned.size() != bytes.size()) {
      throw std::runtime_error("TimeSynchronizer.push: failed to retain borrowed Bytes payload");
    }

    return nb::cast(std::move(owned));
  }

  if (nb::isinstance<vlink::zerocopy::CameraFrame>(msg)) {
    return retain_borrowing_zerocopy<vlink::zerocopy::CameraFrame>(msg);
  }

  if (nb::isinstance<vlink::zerocopy::PointCloud>(msg)) {
    return retain_borrowing_zerocopy<vlink::zerocopy::PointCloud>(msg);
  }

  if (nb::isinstance<vlink::zerocopy::Tensor>(msg)) {
    return retain_borrowing_zerocopy<vlink::zerocopy::Tensor>(msg);
  }

  if (nb::isinstance<vlink::zerocopy::OccupancyGrid>(msg)) {
    return retain_borrowing_zerocopy<vlink::zerocopy::OccupancyGrid>(msg);
  }

  if (nb::isinstance<vlink::zerocopy::ObjectArray>(msg)) {
    return retain_borrowing_zerocopy<vlink::zerocopy::ObjectArray>(msg);
  }

  if (nb::isinstance<vlink::zerocopy::AudioFrame>(msg)) {
    return retain_borrowing_zerocopy<vlink::zerocopy::AudioFrame>(msg);
  }

  if (nb::isinstance<vlink::zerocopy::RawData>(msg)) {
    return retain_borrowing_zerocopy<vlink::zerocopy::RawData>(msg);
  }

  if (nb::isinstance<vlink::zerocopy::ProxyData>(msg)) {
    return retain_borrowing_zerocopy<vlink::zerocopy::ProxyData>(msg);
  }

  return nb::borrow<nb::object>(msg);
}

static uint64_t header_timestamp_ns(const vlink::zerocopy::Header& header) noexcept {
  return header.time_meas != 0U ? header.time_meas : header.time_pub;
}

static bool try_extract_native_timestamp(nb::handle msg, uint64_t& timestamp_ns) {
  if (nb::isinstance<vlink::zerocopy::CameraFrame>(msg)) {
    timestamp_ns = header_timestamp_ns(nb::cast<const vlink::zerocopy::CameraFrame&>(msg).header);
    return true;
  }

  if (nb::isinstance<vlink::zerocopy::PointCloud>(msg)) {
    timestamp_ns = header_timestamp_ns(nb::cast<const vlink::zerocopy::PointCloud&>(msg).header);
    return true;
  }

  if (nb::isinstance<vlink::zerocopy::Tensor>(msg)) {
    timestamp_ns = header_timestamp_ns(nb::cast<const vlink::zerocopy::Tensor&>(msg).header);
    return true;
  }

  if (nb::isinstance<vlink::zerocopy::OccupancyGrid>(msg)) {
    timestamp_ns = header_timestamp_ns(nb::cast<const vlink::zerocopy::OccupancyGrid&>(msg).header);
    return true;
  }

  if (nb::isinstance<vlink::zerocopy::ObjectArray>(msg)) {
    timestamp_ns = header_timestamp_ns(nb::cast<const vlink::zerocopy::ObjectArray&>(msg).header);
    return true;
  }

  if (nb::isinstance<vlink::zerocopy::AudioFrame>(msg)) {
    timestamp_ns = header_timestamp_ns(nb::cast<const vlink::zerocopy::AudioFrame&>(msg).header);
    return true;
  }

  if (nb::isinstance<vlink::zerocopy::RawData>(msg)) {
    timestamp_ns = header_timestamp_ns(nb::cast<const vlink::zerocopy::RawData&>(msg).header);
    return true;
  }

  if (nb::isinstance<vlink::zerocopy::FastBuffer>(msg)) {
    timestamp_ns = header_timestamp_ns(nb::cast<const vlink::zerocopy::FastBuffer&>(msg).header);
    return true;
  }

  if (nb::isinstance<vlink::zerocopy::Header>(msg)) {
    timestamp_ns = header_timestamp_ns(nb::cast<const vlink::zerocopy::Header&>(msg));
    return true;
  }

  const bool frame = nb::isinstance<vlink::Frame>(msg);

  if (frame || nb::isinstance<vlink::zerocopy::ProxyData>(msg)) {
    const int64_t ts_us = frame ? nb::cast<const vlink::Frame&>(msg).timestamp
                                : nb::cast<const vlink::zerocopy::ProxyData&>(msg).timestamp();

    if VUNLIKELY (ts_us < 0) {
      throw nb::value_error("TimeSynchronizer.push: timestamp must be non-negative");
    }

    const auto us = static_cast<uint64_t>(ts_us);
    static constexpr uint64_t kMaxMicros = ~static_cast<uint64_t>(0U) / 1000ULL;

    if VUNLIKELY (us > kMaxMicros) {
      throw nb::value_error("TimeSynchronizer.push: timestamp exceeds nanosecond range");
    }

    timestamp_ns = us * 1000ULL;
    return true;
  }

  return false;
}

static nb::object timestamp_attribute(nb::handle msg, const char* name) {
  nb::object value = nb::steal(PyObject_GetAttrString(msg.ptr(), name));

  if (!value.is_valid()) {
    if VUNLIKELY (!PyErr_ExceptionMatches(PyExc_AttributeError)) {
      throw nb::python_error();
    }

    PyErr_Clear();
  }

  return value;
}

static uint64_t cast_python_timestamp(nb::handle value) {
  if VUNLIKELY (PyBool_Check(value.ptr())) {
    throw nb::type_error("TimeSynchronizer.push: timestamp must be an integer, not bool");
  }

  nb::object index;

  if VUNLIKELY (!PyLong_Check(value.ptr())) {
    index = nb::steal(PyNumber_Index(value.ptr()));

    if VUNLIKELY (!index.is_valid()) {
      throw nb::python_error();
    }

    value = index;
  }

  const auto timestamp = PyLong_AsUnsignedLongLong(value.ptr());

  if VUNLIKELY (timestamp == UINT64_MAX && PyErr_Occurred()) {
    PyErr_Clear();
    throw nb::value_error("TimeSynchronizer.push: timestamp is outside the uint64 range");
  }

  return timestamp;
}

static uint64_t extract_python_timestamp(nb::handle msg) {
  uint64_t timestamp_ns = 0U;

  if (try_extract_native_timestamp(msg, timestamp_ns)) {
    return timestamp_ns;
  }

  if (nb::isinstance<nb::dict>(msg)) {
    auto dict = nb::borrow<nb::dict>(msg);

    if (dict.contains("timestamp")) {
      return cast_python_timestamp(dict["timestamp"]);
    }
  }

  nb::object hdr = timestamp_attribute(msg, "header");
  nb::object meas;

  if (hdr.is_valid()) {
    if (nb::isinstance<vlink::zerocopy::Header>(hdr)) {
      return header_timestamp_ns(nb::cast<const vlink::zerocopy::Header&>(hdr));
    }

    meas = timestamp_attribute(hdr, "time_meas");

    if (meas.is_valid()) {
      const auto ts = cast_python_timestamp(meas);

      if (ts != 0U) {
        return ts;
      }

      nb::object pub = timestamp_attribute(hdr, "time_pub");

      if (pub.is_valid()) {
        return cast_python_timestamp(pub);
      }
    }

    nb::object ts = timestamp_attribute(hdr, "timestamp");

    if (ts.is_valid()) {
      return cast_python_timestamp(ts);
    }
  }

  nb::object ts_attr = timestamp_attribute(msg, "timestamp");

  if (ts_attr.is_valid()) {
    if (PyCallable_Check(ts_attr.ptr()) != 0) {
      return cast_python_timestamp(ts_attr());
    }

    return cast_python_timestamp(ts_attr);
  }

  if (meas.is_valid()) {
    return 0U;
  }

  throw nb::type_error(
      "TimeSynchronizer.push: cannot extract timestamp from message; pass timestamp_ns explicitly or call "
      "set_timestamp_extractor()");
}

// PythonTimeSynchronizer
class PythonTimeSynchronizer final : public vlink::TimeSynchronizerBase {
 public:
  PythonTimeSynchronizer(size_t channel_count, const Config& config, nb::object callback)
      : TimeSynchronizerBase(channel_count, config),
        extractors_(channel_count),
        slots_(channel_count * config.queue_size) {
    free_slots_.reserve(slots_.size());

    for (auto& slot : slots_) {
      free_slots_.push_back(&slot);
    }

    set_callback(std::move(callback));
  }

  void set_callback(nb::object callback) {
    callback_ = callback.is_none() ? nb::callable{} : nb::cast<nb::callable>(callback);
  }

  void set_timestamp_extractor(size_t channel, nb::object extractor) {
    if VUNLIKELY (channel >= get_channel_count()) {
      throw_invalid_channel_range();
    }

    extractors_[channel] = extractor.is_none() ? nb::callable{} : nb::cast<nb::callable>(extractor);
  }

  bool push_with_timestamp(size_t channel, uint64_t timestamp_ns, nb::handle msg) {
    if VUNLIKELY (channel >= get_channel_count()) {
      throw_invalid_channel_range();
    }

    auto payload = retain_python_sync_payload(msg);

    if VUNLIKELY (free_slots_.empty()) {
      free_slots_.reserve(slots_.size() + 1U);
      free_slots_.push_back(&slots_.emplace_back());
    }

    auto* slot = free_slots_.back();
    free_slots_.pop_back();
    *slot = std::move(payload);

    DispatchPlan plan;
    void* pending = slot;

    try {
      push_slot(channel, timestamp_ns, pending, plan);
    } catch (const std::exception&) {
      if (pending) {
        recycle_slot(pending);
      }

      execute_plan(plan, false);
      throw;
    }

    execute_plan(plan);
    return true;
  }

  bool push_auto(size_t channel, nb::handle msg) {
    if VUNLIKELY (channel >= get_channel_count()) {
      throw_invalid_channel_range();
    }

    const auto extractor = extractors_[channel];
    const auto timestamp = extractor.is_valid() ? cast_python_timestamp(extractor(msg)) : extract_python_timestamp(msg);
    return push_with_timestamp(channel, timestamp, msg);
  }

  size_t flush() {
    DispatchPlan plan;
    flush_slots(plan);
    execute_plan(plan);
    return plan.matched_tuples;
  }

  void clear() {
    for (;;) {
      DispatchPlan plan;
      clear_slots(plan);
      execute_plan(plan);

      if (plan.evicted_count < kInlineEvicted) {
        break;
      }
    }
  }

  int tp_traverse(visitproc visit, void* arg) const noexcept {
    Py_VISIT(callback_.ptr());

    for (const auto& extractor : extractors_) {
      Py_VISIT(extractor.ptr());
    }

    for (const auto& slot : slots_) {
      Py_VISIT(slot.ptr());
    }

    return 0;
  }

  int tp_clear() noexcept {
    clear();
    callback_ = {};

    for (auto& extractor : extractors_) {
      extractor = {};
    }

    return 0;
  }

 private:
  void recycle_slot(void* raw_slot) noexcept {
    auto* slot = static_cast<nb::object*>(raw_slot);
    *slot = nb::object();
    free_slots_.push_back(slot);
  }

  void execute_plan(const DispatchPlan& plan, bool deliver = true) {
    for (size_t i = 0U; i < plan.evicted_count; ++i) {
      recycle_slot(plan.get_evicted(i).slot);
    }

    if VLIKELY (plan.matched_tuples == 0U) {
      return;
    }

    struct RecycleGuard final {
      PythonTimeSynchronizer& owner;
      const DispatchPlan& plan;
      size_t next{0U};

      ~RecycleGuard() {
        const auto n = owner.get_channel_count();
        for (size_t i = next; i < plan.matched_tuples; ++i) {
          for (size_t ch = 0U; ch < n; ++ch) {
            owner.recycle_slot(plan.get_tuple_slot(n, i, ch));
          }
        }
      }
    } guard{*this, plan};

    if (!deliver || !callback_.is_valid()) {
      return;
    }

    const auto callback = callback_;

    const size_t n = get_channel_count();
    PyObject* local[kInlineChannels];
    std::unique_ptr<PyObject*[]> extra;

    if VUNLIKELY (n > kInlineChannels) {
      extra = std::make_unique<PyObject*[]>(n);
    }

    auto** args = extra ? extra.get() : local;

    for (size_t i = 0U; i < plan.matched_tuples; ++i) {
      for (size_t ch = 0U; ch < n; ++ch) {
        args[ch] = static_cast<const nb::object*>(plan.get_tuple_slot(n, i, ch))->ptr();
      }

      auto result = nb::steal(PyObject_Vectorcall(callback.ptr(), args, n, nullptr));

      if VUNLIKELY (!result.is_valid()) {
        throw nb::python_error();
      }

      for (size_t ch = 0U; ch < n; ++ch) {
        recycle_slot(plan.get_tuple_slot(n, i, ch));
      }

      guard.next = i + 1U;
    }
  }

  nb::callable callback_;
  std::vector<nb::callable> extractors_;
  std::deque<nb::object> slots_;
  std::vector<nb::object*> free_slots_;
};

static int py_time_sync_tp_traverse(PyObject* self_obj, visitproc visit, void* arg) {
  Py_VISIT(Py_TYPE(self_obj));

  if (!nb::inst_ready(nb::handle(self_obj))) {
    return 0;
  }

  auto* self = nb::inst_ptr<PythonTimeSynchronizer>(nb::handle(self_obj));
  return self->tp_traverse(visit, arg);
}

static int py_time_sync_tp_clear(PyObject* self_obj) {
  if (!nb::inst_ready(nb::handle(self_obj))) {
    return 0;
  }

  auto* self = nb::inst_ptr<PythonTimeSynchronizer>(nb::handle(self_obj));
  return self->tp_clear();
}

static PyType_Slot py_time_sync_type_slots[] = {
    {Py_tp_traverse, reinterpret_cast<void*>(py_time_sync_tp_traverse)},
    {Py_tp_clear, reinterpret_cast<void*>(py_time_sync_tp_clear)},
    {0, nullptr},
};

void bind_runtime(nb::module_& m) {
  nb::enum_<vlink::ElapsedTimer::Method>(m, "TimerMethod")
      .value("CpuTimestamp", vlink::ElapsedTimer::kCpuTimestamp)
      .value("CpuActiveTime", vlink::ElapsedTimer::kCpuActiveTime);
  nb::enum_<vlink::ElapsedTimer::Accuracy>(m, "TimerAccuracy")
      .value("Milli", vlink::ElapsedTimer::kMilli)
      .value("Micro", vlink::ElapsedTimer::kMicro)
      .value("Nano", vlink::ElapsedTimer::kNano);

  nb::class_<vlink::ElapsedTimer>(m, "ElapsedTimer")
      .def(nb::init<>())
      .def(nb::init<vlink::ElapsedTimer::Method>(), "method"_a)
      .def(nb::init<vlink::ElapsedTimer::Accuracy>(), "accuracy"_a)
      .def(nb::init<vlink::ElapsedTimer::Method, vlink::ElapsedTimer::Accuracy>(), "method"_a, "accuracy"_a)
      .def_static("get_sys_timestamp", &vlink::ElapsedTimer::get_sys_timestamp,
                  "accuracy"_a = vlink::ElapsedTimer::kMilli, "high_resolution"_a = true)
      .def_static("get_cpu_timestamp", &vlink::ElapsedTimer::get_cpu_timestamp,
                  "accuracy"_a = vlink::ElapsedTimer::kMilli, "high_resolution"_a = true)
      .def_static("get_cpu_active_time", &vlink::ElapsedTimer::get_cpu_active_time,
                  "accuracy"_a = vlink::ElapsedTimer::kMilli)
      .def("get_method", &vlink::ElapsedTimer::get_method)
      .def("get_accuracy", &vlink::ElapsedTimer::get_accuracy)
      .def("start", &vlink::ElapsedTimer::start)
      .def("stop", &vlink::ElapsedTimer::stop)
      .def("restart", &vlink::ElapsedTimer::restart)
      .def("is_active", &vlink::ElapsedTimer::is_active)
      .def("get", &vlink::ElapsedTimer::get);

  nb::class_<vlink::DeadlineTimer>(m, "DeadlineTimer")
      .def(nb::init<>())
      .def(nb::init<int64_t>(), "interval_ms"_a)
      .def(nb::init<int64_t, vlink::ElapsedTimer::Accuracy>(), "interval"_a, "accuracy"_a)
      .def("set_deadline", &vlink::DeadlineTimer::set_deadline, "interval"_a)
      .def("set_deadline_abs", &vlink::DeadlineTimer::set_deadline_abs, "abs_deadline"_a)
      .def("reset", &vlink::DeadlineTimer::reset)
      .def("deadline", &vlink::DeadlineTimer::deadline)
      .def("remaining_time", &vlink::DeadlineTimer::remaining_time)
      .def("has_expired", &vlink::DeadlineTimer::has_expired)
      .def("is_valid", &vlink::DeadlineTimer::is_valid)
      .def("get_accuracy", &vlink::DeadlineTimer::get_accuracy);

  nb::enum_<vlink::MessageLoop::Type>(m, "MessageLoopType")
      .value("Normal", vlink::MessageLoop::kNormalType)
      .value("Lockfree", vlink::MessageLoop::kLockfreeType)
      .value("Priority", vlink::MessageLoop::kPriorityType);
  nb::enum_<vlink::MessageLoop::Strategy>(m, "MessageLoopStrategy")
      .value("Optimization", vlink::MessageLoop::kOptimizationStrategy)
      .value("Pop", vlink::MessageLoop::kPopStrategy)
      .value("Block", vlink::MessageLoop::kBlockStrategy);
  nb::enum_<vlink::MessageLoop::Priority>(m, "TaskPriority")
      .value("No", vlink::MessageLoop::kNoPriority)
      .value("Lowest", vlink::MessageLoop::kLowestPriority)
      .value("Timer", vlink::MessageLoop::kTimerPriority)
      .value("Normal", vlink::MessageLoop::kNormalPriority)
      .value("Highest", vlink::MessageLoop::kHighestPriority);

  nb::enum_<vlink::ThreadPool::Type>(m, "ThreadPoolType")
      .value("Normal", vlink::ThreadPool::kNormalType)
      .value("Lockfree", vlink::ThreadPool::kLockfreeType);
  nb::enum_<vlink::ThreadPool::Strategy>(m, "ThreadPoolStrategy")
      .value("Optimization", vlink::ThreadPool::kOptimizationStrategy)
      .value("Pop", vlink::ThreadPool::kPopStrategy)
      .value("Block", vlink::ThreadPool::kBlockStrategy);

  nb::class_<vlink::MessageLoop>(m, "MessageLoop", "Single-threaded event loop", nb::is_weak_referenceable())
      .def(nb::init<>())
      .def(nb::init<vlink::MessageLoop::Type>(), "type"_a)
      .def("set_name", &vlink::MessageLoop::set_name, "name"_a)
      .def("get_name", &vlink::MessageLoop::get_name)
      .def("get_type", &vlink::MessageLoop::get_type)
      .def("get_strategy", &vlink::MessageLoop::get_strategy)
      .def("set_strategy", &vlink::MessageLoop::set_strategy, "strategy"_a)
      .def("set_sim_lock", &vlink::MessageLoop::set_sim_lock, "enable"_a)
      .def("is_sim_lock", &vlink::MessageLoop::is_sim_lock)
      .def(
          "post_task",
          [](nb::object instance, nb::callable callback) {
            auto& self = nb::cast<vlink::MessageLoop&>(instance);
            ensure_python_pre_destroy_hook(instance, &self, [](vlink::MessageLoop& loop) {
              loop.quit(true);
              loop.wait_for_quit(vlink::Timer::kInfinite, false);
            });
            auto cb = make_owned_void_callback(&self, std::move(callback), "vlink::MessageLoop.post_task");
            nb::gil_scoped_release release;
            return self.post_task(std::move(cb));
          },
          "callback"_a)
      .def(
          "post_task_with_priority",
          [](nb::object instance, nb::callable callback, vlink::MessageLoop::Priority priority) {
            auto& self = nb::cast<vlink::MessageLoop&>(instance);
            ensure_python_pre_destroy_hook(instance, &self, [](vlink::MessageLoop& loop) {
              loop.quit(true);
              loop.wait_for_quit(vlink::Timer::kInfinite, false);
            });
            auto cb =
                make_owned_void_callback(&self, std::move(callback), "vlink::MessageLoop.post_task_with_priority");
            nb::gil_scoped_release release;
            return self.post_task_with_priority(std::move(cb), static_cast<uint16_t>(priority));
          },
          "callback"_a, "priority"_a)
      .def(
          "register_begin_handler",
          [](nb::object instance, nb::callable callback) {
            auto& self = nb::cast<vlink::MessageLoop&>(instance);
            ensure_python_pre_destroy_hook(instance, &self, [](vlink::MessageLoop& loop) {
              loop.quit(true);
              loop.wait_for_quit(vlink::Timer::kInfinite, false);
            });
            self.register_begin_handler(
                make_owned_void_callback(&self, std::move(callback), "vlink::MessageLoop.register_begin_handler"));
          },
          "callback"_a)
      .def(
          "register_end_handler",
          [](nb::object instance, nb::callable callback) {
            auto& self = nb::cast<vlink::MessageLoop&>(instance);
            ensure_python_pre_destroy_hook(instance, &self, [](vlink::MessageLoop& loop) {
              loop.quit(true);
              loop.wait_for_quit(vlink::Timer::kInfinite, false);
            });
            self.register_end_handler(
                make_owned_void_callback(&self, std::move(callback), "vlink::MessageLoop.register_end_handler"));
          },
          "callback"_a)
      .def(
          "register_idle_handler",
          [](nb::object instance, nb::callable callback) {
            auto& self = nb::cast<vlink::MessageLoop&>(instance);
            ensure_python_pre_destroy_hook(instance, &self, [](vlink::MessageLoop& loop) {
              loop.quit(true);
              loop.wait_for_quit(vlink::Timer::kInfinite, false);
            });
            self.register_idle_handler(
                make_owned_void_callback(&self, std::move(callback), "vlink::MessageLoop.register_idle_handler"));
          },
          "callback"_a)
      .def("run",
           [](vlink::MessageLoop& self) {
             nb::gil_scoped_release release;
             return self.run();
           })
      .def("async_run",
           [](vlink::MessageLoop& self) {
             require_python_finalizers();
             nb::gil_scoped_release release;
             return self.async_run();
           })
      .def("spin",
           [](vlink::MessageLoop& self) {
             nb::gil_scoped_release release;
             return self.spin();
           })
      .def(
          "spin_once",
          [](vlink::MessageLoop& self, bool block) {
            nb::gil_scoped_release release;
            return self.spin_once(block);
          },
          "block"_a = true)
      .def(
          "exec_task",
          [](nb::object instance, uint32_t delay_ms, nb::callable callback, uint16_t priority,
             uint32_t schedule_timeout_ms, uint32_t execution_timeout_ms) {
            auto& self = nb::cast<vlink::MessageLoop&>(instance);
            ensure_python_pre_destroy_hook(instance, &self, [](vlink::MessageLoop& loop) {
              loop.quit(true);
              loop.wait_for_quit(vlink::Timer::kInfinite, false);
            });
            vlink::Schedule::Config cfg(delay_ms, priority, schedule_timeout_ms, execution_timeout_ms);
            auto status = self.exec_task(
                cfg, make_owned_void_callback(&self, std::move(callback), "vlink::MessageLoop.exec_task"));
            nb::gil_scoped_release release;
            return status.dispatch();
          },
          "delay_ms"_a, "callback"_a, "priority"_a = 0, "schedule_timeout_ms"_a = 0, "execution_timeout_ms"_a = 0,
          "Post a delayed/scheduled task. Returns True if posted successfully")
      .def(
          "quit",
          [](vlink::MessageLoop& self, bool force) {
            nb::gil_scoped_release release;
            return self.quit(force);
          },
          "force"_a = false)
      .def(
          "wait_for_quit",
          [](vlink::MessageLoop& self, int timeout_ms, bool check) {
            nb::gil_scoped_release release;
            return self.wait_for_quit(timeout_ms, check);
          },
          "timeout_ms"_a = -1, "check"_a = true)
      .def(
          "wait_for_idle",
          [](vlink::MessageLoop& self, int timeout_ms, bool check) {
            nb::gil_scoped_release release;
            return self.wait_for_idle(timeout_ms, check);
          },
          "timeout_ms"_a = -1, "check"_a = true)
      .def("wakeup", &vlink::MessageLoop::wakeup)
      .def("reset_lockfree_capacity", &vlink::MessageLoop::reset_lockfree_capacity)
      .def("is_running", &vlink::MessageLoop::is_running)
      .def("is_busy", &vlink::MessageLoop::is_busy)
      .def("is_ready_to_quit", &vlink::MessageLoop::is_ready_to_quit)
      .def("is_in_same_thread", &vlink::MessageLoop::is_in_same_thread)
      .def("get_task_count", &vlink::MessageLoop::get_task_count)
      .def("get_max_task_count", &vlink::MessageLoop::get_max_task_count)
      .def("get_max_timer_count", &vlink::MessageLoop::get_max_timer_count)
      .def("get_max_elapsed_time", &vlink::MessageLoop::get_max_elapsed_time);

  nb::class_<PythonTimer>(m, "Timer", "Event-loop-driven periodic timer", nb::is_weak_referenceable())
      .def(nb::init<>())
      .def(
          "__init__",
          [](nb::pointer_and_handle<PythonTimer> v, vlink::MessageLoop* loop_ptr) {
            PythonTimer::ensure_exit_hook(v.h);

            new (static_cast<PythonTimer*>(v.p)) PythonTimer(std::make_unique<vlink::Timer>(loop_ptr));
          },
          "loop"_a)
      .def(
          "__init__",
          [](nb::pointer_and_handle<PythonTimer> v, vlink::MessageLoop* loop_ptr, uint32_t interval_ms,
             int32_t loop_count) {
            PythonTimer::ensure_exit_hook(v.h);

            new (static_cast<PythonTimer*>(v.p))
                PythonTimer(std::make_unique<vlink::Timer>(loop_ptr, interval_ms, loop_count));
          },
          "loop"_a, "interval_ms"_a, "loop_count"_a = vlink::Timer::kInfinite)
      .def(
          "__init__",
          [](nb::pointer_and_handle<PythonTimer> v, vlink::MessageLoop* loop_ptr, uint32_t interval_ms,
             int32_t loop_count, nb::callable callback) {
            PythonTimer::ensure_exit_hook(v.h);

            new (static_cast<PythonTimer*>(v.p))
                PythonTimer(std::make_unique<vlink::Timer>(loop_ptr, interval_ms, loop_count), std::move(callback));
          },
          "loop"_a, "interval_ms"_a, "loop_count"_a, "callback"_a)
      .def(
          "__init__",
          [](nb::pointer_and_handle<PythonTimer> v, uint32_t interval_ms, int32_t loop_count) {
            new (static_cast<PythonTimer*>(v.p)) PythonTimer(std::make_unique<vlink::Timer>(interval_ms, loop_count));
          },
          "interval_ms"_a, "loop_count"_a = vlink::Timer::kInfinite)
      .def(
          "__init__",
          [](nb::pointer_and_handle<PythonTimer> v, uint32_t interval_ms, nb::callable callback) {
            PythonTimer::ensure_exit_hook(v.h);

            new (static_cast<PythonTimer*>(v.p))
                PythonTimer(std::make_unique<vlink::Timer>(interval_ms, vlink::Timer::kInfinite), std::move(callback));
          },
          "interval_ms"_a, "callback"_a)
      .def(
          "__init__",
          [](nb::pointer_and_handle<PythonTimer> v, uint32_t interval_ms, int32_t loop_count, nb::callable callback) {
            PythonTimer::ensure_exit_hook(v.h);

            new (static_cast<PythonTimer*>(v.p))
                PythonTimer(std::make_unique<vlink::Timer>(interval_ms, loop_count), std::move(callback));
          },
          "interval_ms"_a, "loop_count"_a, "callback"_a)
      .def(
          "attach",
          [](nb::object instance, nb::object loop) {
            auto& self = nb::cast<PythonTimer&>(instance);
            auto* loop_ptr = nb::cast<vlink::MessageLoop*>(loop);

            PythonTimer::ensure_exit_hook(instance);
            const bool result = self.timer->attach(loop_ptr);

            if (self.timer->get_message_loop() == loop_ptr) {
              set_python_timer_loop(self.activity, std::move(loop));
            } else if (self.timer->get_message_loop() == nullptr) {
              set_python_timer_loop(self.activity, {});
            }

            return result;
          },
          "loop"_a)
      .def("detach",
           [](nb::object instance) {
             auto& self = nb::cast<PythonTimer&>(instance);
             const bool result = self.timer->detach();

             if (self.timer->get_message_loop() == nullptr) {
               set_python_timer_loop(self.activity, {});
             }

             return result;
           })
      .def(
          "start",
          [](PythonTimer& self, nb::object callback) {
            PythonTimer::ensure_exit_hook(nb::find(&self));

            if (callback.is_none()) {
              self.timer->start();
              return;
            }

            auto cb = self.make_callback(nb::cast<nb::callable>(callback), "vlink::Timer.start");

            PythonCallbackScope call(self.activity);
            nb::gil_scoped_release release;
            self.timer->start(std::move(cb));
          },
          "callback"_a = nb::none())
      .def(
          "set_callback",
          [](PythonTimer& self, nb::callable callback) {
            PythonTimer::ensure_exit_hook(nb::find(&self));
            auto cb = self.make_callback(std::move(callback), "vlink::Timer.set_callback");

            PythonCallbackScope call(self.activity);
            nb::gil_scoped_release release;
            self.timer->set_callback(std::move(cb));
          },
          "callback"_a)
      .def("restart",
           [](PythonTimer& self) {
             PythonTimer::ensure_exit_hook(nb::find(&self));
             self.timer->restart();
           })
      .def("stop", [](PythonTimer& self) { self.timer->stop(); })
      .def("is_active", [](const PythonTimer& self) { return self.timer->is_active(); })
      .def("is_strict", [](const PythonTimer& self) { return self.timer->is_strict(); })
      .def("get_interval", [](const PythonTimer& self) { return self.timer->get_interval(); })
      .def("get_loop_count", [](const PythonTimer& self) { return self.timer->get_loop_count(); })
      .def("get_remain_loop_count", [](const PythonTimer& self) { return self.timer->get_remain_loop_count(); })
      .def("get_invoke_count", [](const PythonTimer& self) { return self.timer->get_invoke_count(); })
      .def("get_priority", [](const PythonTimer& self) { return self.timer->get_priority(); })
      .def(
          "set_interval", [](PythonTimer& self, uint32_t interval_ms) { self.timer->set_interval(interval_ms); },
          "interval_ms"_a)
      .def(
          "set_loop_count", [](PythonTimer& self, int32_t count) { self.timer->set_loop_count(count); }, "count"_a)
      .def(
          "set_strict", [](PythonTimer& self, bool strict) { self.timer->set_strict(strict); }, "strict"_a)
      .def(
          "set_priority", [](PythonTimer& self, uint16_t priority) { self.timer->set_priority(priority); },
          "priority"_a)
      .def(
          "get_message_loop", [](const PythonTimer& self) { return self.timer->get_message_loop(); },
          nb::rv_policy::reference)
      .def_static(
          "call_once",
          [](vlink::MessageLoop* loop, uint32_t interval_ms, nb::callable callback, uint16_t priority) {
            nb::object instance = nb::find(loop);
            ensure_python_pre_destroy_hook(instance, loop, [](vlink::MessageLoop& owner) {
              owner.quit(true);
              owner.wait_for_quit(vlink::Timer::kInfinite, false);
            });
            return vlink::Timer::call_once(
                loop, interval_ms, make_owned_void_callback(loop, std::move(callback), "vlink::Timer.call_once"),
                priority);
          },
          "loop"_a, "interval_ms"_a, "callback"_a, "priority"_a = 0);
  m.attr("TIMER_INFINITE") = vlink::Timer::kInfinite;

  nb::class_<vlink::ThreadPool>(m, "ThreadPool", nb::is_weak_referenceable())
      .def(nb::init<size_t>(), "thread_count"_a = static_cast<size_t>(4))
      .def(nb::init<size_t, vlink::ThreadPool::Type>(), "thread_count"_a, "type"_a)
      .def("set_name", &vlink::ThreadPool::set_name, "name"_a)
      .def("get_name", &vlink::ThreadPool::get_name)
      .def("get_type", &vlink::ThreadPool::get_type)
      .def("get_strategy", &vlink::ThreadPool::get_strategy)
      .def("set_strategy", &vlink::ThreadPool::set_strategy, "strategy"_a)
      .def(
          "post_task",
          [](nb::object instance, nb::callable callback) {
            auto& self = nb::cast<vlink::ThreadPool&>(instance);
            ensure_python_pre_destroy_hook(instance, &self, [](vlink::ThreadPool& pool) { pool.shutdown(); });
            auto cb = make_owned_void_callback(&self, std::move(callback), "vlink::ThreadPool.post_task");
            nb::gil_scoped_release release;
            return self.post_task(std::move(cb));
          },
          "callback"_a)
      .def("shutdown",
           [](vlink::ThreadPool& self) {
             nb::gil_scoped_release release;
             return self.shutdown();
           })
      .def("get_task_count", &vlink::ThreadPool::get_task_count)
      .def("get_max_task_count", &vlink::ThreadPool::get_max_task_count)
      .def("is_in_work_thread", &vlink::ThreadPool::is_in_work_thread);

  nb::class_<vlink::SpinLock>(m, "SpinLock")
      .def(nb::init<>())
      .def("lock", &acquire_spin_lock)
      .def("try_lock", &vlink::SpinLock::try_lock)
      .def("unlock", &vlink::SpinLock::unlock)
      .def("__enter__",
           [](nb::object self) -> nb::object {
             acquire_spin_lock(nb::cast<vlink::SpinLock&>(self));
             return self;
           })
      .def("__exit__", [](vlink::SpinLock& self, nb::args, nb::kwargs) { self.unlock(); });

  nb::class_<vlink::CpuProfiler>(m, "CpuProfiler", "CPU active-time profiler")
      .def(nb::init<>())
      .def_static("is_global_enabled", &vlink::CpuProfiler::is_global_enabled)
      .def("begin", &vlink::CpuProfiler::begin)
      .def("end", &vlink::CpuProfiler::end)
      .def("get", &vlink::CpuProfiler::get)
      .def("restart", &vlink::CpuProfiler::restart)
      .def("__enter__",
           [](nb::object self) -> nb::object {
             nb::cast<vlink::CpuProfiler&>(self).begin();
             return self;
           })
      .def("__exit__", [](vlink::CpuProfiler& self, nb::args, nb::kwargs) { self.end(); });

  nb::class_<vlink::CpuProfilerGuard>(m, "CpuProfilerGuard", "RAII guard that brackets CpuProfiler.begin/end")
      .def(nb::init<vlink::CpuProfiler*>(), "profiler"_a, nb::keep_alive<1, 2>());

  nb::class_<vlink::MultiLoop, vlink::MessageLoop>(m, "MultiLoop", "Thread-pool backed MessageLoop")
      .def(nb::init<size_t>(), "thread_num"_a = static_cast<size_t>(4))
      .def(nb::init<size_t, vlink::MessageLoop::Type>(), "thread_num"_a, "type"_a)
      .def("get_pending_worker_tasks", &vlink::MultiLoop::get_pending_worker_tasks);

  nb::class_<PythonWheelTimer>(m, "WheelTimer", "Hierarchical timing wheel", nb::is_weak_referenceable())
      .def(nb::init<uint32_t, uint32_t>(), "slots"_a, "interval_ms"_a)
      .def("start",
           [](PythonWheelTimer& self) {
             ensure_python_finalizer(
                 nb::find(&self),
                 [&self] {
                   nb::gil_scoped_release release;
                   self.timer->stop();
                 },
                 true);
             nb::gil_scoped_release release;
             self.timer->start();
           })
      .def("stop",
           [](PythonWheelTimer& self) {
             nb::gil_scoped_release release;
             self.timer->stop();
           })
      .def("pause", [](PythonWheelTimer& self) { self.timer->pause(); })
      .def("resume", [](PythonWheelTimer& self) { self.timer->resume(); })
      .def("wakeup", [](PythonWheelTimer& self) { self.timer->wakeup(); })
      .def("is_running", [](const PythonWheelTimer& self) { return self.timer->is_running(); })
      .def(
          "add",
          [](PythonWheelTimer& self, uint32_t timeout_ms, nb::callable callback,
             uint32_t repeat_ms) -> vlink::WheelTimer::Key {
            auto cb = std::make_shared<GilSafePyFunction>(std::move(callback));
            return self.timer->add(
                timeout_ms,
                [cb = std::move(cb)](vlink::WheelTimer::Key key) {
                  if VUNLIKELY (!is_python_runtime_available()) {
                    return;
                  }

                  nb::gil_scoped_acquire gil;
                  try {
                    cb->fn(key);
                  } catch (std::exception&) {
                    report_current_exception("vlink::WheelTimer.add");
                  }
                },
                repeat_ms);
          },
          "timeout_ms"_a, "callback"_a, "repeat_ms"_a = 0,
          "Schedule callback(key) once after timeout_ms; if repeat_ms>0 reschedule that interval. Returns Key.")
      .def(
          "remove", [](PythonWheelTimer& self, vlink::WheelTimer::Key key) { return self.timer->remove(key); }, "key"_a)
      .def(
          "get_remaining_time",
          [](const PythonWheelTimer& self, vlink::WheelTimer::Key key) { return self.timer->get_remaining_time(key); },
          "key"_a)
      .def(
          "set_catchup_limit",
          [](PythonWheelTimer& self, uint32_t max_slots_to_catch_up) {
            self.timer->set_catchup_limit(max_slots_to_catch_up);
          },
          "max_slots_to_catch_up"_a);

  auto mp_cls = nb::class_<vlink::MemoryPool>(m, "MemoryPool", "Tiered (pyramid) memory pool with per-tier statistics");

  nb::class_<vlink::MemoryPool::Tier>(mp_cls, "Tier")
      .def(nb::init<>())
      .def(
          "__init__",
          [](vlink::MemoryPool::Tier* self, size_t max_size, size_t blocks_per_chunk) {
            new (self) vlink::MemoryPool::Tier{max_size, blocks_per_chunk};
          },
          "max_size"_a, "blocks_per_chunk"_a)
      .def_rw("max_size", &vlink::MemoryPool::Tier::max_size)
      .def_rw("blocks_per_chunk", &vlink::MemoryPool::Tier::blocks_per_chunk);

  nb::class_<vlink::MemoryPool::Config>(mp_cls, "Config",
                                        "Memory-pool tiers, preallocation, and cross-shard transfer batch size")
      .def(nb::init<>())
      .def_rw("tiers", &vlink::MemoryPool::Config::tiers)
      .def_rw("prealloc", &vlink::MemoryPool::Config::prealloc)
      .def_rw("batch_size", &vlink::MemoryPool::Config::batch_size,
              "Maximum free-list nodes moved by one cross-shard steal; 0 falls back to 16")
      .def_rw("lazy_scale", &vlink::MemoryPool::Config::lazy_scale,
              "Scale lazy chunk installs with the tier quota instead of the fixed 64 KiB cap");

  nb::class_<vlink::MemoryPool::TierStats>(mp_cls, "TierStats")
      .def_ro("max_size", &vlink::MemoryPool::TierStats::max_size)
      .def_ro("blocks_per_chunk", &vlink::MemoryPool::TierStats::blocks_per_chunk)
      .def_ro("block_size", &vlink::MemoryPool::TierStats::block_size)
      .def_ro("hit_count", &vlink::MemoryPool::TierStats::hit_count)
      .def_ro("deallocate_count", &vlink::MemoryPool::TierStats::deallocate_count)
      .def_ro("in_use_blocks", &vlink::MemoryPool::TierStats::in_use_blocks)
      .def_ro("chunk_count", &vlink::MemoryPool::TierStats::chunk_count)
      .def_ro("upstream_alloc_count", &vlink::MemoryPool::TierStats::upstream_alloc_count)
      .def_ro("upstream_alloc_bytes", &vlink::MemoryPool::TierStats::upstream_alloc_bytes);

  nb::class_<vlink::MemoryPool::OversizedStats>(mp_cls, "OversizedStats")
      .def_ro("alloc_count", &vlink::MemoryPool::OversizedStats::alloc_count)
      .def_ro("alloc_bytes", &vlink::MemoryPool::OversizedStats::alloc_bytes)
      .def_ro("dealloc_count", &vlink::MemoryPool::OversizedStats::dealloc_count);

  mp_cls.def(nb::init<>())
      .def(nb::init<int, bool>(), "level"_a, "prealloc"_a = false)
      .def(nb::init<const vlink::MemoryPool::Config&>(), "config"_a)
      .def("get_tier_count", &vlink::MemoryPool::get_tier_count)
      .def("get_stats", &vlink::MemoryPool::get_stats)
      .def("get_oversized_stats", &vlink::MemoryPool::get_oversized_stats)
      .def("reset_stats", &vlink::MemoryPool::reset_stats)
      .def("clear", &vlink::MemoryPool::clear)
      .def("trim", &vlink::MemoryPool::trim)
      .def_static("get_default_config", &vlink::MemoryPool::get_default_config)
      .def_static("global_instance", &vlink::MemoryPool::global_instance, "use_env_level"_a = true,
                  nb::rv_policy::reference);
  mp_cls.attr("kBlockAlignment") = vlink::MemoryPool::kBlockAlignment;

#ifdef VLINK_ENABLE_BASE_MEMORY_RESOURCE
  nb::class_<vlink::MemoryResource>(m, "MemoryResource",
                                    "std::pmr::memory_resource adapter delegating to a vlink::MemoryPool")
      .def(nb::init<>())
      .def(nb::init<int, bool>(), "level"_a, "prealloc"_a = false)
      .def(nb::init<const vlink::MemoryPool::Config&>(), "config"_a)
      .def("get_memory_pool", &vlink::MemoryResource::get_memory_pool, nb::rv_policy::reference_internal)
      .def("trim", &vlink::MemoryResource::trim)
      .def_static("global_instance", &vlink::MemoryResource::global_instance, "use_env_level"_a = true,
                  nb::rv_policy::reference);
#endif

  nb::enum_<vlink::Clock::Mode>(m, "ClockMode", "Active logical clock backend mode")
      .value("System", vlink::Clock::kSystem)
      .value("Sim", vlink::Clock::kSim)
      .value("Plugin", vlink::Clock::kPlugin);

  nb::class_<vlink::Clock>(m, "Clock", "Pluggable process-wide logical and simulation clock")
      .def_static("use_system_clock", &vlink::Clock::use_system_clock, nb::call_guard<nb::gil_scoped_release>(),
                  "Switch back to the native OS clock and wake waiting timers")
      .def_static("use_sim_clock", &vlink::Clock::use_sim_clock, "initial_ns"_a = static_cast<uint64_t>(0),
                  "rate"_a = 1.0, "paused"_a = false, nb::call_guard<nb::gil_scoped_release>(),
                  "Activate the built-in controllable simulation clock")
      .def_static("load_plugin", &vlink::Clock::load_plugin, "lib_name"_a, "config"_a = "",
                  nb::call_guard<nb::gil_scoped_release>(),
                  "Dynamically load a ClockPluginInterface shared library via vlink::Plugin")
      .def_static("get_mode", &vlink::Clock::get_mode)
      .def_static("is_sim_active", &vlink::Clock::is_sim_active)
      .def_static("now_ns", &vlink::Clock::now_ns)
      .def_static("system_now_ns", &vlink::Clock::system_now_ns)
      .def_static("steady_now_ns", &vlink::Clock::steady_now_ns)
      .def_static("is_paused", &vlink::Clock::is_paused)
      .def_static("get_rate", &vlink::Clock::get_rate)
      .def_static("get_epoch", &vlink::Clock::get_epoch)
      .def_static("pause", &vlink::Clock::pause)
      .def_static("resume", &vlink::Clock::resume)
      .def_static("set_rate", &vlink::Clock::set_rate, "rate"_a)
      .def_static("advance_ns", &vlink::Clock::advance_ns, "delta_ns"_a)
      .def_static("set_now_ns", &vlink::Clock::set_now_ns, "timestamp_ns"_a)
      .def_static("notify_all", &vlink::Clock::notify_all);

  nb::enum_<vlink::TimeSynchronizerBase::Policy>(m, "TimeSyncPolicy", "Multi-channel message time alignment policy")
      .value("Exact", vlink::TimeSynchronizerBase::kPolicyExact)
      .value("Approximate", vlink::TimeSynchronizerBase::kPolicyApproximate);

  auto sync_cls = nb::class_<PythonTimeSynchronizer>(m, "TimeSynchronizer", nb::type_slots(py_time_sync_type_slots),
                                                     nb::is_weak_referenceable(),
                                                     "Multi-channel sliding-window message time synchronizer");

  nb::class_<vlink::TimeSynchronizerBase::Config>(sync_cls, "Config",
                                                  "TimeSynchronizer policy and window configuration")
      .def(nb::init<vlink::TimeSynchronizerBase::Policy, size_t, uint64_t>(),
           "policy"_a = vlink::TimeSynchronizerBase::kPolicyApproximate, "queue_size"_a = static_cast<size_t>(16),
           "max_interval_ns"_a = static_cast<uint64_t>(0))
      .def_rw("policy", &vlink::TimeSynchronizerBase::Config::policy)
      .def_rw("queue_size", &vlink::TimeSynchronizerBase::Config::queue_size)
      .def_rw("max_interval_ns", &vlink::TimeSynchronizerBase::Config::max_interval_ns);

  nb::class_<vlink::TimeSynchronizerBase::Stats>(sync_cls, "Stats", "Snapshot of matched and dropped message counts")
      .def_ro("matched", &vlink::TimeSynchronizerBase::Stats::matched)
      .def_ro("dropped", &vlink::TimeSynchronizerBase::Stats::dropped);

  sync_cls
      .def(
          "__init__",
          [](PythonTimeSynchronizer* self, size_t channel_count, size_t queue_size, uint64_t max_interval_ns,
             vlink::TimeSynchronizerBase::Policy policy, nb::object callback) {
            vlink::TimeSynchronizerBase::Config cfg(policy, queue_size, max_interval_ns);
            new (self) PythonTimeSynchronizer(channel_count, cfg, std::move(callback));
          },
          "channel_count"_a, "queue_size"_a = static_cast<size_t>(16), "max_interval_ns"_a = static_cast<uint64_t>(0),
          "policy"_a = vlink::TimeSynchronizerBase::kPolicyApproximate, "callback"_a = nb::none())
      .def(nb::init<size_t, const vlink::TimeSynchronizerBase::Config&, nb::object>(), "channel_count"_a, "config"_a,
           "callback"_a = nb::none())
      .def("set_callback", &PythonTimeSynchronizer::set_callback, "callback"_a = nb::none(),
           "Install or clear callback(*msgs) invoked for each synchronized tuple")
      .def("set_timestamp_extractor", &PythonTimeSynchronizer::set_timestamp_extractor, "channel"_a,
           "extractor"_a = nb::none(), "Install or clear extractor(msg) -> timestamp_ns for a channel")
      .def(
          "push",
          [](PythonTimeSynchronizer& self, size_t channel, nb::handle timestamp_ns, nb::handle msg) {
            return self.push_with_timestamp(channel, cast_python_timestamp(timestamp_ns), msg);
          },
          "channel"_a, "timestamp_ns"_a, "msg"_a, "Push msg with an explicit nanosecond timestamp into channel")
      .def("push", &PythonTimeSynchronizer::push_auto, "channel"_a, "msg"_a,
           "Extract timestamp from msg and push into channel")
      .def(
          "bind",
          [](nb::object instance, nb::args subscribers) {
            auto& self = nb::cast<PythonTimeSynchronizer&>(instance);

            if VUNLIKELY (subscribers.size() != self.get_channel_count()) {
              throw nb::value_error("TimeSynchronizer.bind: subscriber count must match get_channel_count()");
            }

            nb::object weak_self = nb::module_::import_("weakref").attr("ref")(instance);
            auto bind_active = std::make_shared<std::atomic_bool>(false);

            for (size_t ch = 0U; ch < subscribers.size(); ++ch) {
              nb::handle sub = subscribers[ch];
              auto listener = nb::cpp_function([weak_self, bind_active, ch](nb::handle msg) {
                if VUNLIKELY (!bind_active->load(std::memory_order_acquire)) {
                  return;
                }

                nb::object target = weak_self();

                if (!target.is_none()) {
                  (void)nb::cast<PythonTimeSynchronizer&>(target).push_auto(ch, msg);
                }
              });

              if (!nb::cast<bool>(sub.attr("listen")(listener))) {
                return false;
              }
            }

            bind_active->store(true, std::memory_order_release);
            return true;
          },
          "Subscribe all channels to matching Subscriber/Getter objects via listen()")
      .def("flush", &PythonTimeSynchronizer::flush, "Flush pending approximate tuples satisfying max_interval_ns")
      .def("clear", &PythonTimeSynchronizer::clear, "Clear all buffered messages across every channel")
      .def("get_policy", &PythonTimeSynchronizer::get_policy)
      .def("get_channel_count", &PythonTimeSynchronizer::get_channel_count)
      .def("get_queue_size", &PythonTimeSynchronizer::get_queue_size)
      .def("get_max_interval_ns", &PythonTimeSynchronizer::get_max_interval_ns)
      .def("set_max_interval_ns", &PythonTimeSynchronizer::set_max_interval_ns, "max_interval_ns"_a)
      .def("set_inter_message_lower_bound", &PythonTimeSynchronizer::set_inter_message_lower_bound, "channel"_a,
           "lower_bound_ns"_a)
      .def("get_inter_message_lower_bound", &PythonTimeSynchronizer::get_inter_message_lower_bound, "channel"_a)
      .def("size", &PythonTimeSynchronizer::size, "channel"_a)
      .def("empty", &PythonTimeSynchronizer::empty)
      .def("get_stats", &PythonTimeSynchronizer::get_stats)
      .def("reset_stats", &PythonTimeSynchronizer::reset_stats);
}

}  // namespace vlink::python
