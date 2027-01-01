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

#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <utility>

#include "../base/cpu_profiler_guard.h"
#include "../base/logger.h"
#include "../impl/url.h"
#include "../serializer.h"
#include "../server.h"

namespace vlink {

template <typename ReqT, typename RespT, SecurityType SecT>
inline typename Server<ReqT, RespT, SecT>::UniquePtr Server<ReqT, RespT, SecT>::create_unique(
    const std::string& url_str, InitType type) {
  return std::make_unique<Server<ReqT, RespT, SecT>>(url_str, type);
}

template <typename ReqT, typename RespT, SecurityType SecT>
inline typename Server<ReqT, RespT, SecT>::SharedPtr Server<ReqT, RespT, SecT>::create_shared(
    const std::string& url_str, InitType type) {
  return std::make_shared<Server<ReqT, RespT, SecT>>(url_str, type);
}

template <typename ReqT, typename RespT, SecurityType SecT>
template <typename TransportT, typename>
inline Server<ReqT, RespT, SecT>::Server(const TransportT& transport, InitType type) {
  static_assert(TransportT::get_allow_impl_type() & kImplType, "Transport does not support server mode.");

  if VUNLIKELY (!transport.parse(kImplType) || !transport.is_valid()) {
    VLOG_F(transport, " server configuration is invalid or could not be parsed.");
    return;
  }

  this->impl_ = transport.create_server();

  if VUNLIKELY (!this->impl_) {
    VLOG_F(transport, " server implementation not available for this transport.");
    return;
  }

  this->impl_->transport_type = transport.get_transport_type();
  this->impl_->ser_type = Serializer::get_serialized_type<kReqType, ReqT>();

  if constexpr (kHasResp) {
    const auto resp_ser_type = Serializer::get_serialized_type<kRespType, RespT>();

    if (!this->impl_->ser_type.empty() || !resp_ser_type.empty()) {
      this->impl_->ser_type += "|" + resp_ser_type;
    }
  }

  {
    constexpr auto kReqSchemaType = Serializer::get_schema_type<kReqType, ReqT>();
    constexpr auto kRespSchemaType = Serializer::get_schema_type<kRespType, RespT>();

    if constexpr (kHasResp && kReqSchemaType != kRespSchemaType) {
      this->impl_->schema_type = SchemaType::kUnknown;
    } else {
      this->impl_->schema_type = kReqSchemaType;
    }
  }

  this->impl_->is_cdr_type = Serializer::is_cdr_type<ReqT>();
  this->impl_->is_resp_type = kHasResp;

  if constexpr (kHasResp) {
    this->impl_->is_resp_cdr_type = Serializer::is_cdr_type<RespT>();
  }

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

template <typename ReqT, typename RespT, SecurityType SecT>
inline Server<ReqT, RespT, SecT>::Server(const std::string& url_str, InitType type)
    : Server<ReqT, RespT, SecT>(Url(url_str), type) {}

template <typename ReqT, typename RespT, SecurityType SecT>
inline bool Server<ReqT, RespT, SecT>::listen(ReqCallback&& callback) {
  static_assert(!kHasResp, "Reply not supported; use listen(ReqRespCallback&&) instead.");

  return listen_bytes(true, [this, callback = std::move(callback)](uint64_t, const Bytes& req_data, Bytes*) {
#ifndef VLINK_DISABLE_PROFILER
    CpuProfilerGuard profiler_guard(this->impl_->profiler.get());
#endif

    if constexpr (std::is_same_v<ReqT, Bytes>) {
      (void)this;

      callback(req_data);
    } else {
      auto req = this->template get_default_value<ReqT>();

      if VUNLIKELY (!Serializer::deserialize<kReqType>(req_data, req, this->impl_->transport_type)) {
        VLOG_T("Server deserialize failed, url: ", this->impl_->url, ".");
        return;
      }

      callback(req);
    }
  });
}

template <typename ReqT, typename RespT, SecurityType SecT>
inline bool Server<ReqT, RespT, SecT>::listen(ReqRespCallback&& callback) {
  static_assert(kHasResp, "Must have reply.");

  return listen_bytes(
      true, [this, callback = std::move(callback)](uint64_t req_id, const Bytes& req_data, Bytes* resp_data) {
#ifndef VLINK_DISABLE_PROFILER
        CpuProfilerGuard profiler_guard(this->impl_->profiler.get());
#endif

        if VUNLIKELY (!resp_data) {
          VLOG_E("Server resp_data pointer is null.");
          return;
        }

        if constexpr (std::is_same_v<ReqT, Bytes> && std::is_same_v<RespT, Bytes>) {
          (void)this;

          callback(req_data, *resp_data);

          reply_bytes<true>(req_id, *resp_data, true, resp_data);
        } else {
          auto req = this->template get_default_value<ReqT>();
          auto resp = this->template get_default_value<RespT>();

          if constexpr (std::is_same_v<ReqT, Bytes>) {
            req.shallow_copy(req_data);
          } else if VUNLIKELY (!Serializer::deserialize<kReqType>(req_data, req, this->impl_->transport_type)) {
            VLOG_T("Server deserialize failed, url: ", this->impl_->url, ".");
            return;
          }

          callback(req, resp);

          if constexpr (std::is_same_v<RespT, Bytes>) {
            if (resp.is_owner() || resp.is_loaned()) {
              *resp_data = std::move(resp);
            } else {
              resp_data->deep_copy(resp);
            }
          } else if VUNLIKELY (!this->template serialize_to_transport<kRespType>(resp, *resp_data)) {
            VLOG_T("Server serialize failed, url: ", this->impl_->url, ".");

            return;
          }

          reply_bytes<true>(req_id, *resp_data, true, resp_data);
        }
      });
}

template <typename ReqT, typename RespT, SecurityType SecT>
inline bool Server<ReqT, RespT, SecT>::listen_for_reply(ReqAsyncRespCallback&& callback) {
  static_assert(kHasResp, "Must have reply.");

  return listen_bytes(false, [this, callback = std::move(callback)](uint64_t req_id, const Bytes& req_data, Bytes*) {
#ifndef VLINK_DISABLE_PROFILER
    CpuProfilerGuard profiler_guard(this->impl_->profiler.get());
#endif

    if constexpr (std::is_same_v<ReqT, Bytes>) {
      (void)this;

      callback(req_id, req_data);
    } else {
      auto req = this->template get_default_value<ReqT>();

      if VUNLIKELY (!Serializer::deserialize<kReqType>(req_data, req, this->impl_->transport_type)) {
        VLOG_T("Server deserialize failed, url: ", this->impl_->url, ".");
        return;
      }

      callback(req_id, req);
    }
  });
}

template <typename ReqT, typename RespT, SecurityType SecT>
inline bool Server<ReqT, RespT, SecT>::reply(uint64_t req_id, const RespT& resp) {
  static_assert(kHasResp, "Reply requires a response type.");

  if VUNLIKELY (!this->impl_->is_listened.load(std::memory_order_acquire)) {
    VLOG_F("Server::reply() requires listen() to be called first.");
    return false;
  }

  if VUNLIKELY (this->impl_->is_sync_type.load(std::memory_order_acquire)) {
    VLOG_F("Server::reply() is not available in synchronous listen mode.");
    return false;
  }

  if constexpr (std::is_same_v<RespT, Bytes>) {
    return reply_bytes<false>(req_id, resp, false);
  } else {
    Bytes resp_data;

    if VUNLIKELY (!this->template serialize_to_transport<kRespType>(resp, resp_data)) {
      VLOG_T("Server serialize failed, url: ", this->impl_->url, ".");

      return false;
    }

    return reply_bytes<true>(req_id, resp_data, false, &resp_data);
  }
}

template <typename ReqT, typename RespT, SecurityType SecT>
inline bool Server<ReqT, RespT, SecT>::has_clients() const {
  return this->impl_->has_clients();
}

template <typename ReqT, typename RespT, SecurityType SecT>
inline bool Server<ReqT, RespT, SecT>::listen_bytes(bool is_sync, NodeImpl::ReqRespCallback&& callback) {
  if VUNLIKELY (!this->has_inited()) {
    VLOG_F("Server::listen_bytes() called before init().");
    return false;
  }

  bool starting = false;

  if VUNLIKELY (!listen_starting_.compare_exchange_strong(starting, true, std::memory_order_acq_rel,
                                                          std::memory_order_acquire)) {
    VLOG_F("Server has already been listened, url: ", this->impl_->url, ".");
    return false;
  }

  struct ListenGuard final {
    std::atomic_bool& flag;

    ~ListenGuard() { flag.store(false, std::memory_order_release); }
  };

  ListenGuard listen_guard{listen_starting_};

  if VUNLIKELY (this->impl_->is_listened.load(std::memory_order_acquire)) {
    VLOG_F("Server has already been listened, url: ", this->impl_->url, ".");
    return false;
  }

  this->impl_->is_sync_type.store(is_sync, std::memory_order_release);
  this->impl_->is_listened.store(true, std::memory_order_release);

  bool ret = false;

  try {
    ret = this->impl_->listen(
        [this, callback = std::move(callback)](uint64_t req_id, const Bytes& req_data, Bytes* resp_data) {
          if constexpr (SecT == SecurityType::kWithSecurity) {
            Bytes sec_req_data;

            if VUNLIKELY (!this->impl_->security || !this->impl_->security->decrypt(req_data, sec_req_data)) {
              VLOG_T("Server decrypt failed, url: ", this->impl_->url, ".");
              return;
            }

            this->invoke_callback(callback, req_id, sec_req_data, resp_data);
          } else {
            if VUNLIKELY (this->impl_->is_record_enabled()) {
              this->impl_->try_record(ActionType::kServerRequest, req_data);
            }

            this->invoke_callback(callback, req_id, req_data, resp_data);
          }
        });
  } catch (...) {
    this->impl_->is_listened.store(false, std::memory_order_release);
    throw;
  }

  if VUNLIKELY (!ret) {
    this->impl_->is_listened.store(false, std::memory_order_release);
  }

  return ret;
}

template <typename ReqT, typename RespT, SecurityType SecT>
template <bool HasPtrT>
inline bool Server<ReqT, RespT, SecT>::reply_bytes(uint64_t req_id, const Bytes& resp_data, bool is_sync,
                                                   [[maybe_unused]] Bytes* resp_data_ptr) {
  if VUNLIKELY (!this->has_inited() && !(is_sync && this->get_safety_quit())) {
    if constexpr (HasPtrT) {
      if constexpr (SecT == SecurityType::kWithoutSecurity) {
        if (resp_data_ptr->is_loaned()) {
          this->impl_->return_loan(*resp_data_ptr);
        }
      }

      resp_data_ptr->clear();
    }

    VLOG_W("Server::reply_bytes() skipped because server is not initialized.");
    return false;
  }

  if constexpr (SecT == SecurityType::kWithSecurity) {
    Bytes sec_resp_data;

    if VUNLIKELY (!this->impl_->security || !this->impl_->security->encrypt(resp_data, sec_resp_data)) {
      if constexpr (HasPtrT) {
        resp_data_ptr->clear();
      }

      VLOG_T("Server encrypt failed, url: ", this->impl_->url, ".");
      return false;
    }

    if constexpr (HasPtrT) {
      *resp_data_ptr = std::move(sec_resp_data);
      return this->impl_->reply(req_id, *resp_data_ptr, is_sync);
    }

    return this->impl_->reply(req_id, sec_resp_data, is_sync);
  } else {
    if VUNLIKELY (this->impl_->is_record_enabled()) {
      this->impl_->record_before_send(ActionType::kServerResponse, resp_data);
    }

    return this->impl_->reply(req_id, resp_data, is_sync);
  }
}

template <typename ReqT, typename RespT>
template <typename SecurityConfigT>
inline typename SecurityServer<ReqT, RespT>::UniquePtr SecurityServer<ReqT, RespT>::create_unique(
    const std::string& url_str, SecurityConfigT&& sec_cfg, InitType type) {
  static_assert(std::is_same_v<std::decay_t<SecurityConfigT>, Security::Config>,
                "SecurityConfigT must be Security::Config.");

  return std::make_unique<SecurityServer<ReqT, RespT>>(url_str, std::forward<SecurityConfigT>(sec_cfg), type);
}

template <typename ReqT, typename RespT>
template <typename SecurityConfigT>
inline typename SecurityServer<ReqT, RespT>::SharedPtr SecurityServer<ReqT, RespT>::create_shared(
    const std::string& url_str, SecurityConfigT&& sec_cfg, InitType type) {
  static_assert(std::is_same_v<std::decay_t<SecurityConfigT>, Security::Config>,
                "SecurityConfigT must be Security::Config.");

  return std::make_shared<SecurityServer<ReqT, RespT>>(url_str, std::forward<SecurityConfigT>(sec_cfg), type);
}

template <typename ReqT, typename RespT>
template <typename TransportT, typename SecurityConfigT, typename>
inline SecurityServer<ReqT, RespT>::SecurityServer(const TransportT& transport, SecurityConfigT&& sec_cfg,
                                                   InitType type)
    : Server<ReqT, RespT, SecurityType::kWithSecurity>(transport, InitType::kWithoutInit) {
  static_assert(std::is_same_v<std::decay_t<SecurityConfigT>, Security::Config>,
                "SecurityConfigT must be Security::Config.");

  this->enable_security(std::forward<SecurityConfigT>(sec_cfg));

  if VLIKELY (type == InitType::kWithInit) {
    this->init();  // NOLINT(clang-analyzer-optin.cplusplus.VirtualCall)
  }
}

template <typename ReqT, typename RespT>
template <typename SecurityConfigT>
inline SecurityServer<ReqT, RespT>::SecurityServer(const std::string& url_str, SecurityConfigT&& sec_cfg, InitType type)
    : Server<ReqT, RespT, SecurityType::kWithSecurity>(url_str, InitType::kWithoutInit) {
  static_assert(std::is_same_v<std::decay_t<SecurityConfigT>, Security::Config>,
                "SecurityConfigT must be Security::Config.");

  this->enable_security(std::forward<SecurityConfigT>(sec_cfg));

  if VLIKELY (type == InitType::kWithInit) {
    this->init();  // NOLINT(clang-analyzer-optin.cplusplus.VirtualCall)
  }
}

}  // namespace vlink
