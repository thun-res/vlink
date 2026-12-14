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

#pragma once

#include <vlink/base/logger.h>
#ifdef VLINK_SUPPORT_SHM
#include <vlink/transports/shm_transport.h>
#endif
//
#include <cstdint>
#include <memory>
#include <string>

#include "./launcher_channel.h"
#include "private/url_resolution.h"

namespace vlink {

namespace launcher {

static constexpr size_t kMaxLogTextSize = 16U * 1024U;

struct LogPacket final {
  std::string hostname;
  std::string app;
  std::string text;
  uint64_t timestamp_ns{0U};
  int32_t pid{0};
  uint8_t level{0U};

  template <typename SerializerT>
  void serialize(SerializerT& s) {
    s.ext(*this, bitsery::ext::Growable{}, [](SerializerT& sub, LogPacket& obj) {
      sub(bounded(sub, obj.hostname, kMaxNameSize), bounded(sub, obj.app, kMaxNameSize));
      sub(obj.pid, obj.level, obj.timestamp_ns, bounded(sub, obj.text, kMaxLogTextSize));
    });
  }

  bool operator>>(Bytes& des) const noexcept {
    return encode_to_bytes(*this, des, 25U + hostname.size() + app.size() + text.size());
  }

  bool operator<<(const Bytes& src) noexcept {
    return decode_from_bytes(src, *this) && pid > 0 && level <= Logger::kFatal;
  }
};

template <typename NodeT>
bool open_log_channel(std::unique_ptr<NodeT>& out, const std::string& url, const TransportOpts& opts,
                      std::string* error_msg) {
  const auto scheme = inspect_url_transport(url, opts.scheme).scheme;
#ifdef VLINK_SUPPORT_SHM
  if (scheme == "shm" && !ShmTransport::has_roudi_inited() && !ShmTransport::has_roudi_running()) {
    launcher_set_error(error_msg, "Launcher logging over shm:// requires a running RouDi.");
    return false;
  }
#endif

  try {
    auto node = std::make_unique<NodeT>(url, InitType::kWithoutInit);
    apply_channel_options(*node, scheme, opts);

    if (!node->init()) {
      launcher_set_error(error_msg, "Failed to initialize the launcher log channel.");
      return false;
    }

    out = std::move(node);
    return true;
  } catch (const Exception::RuntimeError& ex) {
    launcher_set_error(error_msg, ex.what());
    return false;
  }
}

}  // namespace launcher

}  // namespace vlink
