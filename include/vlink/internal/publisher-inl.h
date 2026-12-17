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

#include <memory>
#include <string>
#include <utility>

#include "../base/cpu_profiler_guard.h"
#include "../base/logger.h"
#include "../impl/url.h"
#include "../publisher.h"
#include "../serializer.h"

namespace vlink {

template <typename MsgT, SecurityType SecT>
inline typename Publisher<MsgT, SecT>::UniquePtr Publisher<MsgT, SecT>::create_unique(const std::string& url_str,
                                                                                      InitType type) {
  return std::make_unique<Publisher<MsgT, SecT>>(url_str, type);
}

template <typename MsgT, SecurityType SecT>
inline typename Publisher<MsgT, SecT>::SharedPtr Publisher<MsgT, SecT>::create_shared(const std::string& url_str,
                                                                                      InitType type) {
  return std::make_shared<Publisher<MsgT, SecT>>(url_str, type);
}

template <typename MsgT, SecurityType SecT>
template <typename TransportT, typename>
inline Publisher<MsgT, SecT>::Publisher(const TransportT& transport, InitType type) {
  static_assert(TransportT::get_allow_impl_type() & kImplType, "Transport does not support publisher mode.");

  if VUNLIKELY (!transport.parse(kImplType) || !transport.is_valid()) {
    VLOG_F(transport, " publisher configuration is invalid or could not be parsed.");
    return;
  }

  this->impl_ = transport.create_publisher();

  if VUNLIKELY (!this->impl_) {
    VLOG_F(transport, " publisher implementation not available for this transport.");
    return;
  }

  this->impl_->transport_type = transport.get_transport_type();
  this->impl_->ser_type = Serializer::get_serialized_type<kMsgType, MsgT>();
  this->impl_->schema_type = Serializer::get_schema_type<kMsgType, MsgT>();
  this->impl_->is_cdr_type = Serializer::is_cdr_type<MsgT>();

  if constexpr (std::is_same_v<TransportT, Url>) {
    this->impl_->url = transport.get_str();
  }

  if constexpr (SecT == SecurityType::kWithSecurity) {
    this->impl_->is_security_type = true;
  }

  if VLIKELY (type == InitType::kWithInit) {
    this->init();  // NOLINT(clang-analyzer-optin.cplusplus.VirtualCall)
  }
}

template <typename MsgT, SecurityType SecT>
inline Publisher<MsgT, SecT>::Publisher(const std::string& url_str, InitType type)
    : Publisher<MsgT, SecT>(Url(url_str), type) {}

template <typename MsgT, SecurityType SecT>
inline void Publisher<MsgT, SecT>::detect_subscribers(ConnectCallback&& callback) {
  return this->impl_->detect_subscribers(std::move(callback));
}

template <typename MsgT, SecurityType SecT>
inline bool Publisher<MsgT, SecT>::wait_for_subscribers(std::chrono::milliseconds timeout) {
  if VUNLIKELY (timeout.count() == 0) {
    VLOG_W("Publisher: Timeout value is 0, using infinite wait instead.");
    timeout = Timeout::kInfinite;
  }

  return this->has_inited() && this->impl_->wait_for_subscribers(timeout);
}

template <typename MsgT, SecurityType SecT>
inline bool Publisher<MsgT, SecT>::has_subscribers() const {
  return this->has_inited() && this->impl_->has_subscribers();
}

template <typename MsgT, SecurityType SecT>
inline bool Publisher<MsgT, SecT>::publish(const MsgT& msg, bool force) {
  return publish_impl(msg, force);
}

template <typename MsgT, SecurityType SecT>
template <typename T, typename>
inline bool Publisher<MsgT, SecT>::publish(T&& msg, bool force) {
  return publish_impl(std::forward<T>(msg), force);
}

template <typename MsgT, SecurityType SecT>
inline bool Publisher<MsgT, SecT>::publish_at(const MsgT& msg, uint64_t timestamp_ns, bool force) {
  if VUNLIKELY (!this->has_inited() || (!force && !this->impl_->has_subscribers())) {
    return false;
  }

  auto serialize = [this, &msg](Bytes& data) {
    Bytes msg_data;

    if constexpr (std::is_same_v<MsgT, Bytes>) {
      msg_data.shallow_copy(msg);
    } else if VUNLIKELY (!Serializer::serialize<kMsgType>(msg, msg_data, this->impl_->transport_type)) {
      VLOG_T("Publisher serialize failed, url: ", this->impl_->url, ".");
      return false;
    }

    if constexpr (SecT == SecurityType::kWithSecurity) {
      if VUNLIKELY (!this->impl_->security || !this->impl_->security->encrypt(msg_data, data)) {
        VLOG_T("Publisher encrypt failed, url: ", this->impl_->url, ".");
        return false;
      }
    } else {
      data = std::move(msg_data);
    }

    return true;
  };

  return this->impl_->write_at(serialize, timestamp_ns);
}

template <typename MsgT, SecurityType SecT>
bool Publisher<MsgT, SecT>::publish_fbb(const void* fbb, bool force) {
#ifdef VLINK_HAS_FLATBUFFERS
  if VUNLIKELY (!this->has_inited()) {
    return false;
  }

  const auto* fbb_ptr = static_cast<const flatbuffers::FlatBufferBuilder*>(fbb);

#ifndef VLINK_DISABLE_PROFILER
  CpuProfilerGuard profiler_guard(this->impl_->profiler.get());
#endif

  if (!force) {
    if VUNLIKELY (!this->impl_->has_subscribers()) {
      return false;
    }
  }

  return write_bytes(Bytes::shallow_copy(fbb_ptr->GetBufferPointer(), fbb_ptr->GetSize()));
#else
  (void)fbb;
  (void)force;
  return false;
#endif
}

template <typename MsgT, SecurityType SecT>
inline void Publisher<MsgT, SecT>::mark_as_setter() {
  if VUNLIKELY (this->has_inited()) {
    this->impl_->deinit_ext();
    this->impl_->impl_type = kSetter;
    this->impl_->init_ext();
  } else {
    this->impl_->impl_type = kSetter;
  }
}

template <typename MsgT, SecurityType SecT>
template <typename T>
inline bool Publisher<MsgT, SecT>::publish_impl(T&& msg, bool force) {
  if VUNLIKELY (!this->has_inited()) {
    return false;
  }

#ifndef VLINK_DISABLE_PROFILER
  CpuProfilerGuard profiler_guard(this->impl_->profiler.get());
#endif

  if (!force) {
    if VUNLIKELY (!this->impl_->has_subscribers()) {
      return false;
    }
  }

  if constexpr (Traits::IsSharedPtr<MsgT>()) {
    if constexpr (std::is_base_of_v<IntraDataType, typename MsgT::element_type>) {
      static_assert(SecT != SecurityType::kWithSecurity, "IntraData must without security.");

      if (this->impl_->transport_type == TransportType::kIntra) {
        return write_intra(msg);
      }
    }
  }

  if constexpr (std::is_same_v<MsgT, Bytes>) {
    return write_bytes(std::forward<T>(msg));
  } else {
    if constexpr (SecT != SecurityType::kWithSecurity && Serializer::supports_serialized_view(kMsgType)) {
      const auto transport = this->impl_->transport_type;

      if ((transport == TransportType::kShm || transport == TransportType::kShm2) &&
          !this->impl_->is_record_enabled()) {
        return Serializer::with_serialized_view<kMsgType>(
            msg, [this](const Bytes& view) { return this->impl_->write(view); });
      }
    }

    Bytes msg_data;

    if VUNLIKELY (!this->template serialize_to_transport<kMsgType>(msg, msg_data)) {
      VLOG_T("Publisher serialize failed, url: ", this->impl_->url, ".");

      return false;
    }

    return write_bytes(std::move(msg_data));
  }
}

template <typename MsgT, SecurityType SecT>
template <typename T>
inline bool Publisher<MsgT, SecT>::write_bytes(T&& data) {
  if constexpr (SecT == SecurityType::kWithSecurity) {
    Bytes sec_data;

    if VUNLIKELY (!this->impl_->security || !this->impl_->security->encrypt(data, sec_data)) {
      VLOG_T("Publisher encrypt failed, url: ", this->impl_->url, ".");
      return false;
    }

    return this->impl_->write(std::move(sec_data));
  } else {
    if VUNLIKELY (this->impl_->is_record_enabled()) {
      this->impl_->record_before_send(ActionType::kPublish, data);
    }

    return this->impl_->write(std::forward<T>(data));
  }
}

template <typename MsgT, SecurityType SecT>
inline bool Publisher<MsgT, SecT>::write_intra(const IntraData& intra_data) {
  return this->impl_->write(intra_data);
}

template <typename MsgT>
template <typename SecurityConfigT>
inline typename SecurityPublisher<MsgT>::UniquePtr SecurityPublisher<MsgT>::create_unique(const std::string& url_str,
                                                                                          SecurityConfigT&& sec_cfg,
                                                                                          InitType type) {
  static_assert(std::is_same_v<std::decay_t<SecurityConfigT>, Security::Config>,
                "SecurityConfigT must be Security::Config.");

  return std::make_unique<SecurityPublisher<MsgT>>(url_str, std::forward<SecurityConfigT>(sec_cfg), type);
}

template <typename MsgT>
template <typename SecurityConfigT>
inline typename SecurityPublisher<MsgT>::SharedPtr SecurityPublisher<MsgT>::create_shared(const std::string& url_str,
                                                                                          SecurityConfigT&& sec_cfg,
                                                                                          InitType type) {
  static_assert(std::is_same_v<std::decay_t<SecurityConfigT>, Security::Config>,
                "SecurityConfigT must be Security::Config.");

  return std::make_shared<SecurityPublisher<MsgT>>(url_str, std::forward<SecurityConfigT>(sec_cfg), type);
}

template <typename MsgT>
template <typename TransportT, typename SecurityConfigT, typename>
inline SecurityPublisher<MsgT>::SecurityPublisher(const TransportT& transport, SecurityConfigT&& sec_cfg, InitType type)
    : Publisher<MsgT, SecurityType::kWithSecurity>(transport, InitType::kWithoutInit) {
  static_assert(std::is_same_v<std::decay_t<SecurityConfigT>, Security::Config>,
                "SecurityConfigT must be Security::Config.");

  this->enable_security(std::forward<SecurityConfigT>(sec_cfg));

  if VLIKELY (type == InitType::kWithInit) {
    this->init();  // NOLINT(clang-analyzer-optin.cplusplus.VirtualCall)
  }
}

template <typename MsgT>
template <typename SecurityConfigT>
inline SecurityPublisher<MsgT>::SecurityPublisher(const std::string& url_str, SecurityConfigT&& sec_cfg, InitType type)
    : Publisher<MsgT, SecurityType::kWithSecurity>(url_str, InitType::kWithoutInit) {
  static_assert(std::is_same_v<std::decay_t<SecurityConfigT>, Security::Config>,
                "SecurityConfigT must be Security::Config.");

  this->enable_security(std::forward<SecurityConfigT>(sec_cfg));

  if VLIKELY (type == InitType::kWithInit) {
    this->init();  // NOLINT(clang-analyzer-optin.cplusplus.VirtualCall)
  }
}

}  // namespace vlink
