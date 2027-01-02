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

#include "./trigger_common.h"

struct DaemonOptions final {
  std::string method_url{kDefaultMethodUrl};
  bool allow_outside_dir{true};
  std::string bag_plugin_lib;
  std::string bag_plugin_dir;
  std::string trigger_plugin_lib;
  std::string trigger_plugin_dir;
  std::string trigger_plugin_config;
};

static std::string to_lower(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });

  return text;
}

static bool mb_to_bytes(double megabytes, const std::string& field_name, int64_t& result) {
  constexpr int64_t kBytesPerMegabyte = 1024LL * 1024LL;
  constexpr int64_t kMaxMegabytes = std::numeric_limits<int64_t>::max() / kBytesPerMegabyte;

  if VUNLIKELY (!std::isfinite(megabytes)) {
    std::cerr << field_name << " must be finite." << std::endl;
    return false;
  } else if VUNLIKELY (megabytes < 0.0) {
    std::cerr << field_name << " must be non-negative." << std::endl;
    return false;
  } else if VUNLIKELY (megabytes > static_cast<double>(kMaxMegabytes)) {
    std::cerr << field_name << " exceeds the int64 byte range." << std::endl;
    return false;
  }

  result = static_cast<int64_t>(megabytes * static_cast<double>(kBytesPerMegabyte));

  return true;
}

static bool read_inheritable_mb(const nlohmann::ordered_json& item, const char* key, const std::string& field_name,
                                int64_t& result) {
  const auto megabytes = item.at(key).get<double>();

  if (megabytes < 0.0) {
    result = -1;
    return true;
  }

  return mb_to_bytes(megabytes, field_name, result);
}

static bool read_ms(const nlohmann::ordered_json& data, const std::string& field_name, int64_t& result,
                    bool inherit_negative = false) {
  const auto& input = data.at(field_name);

  if (inherit_negative && input.is_number() && input.get<double>() < 0.0) {
    result = -1;
    return true;
  }

  if (input.is_number_float()) {
    const auto value = input.get<double>();

    if VUNLIKELY (!std::isfinite(value) || value < 0.0 ||
                  value >= static_cast<double>(std::numeric_limits<int64_t>::max())) {
      std::cerr << field_name << " must be a non-negative value in the int64 millisecond range." << std::endl;
      return false;
    }
  } else if (input.is_number_unsigned() &&
             input.get<uint64_t>() > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    std::cerr << field_name << " exceeds the int64 millisecond range." << std::endl;
    return false;
  }

  const auto value = input.get<int64_t>();

  if VUNLIKELY (value < 0) {
    std::cerr << field_name << " must be non-negative." << std::endl;
    return false;
  }

  result = value;
  return true;
}

static bool parse_trigger_window(const nlohmann::ordered_json& request, const char* field_name, int64_t& result,
                                 std::string& error) {
  if (!request.contains(field_name)) {
    result = -1;
    return true;
  }

  const auto& value = request.at(field_name);

  if (value.is_number_unsigned()) {
    const auto unsigned_value = value.get<uint64_t>();

    if VUNLIKELY (unsigned_value > static_cast<uint64_t>(vlink::TriggerRecorder::kMaxWindowMs)) {
      error = std::string(field_name) + " exceeds the supported millisecond range";
      return false;
    }

    result = static_cast<int64_t>(unsigned_value);
    return true;
  }

  if VUNLIKELY (!value.is_number_integer()) {
    error = std::string(field_name) + " must be an integer";
    return false;
  }

  const auto signed_value = value.get<int64_t>();

  if VUNLIKELY (!is_valid_trigger_window(signed_value)) {
    error = std::string(field_name) + " must be -1 or a non-negative millisecond value";
    return false;
  }

  result = signed_value;

  return true;
}

static bool path_is_within(const std::filesystem::path& root, const std::filesystem::path& candidate) {
  auto root_iter = root.begin();
  auto candidate_iter = candidate.begin();

  for (; root_iter != root.end(); ++root_iter) {
    if (root_iter->empty()) {
      continue;
    }

    if VUNLIKELY (candidate_iter == candidate.end() || *candidate_iter != *root_iter) {
      return false;
    }

    ++candidate_iter;
  }

  return true;
}

