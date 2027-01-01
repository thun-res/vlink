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

#include "./eproto_common.h"

#ifdef VLINK_HAS_PROTOBUF_COMPILER

int start_eproto_pub(const std::string& url, const std::string& proto_dir, const std::string& prototxt_file,
                     const std::string& prototxt_content, const std::string& ser, vlink::SchemaType schema_type,
                     bool use_blob_encoding, bool native_mode, int times, int interval, bool use_json_format) {
  GOOGLE_PROTOBUF_VERIFY_VERSION;

  const std::string native_ip = native_mode ? vlink::Utils::get_native_ip() : std::string();

  if VUNLIKELY (!has_intra_bind && vlink::Url::is_intra_type(url)) {
    std::cerr << "Cannot pub intra url." << std::endl;
    has_quit = true;
    return -1;
  }

  std::shared_ptr<vlink::DiscoveryViewer> discovery_viewer;
  std::optional<RawPub> raw_pub;

  if (interval < 0) {
    interval = 0;
  }

  if VUNLIKELY (url.empty()) {
    std::cerr << "Url is empty." << std::endl;
    has_quit = true;
    return -1;
  }

  try {
    raw_pub.emplace(url, vlink::InitType::kWithoutInit);
  } catch (vlink::Exception::RuntimeError& e) {
    std::cerr << e.what() << std::endl;
    has_quit = true;
    return -1;
  }

  std::string target_ser = ser;

  if (target_ser.empty()) {
    try {
      vlink::DiscoveryViewer::FilterType filter_type = vlink::DiscoveryViewer::kFilterAvailable;

      if (native_mode) {
        filter_type = vlink::DiscoveryViewer::kFilterNative;
      }

      discovery_viewer = std::make_shared<vlink::DiscoveryViewer>(filter_type);
    } catch (vlink::Exception::RuntimeError& e) {
      std::cerr << e.what() << std::endl;
      has_quit = true;
      return -1;
    }

    discovery_viewer->async_run();
  }

  auto quit_function = [weak_viewer = std::weak_ptr<vlink::DiscoveryViewer>(discovery_viewer)](int) {
    if VUNLIKELY (has_quit.exchange(true, std::memory_order_relaxed)) {
      return;
    }

    auto viewer = weak_viewer.lock();

    if (viewer) {
      viewer->quit(true);
    }
  };

  vlink::Utils::register_terminate_signal(quit_function, true);

  auto target_schema_type = schema_type;
  vlink::ElapsedTimer elapsed;

  if (target_ser.empty()) {
    VLINK_TERM_OUT << "Information Collecting, Please Wait...";
    VLINK_TERM_OUT.flush();

    elapsed.start();
    int wait_ms = 500;

    while (!discovery_viewer->wait_for_quit(wait_ms)) {
      target_ser = discovery_viewer->get_ser_type(url);
      const auto remaining = kDiscoveryTimeoutMs - elapsed.get();

      if (!target_ser.empty() || remaining <= 0) {
        break;
      }

      wait_ms = static_cast<int>(std::min<int64_t>(remaining, 50));
    }

    VLINK_TERM_OUT << "\033[2K\r";
    VLINK_TERM_OUT.flush();

    if VUNLIKELY (discovery_viewer->is_ready_to_quit() || has_quit.load(std::memory_order_relaxed)) {
      has_quit = true;

      raw_pub.reset();
      discovery_viewer.reset();

      return 0;
    }

    if VUNLIKELY (target_ser.empty()) {
      std::cerr << "Cannot find ser for discovery." << std::endl;
      has_quit = true;
      return -1;
    }
  }

  if (target_schema_type == vlink::SchemaType::kUnknown && discovery_viewer) {
    target_schema_type = vlink::SchemaData::resolve_type(discovery_viewer->get_schema_type(url), target_ser);
  }

  if (target_schema_type == vlink::SchemaType::kUnknown) {
    target_schema_type = vlink::SchemaData::infer_ser_type(target_ser);
  }

  if (target_schema_type == vlink::SchemaType::kUnknown) {
    target_schema_type = vlink::SchemaType::kProtobuf;
  }

  const auto inferred_schema_type = vlink::SchemaData::infer_ser_type(target_ser);

  if VUNLIKELY (target_schema_type != vlink::SchemaType::kRaw && inferred_schema_type != vlink::SchemaType::kUnknown &&
                inferred_schema_type != target_schema_type) {
    std::cerr << "ser_type and encoding do not match." << std::endl;
    has_quit = true;
    return -1;
  }

  if VUNLIKELY (target_schema_type == vlink::SchemaType::kFlatbuffers) {
    std::cerr << "eproto pub does not support flatbuffers schema_type." << std::endl;
    has_quit = true;
    return -1;
  }

  if VUNLIKELY (discovery_viewer && discovery_viewer->is_ready_to_quit()) {
    has_quit = true;

    raw_pub.reset();
    discovery_viewer.reset();

    return 0;
  }

  const bool is_blob_type = target_schema_type == vlink::SchemaType::kRaw && use_blob_encoding;
  bool is_text_type = !is_blob_type && (target_schema_type == vlink::SchemaType::kRaw || is_text_ser_type(target_ser));

  if VUNLIKELY (target_schema_type != vlink::SchemaType::kProtobuf && target_schema_type != vlink::SchemaType::kRaw) {
    std::cerr << "eproto pub only supports protobuf or raw text/json payloads." << std::endl;
    has_quit = true;
    return -1;
  }

#ifndef VLINK_HAS_PROTOBUF_JSON_UTIL

  if VUNLIKELY (use_json_format && target_schema_type == vlink::SchemaType::kProtobuf) {
    std::cerr << "Current protobuf does not support JSON conversion." << std::endl;
    has_quit = true;
    return -1;
  }
#endif

  if (!prototxt_file.empty()) {
    try {
#ifdef _WIN32
      auto filesys_prototxt_file = std::filesystem::path(vlink::Helpers::string_to_wstring(prototxt_file));
#else
      auto filesys_prototxt_file = std::filesystem::path(prototxt_file);
#endif

      if VUNLIKELY (!std::filesystem::exists(filesys_prototxt_file)) {
        std::cerr << "Proto txt file does not exist." << std::endl;
        has_quit = true;
        return -1;
      }

      if VUNLIKELY (!std::filesystem::is_regular_file(filesys_prototxt_file)) {
        std::cerr << "Proto txt file is not a file." << std::endl;
        has_quit = true;
        return -1;
      }
    } catch (std::filesystem::filesystem_error& e) {
      std::cerr << e.what() << std::endl;
      has_quit = true;
      return -1;
    }
  }

  vlink::Bytes raw_data;

  if ((is_blob_type || is_text_type) && !prototxt_file.empty()) {
    std::string payload;

    if VUNLIKELY (!load_text_for_file(prototxt_file, payload)) {
      std::cerr << "load_text_for_file failed." << std::endl;
      has_quit = true;
      return -1;
    }

    raw_data = vlink::Bytes::from_string(payload);
  } else if (is_blob_type) {
    bool ok = false;
    raw_data = vlink::Bytes::from_user_input(prototxt_content, &ok);

    if VUNLIKELY (!ok) {
      std::cerr << "Blob content must be hex bytes." << std::endl;
      has_quit = true;
      return -1;
    }
  } else if (is_text_type) {
    raw_data = vlink::Bytes::from_string(prototxt_content);
  } else {
    ProtoMessage proto;
    const int result = proto.load(proto_dir, target_ser);

    if VUNLIKELY (result != 0) {
      has_quit = true;
      return result;
    }

    auto* root_msg = proto.message.get();

    if (use_json_format) {
#ifdef VLINK_HAS_PROTOBUF_JSON_UTIL
      std::string json_error;

      if (prototxt_file.empty()) {
        if VUNLIKELY (!load_proto_for_json_string(prototxt_content, root_msg, &json_error)) {
          std::cerr << "load_proto_for_json_string failed.";

          if (!json_error.empty()) {
            std::cerr << " " << json_error;
          }

          std::cerr << std::endl;
          has_quit = true;
          return -1;
        }
      } else {
        if VUNLIKELY (!load_proto_for_json_file(prototxt_file, root_msg, &json_error)) {
          std::cerr << "load_proto_for_json_file failed.";

          if (!json_error.empty()) {
            std::cerr << " " << json_error;
          }

          std::cerr << std::endl;
          has_quit = true;
          return -1;
        }
      }
#endif
    } else {
      if (prototxt_file.empty()) {
        if VUNLIKELY (!load_proto_for_string(prototxt_content, root_msg)) {
          std::cerr << "load_proto_for_string failed." << std::endl;
          has_quit = true;
          return -1;
        }
      } else {
        if VUNLIKELY (!load_proto_for_file(prototxt_file, root_msg)) {
          std::cerr << "load_proto_for_file failed." << std::endl;
          has_quit = true;
          return -1;
        }
      }
    }

    const size_t msg_size = root_msg->ByteSizeLong();

    if VUNLIKELY (msg_size > static_cast<size_t>(std::numeric_limits<int>::max())) {
      std::cerr << "Protobuf message size exceeds serialization limit." << std::endl;
      has_quit = true;
      return -1;
    }

    raw_data = vlink::Bytes::create(msg_size);

    bool ret = root_msg->SerializePartialToArray(raw_data.data(), static_cast<int>(raw_data.size()));

    if VUNLIKELY (!ret) {
      std::cerr << "SerializePartialToArray failed." << std::endl;
      has_quit = true;
      return -1;
    }
  }

  if (native_mode) {
    raw_pub->set_property("dds.ip", native_ip);
  }

  raw_pub->set_ser_type(target_ser, target_schema_type);

  try {
    if VUNLIKELY (!raw_pub->init()) {
      std::cerr << "Failed to initialize publisher." << std::endl;
      has_quit = true;
      return -1;
    }
  } catch (vlink::Exception::RuntimeError& e) {
    std::cerr << e.what() << std::endl;
    has_quit = true;
    return -1;
  }

  vlink::Utils::start_detect_keyboard([&quit_function](const std::string& key) {
    if (key == "q" || key == "esc") {
      quit_function(0);
    } else if (key == " ") {
      if (is_paused) {
        is_paused = false;
      } else {
        is_paused = true;
      }
    }
  });

  elapsed.start();
  bool matched = raw_pub->has_subscribers();

  while (!matched && !has_quit.load(std::memory_order_relaxed)) {
    const auto remaining = kDiscoveryTimeoutMs - elapsed.get();

    if (remaining <= 0) {
      break;
    }

    matched = raw_pub->wait_for_subscribers(std::chrono::milliseconds(std::min<int64_t>(remaining, 50)));
  }

  if VUNLIKELY (!matched || (discovery_viewer && discovery_viewer->get_ser_type(url) != target_ser)) {
    vlink::Utils::stop_detect_keyboard();

    if VUNLIKELY (has_quit.exchange(true, std::memory_order_relaxed)) {
      return 0;
    }

    if (matched) {
      std::cerr << "Serialization type changed during discovery." << std::endl;
    } else {
      std::cerr << "No subscribers matched within " << kDiscoveryTimeoutMs << " ms." << std::endl;
    }

    return -1;
  }

  elapsed.restart();

  int dx = 0;
  int64_t paused_elapsed = 0;
  bool published = false;

  for (int64_t i = 0; i < times || times <= 0; ++i) {
    if (has_quit.load(std::memory_order_relaxed)) {
      break;
    }

    if (is_paused) {
      const int64_t pause_begin = elapsed.get();

      while (is_paused && !has_quit) {
        if (discovery_viewer) {
          if (discovery_viewer->wait_for_quit(10)) {
            break;
          }
        } else {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      }

      paused_elapsed += std::max<int64_t>(elapsed.get() - pause_begin, 0);

      if (has_quit || (discovery_viewer && discovery_viewer->is_ready_to_quit())) {
        break;
      }
    }

    published |= raw_pub->publish(raw_data);

    dx = static_cast<int>((i + 1) * interval - (elapsed.get() - paused_elapsed));

    if (dx < 0) {
      dx = 0;
    }

    if (discovery_viewer) {
      if (discovery_viewer->wait_for_quit(dx)) {
        break;
      }
    } else {
      if VUNLIKELY (has_quit) {
        break;
      }

      while (dx > 0 && !has_quit.load(std::memory_order_relaxed)) {
        const int wait_ms = std::min(dx, 100);
        std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
        dx -= wait_ms;
      }

      if VUNLIKELY (has_quit) {
        break;
      }
    }
  }

  if (discovery_viewer) {
    discovery_viewer->quit(true);
    discovery_viewer->wait_for_quit();
  }

  const bool completed = times > 0 && !has_quit;
  has_quit = true;

  const auto transport = raw_pub->get_transport_type();

  if (completed && published &&
      (transport == vlink::TransportType::kDds || transport == vlink::TransportType::kDdsc ||
       transport == vlink::TransportType::kDdsr)) {
    raw_pub->set_property("cli.wait_ack", "1");
  }

  vlink::Utils::stop_detect_keyboard();
  // VLINK_TERM_OUT << std::endl;
  VLINK_TERM_OUT.flush();

  raw_pub.reset();
  discovery_viewer.reset();

  if (completed && !published) {
    std::cerr << "No messages were published." << std::endl;
    return -1;
  }

  return 0;
}

#endif
