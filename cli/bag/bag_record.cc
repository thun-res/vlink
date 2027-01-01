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

#include <vlink/base/clock.h>
#include <vlink/base/helpers.h>
#include <vlink/base/message_loop.h>
#include <vlink/base/utils.h>
#include <vlink/extension/bag_writer.h>
#include <vlink/extension/discovery_viewer.h>
#include <vlink/vlink.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "./bag_commands.h"
#include "./bag_common.h"

// NOLINTNEXTLINE(google-readability-function-size)
int bag_record(const std::string& path, const std::vector<std::string>& urls, const std::string& tag_name,
               const std::string& filter, bool black_mode, bool native_mode, double duration, double wait_time,
               bool compress, bool enable_chunk_crc, bool force, int64_t max_row_count, double max_bytes_size,
               bool enable_limit, bool split_name_by_time, double split_by_size, int64_t split_by_time,
               int64_t max_split_count, bool deft, double max_packet_size, bool wal_mode, double cache_size,
               bool sync_mode, const std::vector<std::string>& ignore_compress, const std::string& plugin_name) {
  using RawSub = vlink::Subscriber<vlink::Bytes>;

  const std::string native_ip = native_mode ? vlink::Utils::get_native_ip() : std::string();

  is_play_mode = false;

#ifdef _WIN32
  auto filesys_path = std::filesystem::path(vlink::Helpers::string_to_wstring(path));
#else
  auto filesys_path = std::filesystem::path(path);
#endif

  try {
    if VUNLIKELY (!force && std::filesystem::exists(filesys_path)) {
      vlink::Utils::register_terminate_signal(
          [](int) {
            has_quit = true;
            std::exit(1);
          },
          true);

      std::cout << "The target file already exists, force overwriting? (Y/N):" << std::endl;

      std::string input;
      std::cin >> input;

      if (input != "y" && input != "Y" && input != "yes" && input != "Yes" && input != "YES") {
        std::cout << "Exit." << std::endl;
        has_quit = true;
        return 0;
      }
    }
  } catch (std::filesystem::filesystem_error& e) {
    std::cerr << e.what() << std::endl;
    has_quit = true;
    return -1;
  }

  const auto filter_list = vlink::Helpers::split_filters(filter);

  vlink::Plugin plugin;

  std::shared_ptr<vlink::MessageLoop> message_loop;

  std::shared_ptr<vlink::DiscoveryViewer> discovery_viewer;

  std::shared_ptr<vlink::BagWriter> recorder;

  struct SubEntry final {
    std::shared_ptr<RawSub> node;
    bool getter_semantics{false};
    uint64_t submitted{0U};
    uint64_t oversize{0U};
    uint64_t rejected{0U};
    vlink::SampleLostInfo previous;
    std::optional<vlink::SampleLostInfo> samples{std::in_place};

    void sample_loss() {
      if (!node || !samples) {
        return;
      }

      const auto current = node->get_lost();

      if (current.total < previous.total || current.lost < previous.lost ||
          current.total - previous.total < current.lost - previous.lost) {
        samples.reset();
        return;
      }

      samples->total += current.total - previous.total;
      samples->lost += current.lost - previous.lost;
      previous = current;
    }

    double loss() const {
      return samples && samples->total > 0U ? static_cast<double>(samples->lost) / samples->total : -1.0;
    }
  };

  struct RecordQuitState final {
    std::mutex mtx;
    std::shared_ptr<vlink::MessageLoop> message_loop;
    std::shared_ptr<vlink::BagWriter> recorder;
    std::atomic<int> status{0};
    bool drained{false};
    std::mutex subs_mtx;
    std::map<std::string, SubEntry> sub_map;
    std::unordered_set<decltype(sub_map)::value_type*> tracked;

    void stop_inputs(vlink::BagWriter& writer) {
      for (auto* item : tracked) {
        auto& sub = item->second;
        std::shared_ptr<RawSub> node;

        {
          std::lock_guard lock(subs_mtx);

          if (!sub.node) {
            continue;
          }

          sub.sample_loss();
          node = std::move(sub.node);
        }

        node->deinit();
      }

      try {
        writer.clear_bag_interface();
      } catch (const std::exception& e) {
        std::cerr << "Failed to flush bag plugin: " << e.what() << std::endl;
        status = 1;
      }
    }
  };

  auto quit_state = std::make_shared<RecordQuitState>();
  auto& status = quit_state->status;
  auto& sub_map = quit_state->sub_map;
  auto& tracked = quit_state->tracked;
  auto& subs_mtx = quit_state->subs_mtx;

  size_t real_max_packet_size = max_packet_size * 1024L * 1024L;

  size_t real_max_memory_size = max_memory_size * 1024L * 1024L * 1024L;

  auto quit_function = [quit_state, wait_time](int) {
    if VUNLIKELY (has_quit.exchange(true)) {
      return;
    }

    std::shared_ptr<vlink::MessageLoop> loop_ptr;
    std::shared_ptr<vlink::BagWriter> recorder_ptr;

    {
      std::lock_guard lock(quit_state->mtx);
      loop_ptr = quit_state->message_loop;
      recorder_ptr = std::move(quit_state->recorder);
    }

    if VLIKELY (loop_ptr) {
      loop_ptr->quit(true);

      if (!loop_ptr->is_in_same_thread()) {
        loop_ptr->wait_for_quit();
      }
    }

    if VLIKELY (recorder_ptr) {
      if (!quiet_flag && !detail_flag) {
        stop_print();
        std::cout << "\033[2K\r" << std::flush;
      }

      quit_state->stop_inputs(*recorder_ptr);

      if (!quiet_flag) {
        std::cout << "\033[2K\rPlease wait for record(Up to " << std::fixed << std::setprecision(1) << wait_time;
        std::cout << "s)...";
        std::cout.flush();
      }

      if VUNLIKELY (!recorder_ptr->wait_for_idle(wait_time * 1000)) {
        if (!quiet_flag) {
          std::cout << std::endl;
        }
        std::cerr << "BagWriter force to quit." << std::endl;
        recorder_ptr->quit(true);
        quit_state->status = 1;
      } else {
        quit_state->drained = true;
        recorder_ptr->quit();
      }

      if (!quiet_flag) {
        std::cout << "\033[2K\r";
        std::cout.flush();
      }
    }

    recorder_ptr.reset();
    loop_ptr.reset();
    is_broken = true;
  };

  vlink::Utils::register_terminate_signal(quit_function, true);

  if (deft) {
    message_loop = std::make_shared<vlink::MessageLoop>();
  } else {
    try {
      vlink::DiscoveryViewer::FilterType filter_type = vlink::DiscoveryViewer::kFilterAvailable;

      if (native_mode) {
        filter_type = vlink::DiscoveryViewer::kFilterNative;
      }

      discovery_viewer = std::make_shared<vlink::DiscoveryViewer>(filter_type);
    } catch (vlink::Exception::RuntimeError&) {
      has_quit = true;
      return -1;
    }

    message_loop = discovery_viewer;
  }

  {
    std::lock_guard lock(quit_state->mtx);
    quit_state->message_loop = message_loop;
  }

  message_loop->register_end_handler([&quit_function, &status]() {
    if (status.load(std::memory_order_relaxed) != 0) {
      quit_function(0);
    }
  });

  message_loop->async_run();

  if (!deft) {
    if (!quiet_flag) {
      std::cout << "Information Collecting, Please Wait...";
      std::cout.flush();
    }

    discovery_viewer->wait_for_quit(kCollectInterval);

    if (!quiet_flag) {
      std::cout << "\033[2K\r";
      std::cout.flush();
    }
  }

  auto cleanup_early_exit = [&quit_state, &message_loop, &discovery_viewer, &recorder]() {
    if (has_quit.exchange(true)) {
      while (!is_broken) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    }

    {
      std::lock_guard lock(quit_state->mtx);
      quit_state->message_loop.reset();
      quit_state->recorder.reset();
    }

    if (message_loop) {
      message_loop->quit(true);
      message_loop->wait_for_quit();
    }

    discovery_viewer.reset();
    message_loop.reset();
    recorder.reset();
  };

  if VUNLIKELY (has_quit.load(std::memory_order_acquire)) {
    cleanup_early_exit();
    return -1;
  }

  vlink::BagWriter::Config config;
  config.tag_name = tag_name;
  config.cache_size = 1024LL * 1024LL * cache_size;
  config.wal_mode = wal_mode;
  config.compress = compress ? vlink::BagWriter::kCompressAuto : vlink::BagWriter::kCompressNone;
  config.enable_chunk_crc = enable_chunk_crc;
  config.max_row_count = max_row_count;
  config.max_bytes_size = 1024LL * 1024LL * 1024LL * max_bytes_size;
  config.enable_limit = enable_limit;
  config.split_name_by_time = split_name_by_time;
  config.split_by_size = 1024LL * 1024LL * 1024LL * split_by_size;
  config.split_by_time = split_by_time;
  config.max_split_count = max_split_count;
  config.begin_time = 0;
  config.compress_level = compress_level.load();
  config.max_task_depth = max_task_depth;
  config.max_memory_size = real_max_memory_size;
  config.sync_mode = sync_mode;
  config.optimize_on_exit = true;

  if (!ignore_compress.empty()) {
    config.ignore_compress_urls.insert(ignore_compress.begin(), ignore_compress.end());
  }

  std::unordered_set<std::string> target_urls_set(urls.begin(), urls.end());

  std::shared_ptr<vlink::BagPluginInterface> plugin_interface;

  if VUNLIKELY (load_bag_plugin(plugin, plugin_name, plugin_interface) != 0) {
    cleanup_early_exit();
    return -1;
  }

  try {
    recorder = vlink::BagWriter::create(path, config);
  } catch (vlink::Exception::RuntimeError&) {
    cleanup_early_exit();
    return -1;
  }

  if (plugin_interface) {
    recorder->bind_bag_interface(plugin_interface);
  }

  is_split_mode = recorder->is_split_mode();

  recorder->register_split_callback(
      [recorder_ptr = recorder.get(), &tracked, &subs_mtx](int split_index, const std::string& split_filename) {
        (void)split_filename;

        if (split_index == 0) {
          return;
        }

        std::lock_guard lock(subs_mtx);

        for (auto* item : tracked) {
          auto& [url, sub] = *item;
          sub.sample_loss();
          recorder_ptr->set_url_loss(url, sub.loss());
        }
      },
      true);

  auto subscribe = [&sub_map, &tracked, &subs_mtx, &native_ip, &recorder, &message_loop, &status, native_mode,
                    real_max_packet_size](const vlink::DiscoveryViewer::Info& info, bool getter_semantics) {
    std::shared_ptr<RawSub> sub;

    try {
      sub = std::make_shared<RawSub>(info.url, vlink::InitType::kWithoutInit);

      if (getter_semantics) {
        sub->mark_as_getter();
      }

      sub->set_safety_quit(true);
      sub->set_latency_and_lost_enabled(true);

      if (native_mode) {
        sub->set_property("dds.ip", native_ip);
      }

      sub->set_ser_type(info.ser_type, info.schema_type);

      if VUNLIKELY (!sub->init()) {
        return false;
      }
    } catch (const std::runtime_error&) {
      return false;
    }

    const auto initial = sub->get_lost();
    std::unique_lock lock(subs_mtx);
    auto [iter, inserted] = sub_map.try_emplace(info.url);
    auto& entry = iter->second;
    entry.node = sub;
    entry.getter_semantics = getter_semantics;
    entry.previous = initial;
    tracked.insert(&*iter);
    lock.unlock();

    auto on_data = [real_max_packet_size, sub_ptr = sub.get(), &url = iter->first, getter_semantics, &entry, &recorder,
                    &message_loop, &status](const vlink::Bytes& data) {
      if VUNLIKELY (has_quit || status.load(std::memory_order_relaxed) != 0) {
        return;
      }

      if VUNLIKELY (is_paused) {
        return;
      }

      if VUNLIKELY (data.size() > real_max_packet_size) {  // LIMIT SIZE
        ++entry.oversize;
        return;
      }

      vlink::Frame frame;
      frame.timestamp =
          vlink::Clock::is_sim_active() ? -1 : std::max<int64_t>(main_elapsed_timer.get() - pause_total_time, 0);
      frame.url = url;
      frame.ser_type = sub_ptr->get_ser_type();
      frame.schema_type = sub_ptr->get_schema_type();

      if VUNLIKELY (frame.ser_type.empty() && (frame.schema_type == vlink::SchemaType::kUnknown ||
                                               frame.schema_type == vlink::SchemaType::kRaw)) {
        frame.ser_type = "raw";
        frame.schema_type = vlink::SchemaType::kRaw;
      }

      frame.action_type = getter_semantics ? vlink::ActionType::kGet : vlink::ActionType::kSubscribe;
      frame.data = vlink::Bytes::shallow_copy(data.data(), data.size());

      const auto timestamp = recorder->push(frame);

      if VUNLIKELY (timestamp < 0) {
        ++entry.rejected;

        if (status.exchange(1, std::memory_order_relaxed) == 0) {
          message_loop->quit(true);
        }

        return;
      }

      if (!quiet_flag) {
        ++entry.submitted;

        if (detail_flag) {
          std::cout << "\033[2K\r";
          std::cout << std::fixed << std::setprecision(6) << timestamp / 1000000.0 << "s " << url << std::endl;
        } else {
          total_size.fetch_add(data.size(), std::memory_order_relaxed);
          data_has_changed.store(true, std::memory_order_relaxed);
        }
      }
    };

    bool listening = false;

    try {
      listening = sub->listen(std::move(on_data));
    } catch (const vlink::Exception::RuntimeError& e) {
      std::cerr << e.what() << std::endl;
    }

    if VUNLIKELY (!listening) {
      lock.lock();
      entry.sample_loss();
      entry.node.reset();
      lock.unlock();
      sub->deinit();

      if (inserted && entry.submitted == 0U && entry.oversize == 0U && entry.rejected == 0U) {
        lock.lock();
        tracked.erase(&*iter);
        sub_map.erase(iter);
      }

      return false;
    }

    return true;
  };

  auto update_urls_function = [&target_urls_set, &filter_list, &sub_map, &tracked, &subs_mtx, &subscribe,
                               black_mode](const std::vector<vlink::DiscoveryViewer::Info>& info_list) {
    if (!tracked.empty()) {
      std::unordered_set<std::string_view> current_urls;
      std::vector<std::shared_ptr<RawSub>> retired_subs;

      current_urls.reserve(info_list.size());

      for (const auto& info : info_list) {
        current_urls.emplace(info.url);
      }

      {
        std::lock_guard lock(subs_mtx);

        for (auto it = tracked.begin(); it != tracked.end();) {
          auto& [url, sub] = **it;

          if VUNLIKELY (sub.node && current_urls.count(url) == 0) {
            sub.sample_loss();
            retired_subs.emplace_back(std::move(sub.node));
          }

          if (!sub.node && (!is_split_mode || sub.loss() == 0.0)) {
            it = tracked.erase(it);
          } else {
            ++it;
          }
        }
      }
    }

    for (const auto& info : info_list) {
      if VUNLIKELY ((!(info.type & vlink::kPublisher) && !(info.type & vlink::kSetter)) ||
                    (!has_intra_bind && vlink::Url::is_intra_type(info.url))) {
        continue;
      }

      const bool getter_semantics = (info.type & vlink::kSetter) != 0;
      std::shared_ptr<RawSub> retired_sub;

      {
        std::lock_guard lock(subs_mtx);
        auto sub_iter = sub_map.find(info.url);

        if (sub_iter != sub_map.end() && sub_iter->second.node) {
          auto* target_sub = sub_iter->second.node.get();

          const auto current_schema_type = target_sub->get_schema_type();
          const auto expected_schema_type = (info.ser_type.empty() || info.schema_type == vlink::SchemaType::kUnknown)
                                                ? current_schema_type
                                                : info.schema_type;

          if VUNLIKELY (target_sub->get_ser_type() != info.ser_type || current_schema_type != expected_schema_type ||
                        sub_iter->second.getter_semantics != getter_semantics) {
            sub_iter->second.sample_loss();
            retired_sub = std::move(sub_iter->second.node);
          } else {
            continue;
          }
        }
      }

      retired_sub.reset();

      if (!target_urls_set.empty()) {
        const bool found = target_urls_set.count(info.url) != 0;

        if (found == black_mode) {
          continue;
        }
      }

      if (!filter_list.empty() && vlink::Helpers::matches_filter(info.url, filter_list) == black_mode) {
        continue;
      }

      (void)subscribe(info, getter_semantics);
    }
  };

  vlink::Timer duration_timer;

  if (duration > 0) {
    duration_timer.set_interval(duration * 1000);
    duration_timer.set_loop_count(1);
    duration_timer.attach(message_loop.get());
  }

  recorder->register_begin_handler([recorder_ptr = recorder.get(), &duration_timer, &quit_function, duration, deft,
                                    &target_urls_set, &message_loop, &discovery_viewer, &update_urls_function,
                                    &filter_list, &subscribe, &status]() {
    if VUNLIKELY (has_quit) {
      recorder_ptr->quit(true);
      return;
    }

    if (deft) {
      message_loop->post_task([&target_urls_set, &filter_list, &subscribe, &status, &quit_function]() {
        for (const auto& url : target_urls_set) {
          if (!filter_list.empty() && !vlink::Helpers::matches_filter(url, filter_list)) {
            continue;
          }

          vlink::DiscoveryViewer::Info info;
          info.url = url;

          if ((!has_intra_bind && vlink::Url::is_intra_type(url)) || !subscribe(info, false)) {
            std::cerr << "Failed to subscribe to " << url << "." << std::endl;
            status = 1;
            quit_function(0);
            return;
          }
        }
      });
    } else {
      discovery_viewer->post_task(
          [&discovery_viewer, &update_urls_function]() { update_urls_function(discovery_viewer->get_info_list()); });
      discovery_viewer->register_callback(update_urls_function);
    }

    if (duration > 0) {
      duration_timer.start([&quit_function] { quit_function(0); });
    }

    if (!quiet_flag && !detail_flag) {
      start_print(0, 0, 0, true);
    }
  });

  recorder->register_end_handler([]() {
    if (!quiet_flag && !detail_flag) {
      stop_print();
    }
  });

  split_index_callback = [recorder_ptr = recorder.get()]() -> int64_t {
    if VUNLIKELY (has_quit) {
      return 0;
    }

    return recorder_ptr->get_split_index();
  };

  {
    std::lock_guard lock(quit_state->mtx);
    quit_state->recorder = recorder;
  }

  if VLIKELY (!message_loop->is_ready_to_quit()) {
    if (!quiet_flag) {
      vlink::Utils::start_detect_keyboard([&quit_function](const std::string& key) {
        if (key == "q" || key == "esc") {
          quit_function(0);
        } else if (key == " ") {
          if (is_paused) {
            if VLIKELY (pause_elapsed_timer.is_active()) {
              pause_total_time += pause_elapsed_timer.get();
              pause_elapsed_timer.stop();
            }

            is_paused = false;
          } else {
            pause_elapsed_timer.start();
            is_paused = true;
          }

          reset_print();
        }
      });
    }

    main_elapsed_timer.start();

    recorder->run();

    while (has_quit && !is_broken) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    if (!quiet_flag) {
      vlink::Utils::stop_detect_keyboard();
      std::cout << std::endl;
      std::cout.flush();
    }
  }

  message_loop->quit(true);
  message_loop->wait_for_quit();

  stop_print();

  if (has_quit.exchange(true)) {
    while (!is_broken) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }

  if (quit_state->recorder) {
    quit_state->stop_inputs(*recorder);
    quit_state->recorder.reset();
  }

  quit_state->message_loop.reset();

  for (const auto& [url, sub] : sub_map) {
    recorder->set_url_loss(url, sub.loss());
  }

  duration_timer.stop();
  duration_timer.detach();
  discovery_viewer.reset();
  message_loop.reset();

  recorder->close();

  const bool writer_failed = recorder->fail();

  if VUNLIKELY (writer_failed) {
    status = 1;
  }

  if (!quiet_flag) {
    uint64_t max_received = 0U;
    uint64_t max_lost = 0U;
    size_t max_url = 0U;

    for (const auto& [url, sub] : sub_map) {
      max_received = std::max(max_received, sub.submitted + sub.oversize + sub.rejected);
      max_lost = std::max(max_lost, sub.samples ? sub.samples->lost : uint64_t{0U});
      max_url = std::max(max_url, url.size());
    }

    const int width = std::max(11, static_cast<int>(std::to_string(max_received).size()));
    const int lost_width = std::max(6, static_cast<int>(std::to_string(max_lost).size()));
    const int cols = vlink::Utils::get_terminal_size().first;
    const bool compact = cols > 0 && static_cast<size_t>(cols) < 4U * width + lost_width + 10U + max_url;
    std::cout << "Recording Summary\n";

    if (!compact && !sub_map.empty()) {
      std::cout << std::setw(width) << "[Received]" << "  " << std::setw(width) << "[Submitted]" << "  "
                << std::setw(width) << "[Oversize]" << "  " << std::setw(width) << "[Rejected]" << "  "
                << std::setw(lost_width) << "[Lost]" << "  [Url]\n";
    }

    for (const auto& [url, sub] : sub_map) {
      const auto received = sub.submitted + sub.oversize + sub.rejected;
      const auto lost = sub.samples && sub.samples->total > 0U ? std::to_string(sub.samples->lost) : "-";

      if (compact) {
        std::cout << url << "\n  Received:    " << received << "\n  Submitted:   " << sub.submitted
                  << "\n  Oversize:    " << sub.oversize << "\n  Rejected:    " << sub.rejected
                  << "\n  Lost:        " << lost << '\n';
      } else {
        std::cout << std::setw(width) << received << "  " << std::setw(width) << sub.submitted << "  "
                  << std::setw(width) << sub.oversize << "  " << std::setw(width) << sub.rejected << "  "
                  << std::setw(lost_width) << lost << "  " << url << '\n';
      }
    }

    std::cout << "Elapsed:       " << vlink::Helpers::format_milliseconds(main_elapsed_timer.get() / 1000, true)
              << '\n';

    if (!sync_mode) {
      std::cout << "Queue drain:   " << (quit_state->drained ? "OK" : "Not confirmed") << '\n';
    }

    std::cout << "Recording:     " << (status.load() == 0 ? "OK" : "Failed") << (writer_failed ? " (writer error)" : "")
              << std::endl;
  }

  recorder.reset();
  tracked.clear();
  sub_map.clear();

  return status.load();
}