static bool resolve_out_path(std::filesystem::path& path, const char* label, std::string& error) {
  static constexpr size_t kMaxSymlinkHops = 40;

  for (size_t hop = 0; hop <= kMaxSymlinkHops; ++hop) {
    std::error_code ec;
    path = std::filesystem::weakly_canonical(path, ec);

    if VUNLIKELY (ec) {
      error = std::string("cannot canonicalize ") + label + ": " + ec.message();
      return false;
    }

    std::filesystem::path probe = path.root_path();
    const auto rel = path.relative_path();
    bool expanded = false;

    for (auto it = rel.begin(); it != rel.end(); ++it) {
      if (it->empty()) {
        continue;
      }

      probe /= *it;

      std::error_code st_ec;
      const auto st = std::filesystem::symlink_status(probe, st_ec);

      if (!st_ec && std::filesystem::is_symlink(st)) {
        if VUNLIKELY (hop == kMaxSymlinkHops) {
          error = std::string("too many symbolic link levels in ") + label;
          return false;
        }

        std::error_code link_ec;
        auto target = std::filesystem::read_symlink(probe, link_ec);

        if VUNLIKELY (link_ec || target.empty()) {
          error = std::string("cannot read symbolic link in ") + label;
          return false;
        }

        std::filesystem::path next = target.is_absolute() ? target : (probe.parent_path() / target);

        for (auto tail = std::next(it); tail != rel.end(); ++tail) {
          next /= *tail;
        }

        path = std::move(next);
        expanded = true;
        break;
      }
    }

    if (!expanded) {
      return true;
    }
  }

  return false;
}

static bool validate_out_file(const std::string& requested, const std::string& dump_dir,
                              const std::string& expected_suffix, bool allow_outside_dir, std::string& normalized,
                              std::string& error) {
  if (requested.empty()) {
    normalized.clear();
    return true;
  }

  const std::filesystem::path requested_path(requested);

  if VUNLIKELY (to_lower(requested_path.extension().string()) != expected_suffix) {
    error = "out_file suffix must be " + expected_suffix;
    return false;
  }

  std::error_code ec;
  auto root = std::filesystem::absolute(std::filesystem::path(dump_dir), ec);

  if VUNLIKELY (ec) {
    error = "cannot resolve dump_dir: ";
    error += ec.message();
    return false;
  }

  if VUNLIKELY (!resolve_out_path(root, "dump_dir", error)) {
    return false;
  }

  auto candidate = requested_path.is_absolute() ? requested_path : root / requested_path;

  if VUNLIKELY (!resolve_out_path(candidate, "out_file", error)) {
    return false;
  }

  if VUNLIKELY (to_lower(candidate.extension().string()) != expected_suffix) {
    error = "out_file suffix must be " + expected_suffix;
    return false;
  }

  if VUNLIKELY (!allow_outside_dir && !path_is_within(root, candidate)) {
    error = "out_file must be inside dump_dir unless allow_outside_dir is true";
    return false;
  }

  normalized = candidate.string();

  return true;
}

static bool parse_config(const std::string& path, vlink::TriggerRecorder::Config& config, DaemonOptions& options) {
  std::ifstream file(path);

  if VUNLIKELY (!file.is_open()) {
    std::cerr << "Cannot open config: " << path << std::endl;
    return false;
  }

  nlohmann::ordered_json data;

  try {
    file >> data;

    if VUNLIKELY (!data.is_object()) {
      std::cerr << "Config root must be a JSON object." << std::endl;
      return false;
    }

    if (data.contains("method_url")) {
      options.method_url = data.at("method_url").get<std::string>();
    }

    if (data.contains("dump_dir")) {
      config.dump_dir = data.at("dump_dir").get<std::string>();
    }

    if (data.contains("allow_outside_dir")) {
      options.allow_outside_dir = data.at("allow_outside_dir").get<bool>();
    }

    if (data.contains("file_type")) {
      const std::string file_type = to_lower(data.at("file_type").get<std::string>());

      if (file_type == "vcap" || file_type == "mcap") {
        config.file_type = vlink::TriggerRecorder::kVcap;
      } else if (file_type == "vdb") {
        config.file_type = vlink::TriggerRecorder::kVdb;
      } else {
        std::cerr << "Warning: unknown file_type '" << file_type << "', using vdb." << std::endl;
        config.file_type = vlink::TriggerRecorder::kVdb;
      }
    }

    if (data.contains("default_pre_ms")) {
      if VUNLIKELY (!read_ms(data, "default_pre_ms", config.default_pre_ms)) {
        return false;
      }
    }

    if (data.contains("default_post_ms")) {
      if VUNLIKELY (!read_ms(data, "default_post_ms", config.default_post_ms)) {
        return false;
      }
    }

    if (data.contains("default_max_packet_size")) {
      if VUNLIKELY (!mb_to_bytes(data.at("default_max_packet_size").get<double>(), "default_max_packet_size",
                                 config.default_max_packet_size)) {
        return false;
      }
    }

    if (data.contains("default_max_size")) {
      if VUNLIKELY (!mb_to_bytes(data.at("default_max_size").get<double>(), "default_max_size",
                                 config.default_max_size)) {
        return false;
      }
    }

    if (data.contains("max_cache_size")) {
      if VUNLIKELY (!mb_to_bytes(data.at("max_cache_size").get<double>(), "max_cache_size", config.max_cache_size)) {
        return false;
      }
    }

    if (data.contains("retention_guard_ms")) {
      if VUNLIKELY (!read_ms(data, "retention_guard_ms", config.retention_guard_ms)) {
        return false;
      }
    }

    if (data.contains("max_dump_file_count")) {
      const auto count = std::trunc(data.at("max_dump_file_count").get<double>());

      if VUNLIKELY (!(count >= std::numeric_limits<int>::min() && count <= std::numeric_limits<int>::max())) {
        std::cerr << "max_dump_file_count exceeds the supported integer range." << std::endl;
        return false;
      }

      config.max_dump_file_count = static_cast<int>(count);
    }

    if (data.contains("enable_compress")) {
      config.enable_compress = data.at("enable_compress").get<bool>();
    }

    if (data.contains("enable_chunk_crc")) {
      config.enable_chunk_crc = data.at("enable_chunk_crc").get<bool>();
    }

    if (data.contains("busy_skip_data")) {
      config.busy_skip_data = data.at("busy_skip_data").get<bool>();
    }

    if (data.contains("destroy_on_offline")) {
      config.destroy_on_offline = data.at("destroy_on_offline").get<bool>();
    }

    if (data.contains("overflow")) {
      const std::string overflow = to_lower(data.at("overflow").get<std::string>());

      if (overflow == "drop" || overflow == "drop_newest") {
        config.overflow = vlink::TriggerRecorder::kDropNewest;
      } else if (overflow == "cover" || overflow == "cover_oldest") {
        config.overflow = vlink::TriggerRecorder::kCoverOldest;
      } else {
        std::cerr << "Warning: unknown overflow '" << overflow << "', using drop." << std::endl;
        config.overflow = vlink::TriggerRecorder::kDropNewest;
      }
    }

    if (data.contains("sleep_interval_mb")) {
      if VUNLIKELY (!mb_to_bytes(data.at("sleep_interval_mb").get<double>(), "sleep_interval_mb",
                                 config.sleep_interval)) {
        return false;
      }
    }

    if (data.contains("sleep_time_ms")) {
      if VUNLIKELY (!read_ms(data, "sleep_time_ms", config.sleep_time_ms)) {
        return false;
      }
    }

    if (data.contains("discovery_filter")) {
      const std::string filter = to_lower(data.at("discovery_filter").get<std::string>());

      if (filter == "native") {
        config.discovery_filter = vlink::DiscoveryViewer::kFilterNative;
      } else if (filter == "none") {
        config.discovery_filter = vlink::DiscoveryViewer::kFilterNone;
      } else if (filter == "available") {
        config.discovery_filter = vlink::DiscoveryViewer::kFilterAvailable;
      } else {
        std::cerr << "Warning: unknown discovery_filter '" << filter << "', using available." << std::endl;
        config.discovery_filter = vlink::DiscoveryViewer::kFilterAvailable;
      }
    }

    if (data.contains("whitelist")) {
      config.whitelist = data.at("whitelist").get<std::vector<std::string>>();
    }

    if (data.contains("blacklist")) {
      config.blacklist = data.at("blacklist").get<std::vector<std::string>>();
    }

    if (data.contains("bag_plugin")) {
      options.bag_plugin_lib = data.at("bag_plugin").get<std::string>();
    }

    if (data.contains("bag_plugin_dir")) {
      options.bag_plugin_dir = data.at("bag_plugin_dir").get<std::string>();
    }

    if (data.contains("trigger_plugin")) {
      options.trigger_plugin_lib = data.at("trigger_plugin").get<std::string>();
    }

    if (data.contains("trigger_plugin_dir")) {
      options.trigger_plugin_dir = data.at("trigger_plugin_dir").get<std::string>();
    }

    if (data.contains("trigger_plugin_config")) {
      options.trigger_plugin_config = data.at("trigger_plugin_config").get<std::string>();
    }

    if (data.contains("url_overrides")) {
      for (const auto& [url, item] : data.at("url_overrides").get_ref<const nlohmann::ordered_json::object_t&>()) {
        vlink::TriggerRecorder::UrlConfig uc;

        if (item.contains("pre_ms") && !read_ms(item, "pre_ms", uc.pre_ms, true)) {
          return false;
        }

        if (item.contains("post_ms") && !read_ms(item, "post_ms", uc.post_ms, true)) {
          return false;
        }

        if (item.contains("max_packet_size")) {
          if VUNLIKELY (!read_inheritable_mb(item, "max_packet_size", "url_overrides." + url + ".max_packet_size",
                                             uc.max_packet_size)) {
            return false;
          }
        }

        if (item.contains("max_size")) {
          if VUNLIKELY (!read_inheritable_mb(item, "max_size", "url_overrides." + url + ".max_size", uc.max_size)) {
            return false;
          }
        }

        if (item.contains("only_front")) {
          uc.only_front = item.at("only_front").get<bool>();
        }

        if (item.contains("only_back")) {
          uc.only_back = item.at("only_back").get<bool>();
        }

        config.url_overrides.emplace(url, uc);
      }
    }
  } catch (const std::exception& e) {
    std::cerr << "Parse config failed: " << e.what() << std::endl;
    return false;
  }

  return true;
}

static vlink::TriggerRecorder::CaptureCallback capture_logger() {
  if (!VLINK_LOG_IS_WRITABLE(vlink::Logger::kInfo)) {
    return {};
  }

  const int cols = vlink::Utils::get_terminal_size().first;
  return [cols, first = true](const std::string& url, const vlink::TriggerRecorder::CaptureInfo& info) mutable {
    const auto begin = info.frame_count > 0 ? std::to_string(info.first_us) : "-";
    const auto end = info.frame_count > 0 ? std::to_string(info.last_us) : "-";
    const auto span = info.frame_count > 0 ? std::to_string(info.last_us - info.first_us) : "-";
    const auto gap = info.frame_count > 1 ? std::to_string(info.max_gap_us) : "-";

    if (cols > 0 && cols < 128) {
      VLOG_I("vlink-trigger: capture ", url, "\n  Pre (ms):     ", info.pre_ms, "\n  Post (ms):    ", info.post_ms,
             "\n  Frames:       ", info.frame_count, "\n  First (us):   ", begin, "\n  Last (us):    ", end,
             "\n  Span (us):    ", span, "\n  Max gap (us): ", gap);
      return;
    }

    if (first) {
      CLOG_I("%10s  %10s  %10s  %14s  %14s  %13s  %13s  %s", "[Pre ms]", "[Post ms]", "[Frames]", "[First us]",
             "[Last us]", "[Span us]", "[Max gap us]", "[Url]");
      first = false;
    }

    CLOG_I("%10jd  %10jd  %10jd  %14s  %14s  %13s  %13s  %s", static_cast<intmax_t>(info.pre_ms),
           static_cast<intmax_t>(info.post_ms), static_cast<intmax_t>(info.frame_count), begin.c_str(), end.c_str(),
           span.c_str(), gap.c_str(), url.c_str());
  };
}

int run_daemon(const DaemonArguments& arguments) {
  vlink::TriggerRecorder::Config config;
  DaemonOptions options;

  if VUNLIKELY (!arguments.config_path.empty() && !parse_config(arguments.config_path, config, options)) {
    return 1;
  }

#ifndef VLINK_ENABLE_SQLITE
  if (config.file_type == vlink::TriggerRecorder::kVdb) {
    std::cerr << "VDB requires SQLite support. Set file_type to vcap." << std::endl;
    return 1;
  }
#endif

  if (arguments.bag_plugin_lib) {
    options.bag_plugin_lib = *arguments.bag_plugin_lib;
  }

  if (arguments.trigger_plugin_lib) {
    options.trigger_plugin_lib = *arguments.trigger_plugin_lib;
  }

  if (arguments.trigger_plugin_config) {
    options.trigger_plugin_config = *arguments.trigger_plugin_config;
  }

  if (config.dump_dir.empty()) {
    config.dump_dir = vlink::Utils::get_tmp_dir() + "/vlink-trigger";
  }

  std::error_code dump_dir_error;
  const auto absolute_dump_dir = std::filesystem::absolute(config.dump_dir, dump_dir_error);

  if VUNLIKELY (dump_dir_error) {
    std::cerr << "Cannot resolve dump_dir: " << dump_dir_error.message() << std::endl;
    return 1;
  }

  config.dump_dir = absolute_dump_dir.lexically_normal().string();

  if (arguments.native_mode) {
    config.discovery_filter = vlink::DiscoveryViewer::kFilterNative;
  }

  if VUNLIKELY (!vlink::Utils::check_singleton("vlink-trigger")) {
    std::cerr << "vlink-trigger is already running." << std::endl;
    return 1;
  }

  vlink::Plugin plugin_loader;
  std::shared_ptr<vlink::BagPluginInterface> bag_plugin;
  std::shared_ptr<vlink::TriggerPluginInterface> trigger_plugin;

  if (!options.bag_plugin_lib.empty()) {
    bag_plugin = plugin_loader.load<vlink::BagPluginInterface>(options.bag_plugin_lib, 2, 0, options.bag_plugin_dir);

    if VUNLIKELY (!bag_plugin) {
      std::cerr << "Failed to load bag plugin '" << options.bag_plugin_lib << "'." << std::endl;
      return 1;
    }
  }

  if (!options.trigger_plugin_lib.empty()) {
    trigger_plugin =
        plugin_loader.load<vlink::TriggerPluginInterface>(options.trigger_plugin_lib, 2, 0, options.trigger_plugin_dir);

    if VUNLIKELY (!trigger_plugin) {
      std::cerr << "Failed to load trigger plugin '" << options.trigger_plugin_lib << "'." << std::endl;
      return 1;
    }

    if VUNLIKELY (!trigger_plugin->init(options.trigger_plugin_config)) {
      std::cerr << "Failed to initialize trigger plugin '" << options.trigger_plugin_lib << "'." << std::endl;
      return 1;
    }
  }

  std::string native_ip;

  if (arguments.native_mode) {
    native_ip = vlink::Utils::get_native_ip();
  }

  std::unique_ptr<vlink::TriggerRecorder> recorder;

  try {
    recorder = std::make_unique<vlink::TriggerRecorder>(
        config, [native_mode = arguments.native_mode, native_ip = std::move(native_ip)](const std::string& url,
                                                                                        vlink::InitType type) {
          auto sub = vlink::TriggerRecorder::RawSub::create_shared(url, type);

          if (native_mode && sub) {
            sub->set_property("dds.ip", native_ip);
          }

          return sub;
        });
  } catch (const std::exception& e) {
    std::cerr << "Failed to initialize trigger recorder: " << e.what() << std::endl;
    return 1;
  }

  if (trigger_plugin) {
    recorder->bind_trigger_interface(trigger_plugin);
  }

  if (bag_plugin) {
    recorder->bind_bag_interface(bag_plugin);
  }

  if VUNLIKELY (!recorder->async_run()) {
    std::cerr << "Failed to start trigger recorder." << std::endl;
    return 1;
  }

  recorder->invoke_task([]() {}).wait();

  std::shared_ptr<vlink::Server<std::string, std::string>> server;

  try {
    server = vlink::Server<std::string, std::string>::create_shared(options.method_url);
  } catch (const std::exception& e) {
    std::cerr << "Invalid method_url (" << options.method_url << "): " << e.what() << std::endl;
    recorder->quit();
    recorder->wait_for_quit();
    return 1;
  }

  server->set_safety_quit(true);

  const bool allow_outside_dir = options.allow_outside_dir;
  std::string expected_suffix = config.file_type == vlink::TriggerRecorder::kVcap ? ".vcap" : ".vdb";

  const bool listening =
      server->listen([&recorder, allow_outside_dir, dump_dir = std::move(config.dump_dir),
                      expected_suffix = std::move(expected_suffix)](const std::string& request, std::string& response) {
        nlohmann::ordered_json resp;
        resp["ok"] = false;
        resp["error_code"] = 0;
        resp["error_string"] = "";

        try {
          const nlohmann::ordered_json req = nlohmann::ordered_json::parse(request);

          if VUNLIKELY (req.value("type", std::string()) != "dump") {
            resp["error_code"] = 3;
            resp["error_string"] = "Unknown request type";
            VLOG_W("vlink-trigger: unknown request type");
            response = resp.dump(-1, ' ', false, nlohmann::ordered_json::error_handler_t::replace);

            return;
          }

          vlink::TriggerRecorder::TriggerParams params;
          const std::string requested_out_file = req.value("out_file", std::string());
          std::string request_error;

          if VUNLIKELY (!validate_out_file(requested_out_file, dump_dir, expected_suffix, allow_outside_dir,
                                           params.out_file, request_error) ||
                        !parse_trigger_window(req, "pre_ms", params.pre_ms, request_error) ||
                        !parse_trigger_window(req, "post_ms", params.post_ms, request_error)) {
            resp["error_code"] = 4;
            resp["error_string"] = "Invalid request: " + request_error;
            VLOG_W("vlink-trigger: invalid dump request: ", request_error);
            response = resp.dump(-1, ' ', false, nlohmann::ordered_json::error_handler_t::replace);
            return;
          }

          params.reason = req.value("reason", std::string());
          params.name_hint = req.value("name_hint", std::string());
          params.filter_str = req.value("filter_str", std::string());
          params.black_mode = req.value("black_mode", false);

          if (req.contains("whitelist")) {
            for (const auto& url : req.at("whitelist").get_ref<const nlohmann::ordered_json::array_t&>()) {
              params.whitelist.emplace(url.get<std::string>());
            }
          }

          if (req.contains("blacklist")) {
            for (const auto& url : req.at("blacklist").get_ref<const nlohmann::ordered_json::array_t&>()) {
              params.blacklist.emplace(url.get<std::string>());
            }
          }

          VLOG_I("vlink-trigger: dump request received reason=", params.reason, " pre_ms=", params.pre_ms,
                 " post_ms=", params.post_ms, " whitelist=", params.whitelist.size(),
                 " blacklist=", params.blacklist.size());

          std::string accepted_out_file;
          const bool ok = recorder->dump(params, accepted_out_file, capture_logger());

          resp["ok"] = ok;

          if VUNLIKELY (!ok) {
            resp["error_code"] = 1;
            resp["error_string"] = "Recorder is busy or not running";
            VLOG_W("vlink-trigger: dump request rejected: recorder is busy or not running");
          } else {
            resp["out_file"] = accepted_out_file;
            VLOG_I("vlink-trigger: dump request accepted -> ", accepted_out_file);
          }
        } catch (const std::exception& e) {
          resp["ok"] = false;
          resp["error_code"] = 4;
          resp["error_string"] = std::string("Invalid request: ") + e.what();
          VLOG_W("vlink-trigger: invalid dump request: ", e.what());
        }

        response = resp.dump(-1, ' ', false, nlohmann::ordered_json::error_handler_t::replace);
      });

  if VUNLIKELY (!listening) {
    std::cerr << "Failed to listen on " << options.method_url << "." << std::endl;
    recorder->quit();
    recorder->wait_for_quit();
    return 1;
  }

  struct QuitState final {
    std::mutex mtx;
    vlink::ConditionVariable cv;
    bool quit_flag{false};
  };

  auto quit_state = std::make_shared<QuitState>();

  vlink::Utils::register_terminate_signal(
      [quit_state](int) {
        {
          std::lock_guard lock(quit_state->mtx);
          quit_state->quit_flag = true;
        }

        quit_state->cv.notify_all();
      },
      true);

  VLOG_I("vlink-trigger daemon started, method_url=", options.method_url);

  {
    std::unique_lock lock(quit_state->mtx);
    quit_state->cv.wait(lock, [&quit_state] { return quit_state->quit_flag; });
  }

  server.reset();

  while (recorder->is_dumping()) {
    const double rate = vlink::Clock::get_rate();

    if (vlink::Clock::is_paused() || !std::isfinite(rate) || rate <= 0.0) {
      recorder->post_task([]() {});
      recorder->wait_for_idle();
      break;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  recorder->quit();
  recorder->wait_for_quit();

  return 0;
}
