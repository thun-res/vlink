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

#include <exception>
#include <memory>
#include <string>
#include <utility>

#include "../base/cpu_profiler_guard.h"
#include "../base/logger.h"
#include "../client.h"
#include "../impl/url.h"
#include "../serializer.h"

namespace vlink {

template <typename ReqT, typename RespT, SecurityType SecT>
inline typename Client<ReqT, RespT, SecT>::UniquePtr Client<ReqT, RespT, SecT>::create_unique(
    const std::string& url_str, InitType type) {
  return std::make_unique<Client<ReqT, RespT, SecT>>(url_str, type);
}

template <typename ReqT, typename RespT, SecurityType SecT>
inline typename Client<ReqT, RespT, SecT>::SharedPtr Client<ReqT, RespT, SecT>::create_shared(
    const std::string& url_str, InitType type) {
  return std::make_shared<Client<ReqT, RespT, SecT>>(url_str, type);
}

template <typename ReqT, typename RespT, SecurityType SecT>
template <typename TransportT, typename>
inline Client<ReqT, RespT, SecT>::Client(const TransportT& transport, InitType type) {
  static_assert(TransportT::get_allow_impl_type() & kImplType, "Transport does not support client mode.");

  if VUNLIKELY (!transport.parse(kImplType) || !transport.is_valid()) {
    VLOG_F(transport, " client configuration is invalid or could not be parsed.");
    return;
  }

  this->impl_ = transport.create_client();

  if VUNLIKELY (!this->impl_) {
    VLOG_F(transport, " client implementation not available for this transport.");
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
    futures_ = std::make_shared<FutureState>();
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
inline Client<ReqT, RespT, SecT>::Client(const std::string& url_str, InitType type)
    : Client<ReqT, RespT, SecT>(Url(url_str), type) {}

template <typename ReqT, typename RespT, SecurityType SecT>
inline Client<ReqT, RespT, SecT>::~Client() {
  // NOLINTNEXTLINE(clang-analyzer-optin.cplusplus.VirtualCall)
  this->deinit();
}

template <typename ReqT, typename RespT, SecurityType SecT>
inline void Client<ReqT, RespT, SecT>::interrupt() {
  if constexpr (kHasResp) {
    if (!this->has_inited()) {
      std::lock_guard lock(futures_->mtx);

      for (auto* curr = futures_->head; curr != nullptr;) {
        auto* next = curr->next;
        curr->prev = nullptr;
        curr->next = nullptr;
        curr->promise.reset();
        curr->settled.store(true, std::memory_order_release);
        curr = next;
      }

      futures_->head = nullptr;
    }
  }

  Node<ClientImpl, SecT>::interrupt();
}

template <typename ReqT, typename RespT, SecurityType SecT>
inline void Client<ReqT, RespT, SecT>::detect_connected(ConnectCallback&& callback) {
  this->impl_->detect_connected(std::move(callback));
}

template <typename ReqT, typename RespT, SecurityType SecT>
inline bool Client<ReqT, RespT, SecT>::wait_for_connected(std::chrono::milliseconds timeout) {
  if VUNLIKELY (timeout.count() == 0) {
    VLOG_W("Client: Timeout value is 0, using infinite wait instead.");
    timeout = Timeout::kInfinite;
  }

  return this->has_inited() && this->impl_->wait_for_connected(timeout);
}

template <typename ReqT, typename RespT, SecurityType SecT>
inline bool Client<ReqT, RespT, SecT>::is_connected() const {
  return this->has_inited() && this->impl_->is_connected();
}

template <typename ReqT, typename RespT, SecurityType SecT>
inline bool Client<ReqT, RespT, SecT>::invoke(const ReqT& req, RespT& resp, std::chrono::milliseconds timeout) {
  if VUNLIKELY (!this->has_inited()) {
    return false;
  }

  if VUNLIKELY (timeout.count() == 0) {
    VLOG_W("Client: Timeout value is 0, using infinite wait instead.");
    timeout = Timeout::kInfinite;
  }

#ifndef VLINK_DISABLE_PROFILER
  CpuProfilerGuard profiler_guard(this->impl_->profiler.get());
#endif

  static_assert(kHasResp, "Invoke requires a response type.");

  bool ret = false;

  if constexpr (std::is_same_v<ReqT, Bytes> && std::is_same_v<RespT, Bytes>) {
    bool received = false;
    ret = call_bytes(
        req,
        [&resp, &received](const Bytes& resp_data) {
          resp = resp_data;
          received = true;
        },
        timeout);
    ret = ret && received;
  } else {
    std::exception_ptr callback_exception;
    bool deserialize_success = false;

    auto on_resp = [this, &resp, &deserialize_success, &callback_exception](const Bytes& resp_data) {
      try {
        if VLIKELY (deserialize_response(resp_data, resp)) {
          deserialize_success = true;
        } else {
          VLOG_T("Client deserialize failed, url: ", this->impl_->url, ".");
        }
      } catch (...) {
        callback_exception = std::current_exception();
      }
    };

    bool used_view = false;

    if constexpr (!std::is_same_v<ReqT, Bytes> && kReqType != Serializer::kFlatTableType &&
                  SecT != SecurityType::kWithSecurity && Serializer::supports_serialized_view(kReqType)) {
      if (!this->is_support_loan_) {
        used_view = true;
        ret = Serializer::with_serialized_view<kReqType>(
            req, [this, &on_resp, timeout](const Bytes& req_view) { return call_bytes(req_view, on_resp, timeout); });
      }
    }

    if (!used_view) {
      Bytes req_data;

      if constexpr (std::is_same_v<ReqT, Bytes>) {
        req_data = req.is_loaned() ? Bytes::loan_internal(req.data(), req.size())
                                   : Bytes::shallow_copy(req.data(), req.size());
      } else if VUNLIKELY (!this->template serialize_to_transport<kReqType>(req, req_data)) {
        VLOG_T("Client serialize failed, url: ", this->impl_->url, ".");

        return false;
      }

      ret = call_bytes(req_data, on_resp, timeout);
    }

    if VUNLIKELY (callback_exception) {
      std::rethrow_exception(callback_exception);
    }

    ret = ret && deserialize_success;
  }

  return ret;
}

template <typename ReqT, typename RespT, SecurityType SecT>
inline std::optional<RespT> Client<ReqT, RespT, SecT>::invoke(const ReqT& req, std::chrono::milliseconds timeout) {
  if VUNLIKELY (timeout.count() == 0) {
    VLOG_W("Client: Timeout value is 0, using infinite wait instead.");
    timeout = Timeout::kInfinite;
  }

  auto resp = this->template get_default_value<RespT>();

  if VLIKELY (invoke(req, resp, timeout)) {
    return std::make_optional<RespT>(std::move(resp));
  }

  return std::nullopt;
}

template <typename ReqT, typename RespT, SecurityType SecT>
inline bool Client<ReqT, RespT, SecT>::invoke(const ReqT& req, RespCallback&& callback) {
  if VUNLIKELY (!this->has_inited()) {
    return false;
  }

#ifndef VLINK_DISABLE_PROFILER
  CpuProfilerGuard profiler_guard(this->impl_->profiler.get());
#endif

  static_assert(kHasResp, "Invoke requires a response type.");

  bool ret = false;

  if constexpr (std::is_same_v<ReqT, Bytes> && std::is_same_v<RespT, Bytes>) {
    ret = call_bytes(req, std::move(callback));
  } else {
    auto on_resp = [this, callback = std::move(callback)](const Bytes& resp_data) {
      // NOLINTNEXTLINE(readability-qualified-auto)
      auto resp = this->template get_default_value<RespT>();

      if VUNLIKELY (!Serializer::deserialize<kRespType>(resp_data, resp, this->impl_->transport_type)) {
        VLOG_T("Client deserialize failed, url: ", this->impl_->url, ".");
        return;
      }

      callback(resp);
    };

    if constexpr (!std::is_same_v<ReqT, Bytes> && kReqType != Serializer::kFlatTableType &&
                  SecT != SecurityType::kWithSecurity && Serializer::supports_serialized_view(kReqType)) {
      if (!this->is_support_loan_) {
        return Serializer::with_serialized_view<kReqType>(
            req, [this, &on_resp](const Bytes& req_view) { return call_bytes(req_view, std::move(on_resp)); });
      }
    }

    Bytes req_data;

    if constexpr (std::is_same_v<ReqT, Bytes>) {
      req_data =
          req.is_loaned() ? Bytes::loan_internal(req.data(), req.size()) : Bytes::shallow_copy(req.data(), req.size());
    } else if VUNLIKELY (!this->template serialize_to_transport<kReqType>(req, req_data)) {
      VLOG_T("Client serialize failed, url: ", this->impl_->url, ".");

      return false;
    }

    ret = call_bytes(req_data, std::move(on_resp));
  }

  return ret;
}

template <typename ReqT, typename RespT, SecurityType SecT>
inline std::future<RespT> Client<ReqT, RespT, SecT>::async_invoke(const ReqT& req) {
#ifndef VLINK_DISABLE_PROFILER
  CpuProfilerGuard profiler_guard(this->impl_->profiler.get());
#endif

  static_assert(kHasResp, "async_invoke requires a response type.");

  auto pending = std::make_shared<Pending>();
  pending->promise.emplace();
  auto future = pending->promise->get_future();
  bool ret = false;

  {
    std::lock_guard lock(futures_->mtx);

    if VUNLIKELY (!this->has_inited()) {
      pending->promise->set_exception(
          std::make_exception_ptr(Exception::RuntimeError("Client async_invoke error (Not initialized)")));
      pending->promise.reset();
      return future;
    }

    pending->state = futures_;
    pending->prev = nullptr;
    pending->next = futures_->head;

    if (futures_->head) {
      futures_->head->prev = pending.get();
    }

    futures_->head = pending.get();
  }

  auto fail = [&pending](const char* error) {
    auto pro = pending->take_promise();

    if (pro.has_value()) {
      pro->set_exception(std::make_exception_ptr(Exception::RuntimeError(error)));
    }
  };

  auto on_response = [this, pending](const Bytes* resp_data) {
    auto pro = pending->take_promise();

    if VUNLIKELY (!pro.has_value()) {
      return;
    }

    auto& target_pro = *pro;

    if constexpr (SecT == SecurityType::kWithSecurity) {
      if VUNLIKELY (!resp_data) {
        target_pro.set_exception(
            std::make_exception_ptr(Exception::RuntimeError("Client async_invoke error (Failed to decrypt resp)")));
        return;
      }
    }

    if constexpr (std::is_same_v<ReqT, Bytes> && std::is_same_v<RespT, Bytes>) {
      (void)this;

      target_pro.set_value(*resp_data);
    } else {
      try {
        auto resp = this->template get_default_value<RespT>();

        if VUNLIKELY (!deserialize_response(*resp_data, resp)) {
          VLOG_T("Client deserialize failed, url: ", this->impl_->url, ".");
          throw Exception::RuntimeError("Client async_invoke error (Failed to deserialize resp)");
        }

        target_pro.set_value(std::move(resp));
      } catch (...) {
        target_pro.set_exception(std::current_exception());
      }
    }
  };

  try {
    if constexpr (std::is_same_v<ReqT, Bytes> && std::is_same_v<RespT, Bytes>) {
      ret = call_bytes<true>(req, std::move(on_response));
    } else {
      Bytes req_data;

      if constexpr (std::is_same_v<ReqT, Bytes>) {
        req_data = req.is_loaned() ? Bytes::loan_internal(req.data(), req.size())
                                   : Bytes::shallow_copy(req.data(), req.size());
      } else if VUNLIKELY (!this->template serialize_to_transport<kReqType>(req, req_data)) {
        VLOG_T("Client serialize failed, url: ", this->impl_->url, ".");

        fail("Client async_invoke error (Failed to serialize req)");
        return future;
      }

      ret = call_bytes<true>(req_data, std::move(on_response));
    }
  } catch (...) {
    static_cast<void>(pending->take_promise());
    throw;
  }

  if VUNLIKELY (!ret) {
    fail("Client async_invoke error (Failed to call)");
  }

  return future;
}

template <typename ReqT, typename RespT, SecurityType SecT>
inline bool Client<ReqT, RespT, SecT>::send(const ReqT& req) {
  if VUNLIKELY (!this->has_inited()) {
    return false;
  }

#ifndef VLINK_DISABLE_PROFILER
  CpuProfilerGuard profiler_guard(this->impl_->profiler.get());
#endif

  static_assert(!kHasResp, "Send not supported; use invoke() for request-response.");

  bool ret = false;

  if constexpr (std::is_same_v<ReqT, Bytes>) {
    ret = call_bytes(req);
  } else {
    Bytes req_data;

    if VUNLIKELY (!this->template serialize_to_transport<kReqType>(req, req_data)) {
      VLOG_T("Client serialize failed, url: ", this->impl_->url, ".");

      return false;
    }

    ret = call_bytes(req_data);
  }

  return ret;
}

template <typename ReqT, typename RespT, SecurityType SecT>
inline bool Client<ReqT, RespT, SecT>::deserialize_response(const Bytes& data, RespT& response) {
  return Serializer::deserialize_owned<kRespType>(data, response, this->impl_->transport_type);
}

template <typename ReqT, typename RespT, SecurityType SecT>
template <bool ReportFailureT, typename CallbackT>
inline bool Client<ReqT, RespT, SecT>::call_bytes(const Bytes& req_data, CallbackT&& callback,
                                                  std::chrono::milliseconds timeout) {
  using DecayedCallback = std::decay_t<CallbackT>;

  if constexpr (SecT == SecurityType::kWithSecurity) {
    Bytes req_sec_data;

    if VUNLIKELY (!this->impl_->security || !this->impl_->security->encrypt(req_data, req_sec_data)) {
      VLOG_T("Client encrypt failed, url: ", this->impl_->url, ".");
      return false;
    }

    if constexpr (std::is_same_v<DecayedCallback, std::nullptr_t>) {
      return this->impl_->call(req_sec_data, nullptr, timeout);
    } else {
      if constexpr (std::is_constructible_v<bool, const DecayedCallback&>) {
        if VUNLIKELY (!callback) {
          return this->impl_->call(req_sec_data, nullptr, timeout);
        }
      }

      return this->impl_->call(
          req_sec_data,
          [this, callback = std::forward<CallbackT>(callback)](const Bytes& resp_data) {
            Bytes resp_sec_data;

            if VUNLIKELY (!this->impl_->security || !this->impl_->security->decrypt(resp_data, resp_sec_data)) {
              VLOG_T("Client decrypt failed, url: ", this->impl_->url, ".");

              if constexpr (ReportFailureT) {
                this->invoke_callback(callback, nullptr);
              }

              return;
            }

            if constexpr (ReportFailureT) {
              this->invoke_callback(callback, &resp_sec_data);
            } else {
              this->invoke_callback(callback, resp_sec_data);
            }
          },
          timeout);
    }
  } else {
    if VUNLIKELY (this->impl_->is_record_enabled()) {
      this->impl_->record_before_send(ActionType::kClientRequest, req_data);
    }

    if constexpr (std::is_same_v<DecayedCallback, std::nullptr_t>) {
      return this->impl_->call(req_data, nullptr, timeout);
    } else {
      if constexpr (std::is_constructible_v<bool, const DecayedCallback&>) {
        if VUNLIKELY (!callback) {
          return this->impl_->call(req_data, nullptr, timeout);
        }
      }

      if constexpr (!ReportFailureT && std::is_same_v<CallbackT, NodeImpl::MsgCallback>) {
        if VLIKELY (!this->impl_->is_record_enabled() && !this->quit_mtx_.has_value()) {
          return this->impl_->call(req_data, std::forward<CallbackT>(callback), timeout);
        }
      }

      return this->impl_->call(
          req_data,
          [this, callback = std::forward<CallbackT>(callback)](const Bytes& resp_data) {
            if VUNLIKELY (this->impl_->is_record_enabled()) {
              this->impl_->try_record(ActionType::kClientResponse, resp_data);
            }

            if constexpr (ReportFailureT) {
              this->invoke_callback(callback, &resp_data);
            } else {
              this->invoke_callback(callback, resp_data);
            }
          },
          timeout);
    }
  }
}

template <typename ReqT, typename RespT, SecurityType SecT>
inline void Client<ReqT, RespT, SecT>::Pending::unlink_locked() noexcept {
  if (next) {
    next->prev = prev;
  }

  if (prev) {
    prev->next = next;
  } else {
    state->head = next;
  }

  prev = nullptr;
  next = nullptr;
}

template <typename ReqT, typename RespT, SecurityType SecT>
inline std::optional<std::promise<RespT>> Client<ReqT, RespT, SecT>::Pending::take_promise() noexcept {
  if VUNLIKELY (!state || settled.load(std::memory_order_acquire)) {
    return std::nullopt;
  }

  std::lock_guard lock(state->mtx);

  if VUNLIKELY (!promise.has_value()) {
    return std::nullopt;
  }

  unlink_locked();

  std::optional<std::promise<RespT>> taken(std::move(*promise));
  promise.reset();
  settled.store(true, std::memory_order_release);
  return taken;
}

template <typename ReqT, typename RespT, SecurityType SecT>
inline Client<ReqT, RespT, SecT>::Pending::~Pending() {
  if VLIKELY (!state || settled.load(std::memory_order_acquire)) {
    return;
  }

  std::lock_guard lock(state->mtx);

  if (!promise.has_value()) {
    return;
  }

  unlink_locked();
  promise.reset();
  settled.store(true, std::memory_order_release);
}

template <typename ReqT, typename RespT>
template <typename SecurityConfigT>
inline typename SecurityClient<ReqT, RespT>::UniquePtr SecurityClient<ReqT, RespT>::create_unique(
    const std::string& url_str, SecurityConfigT&& sec_cfg, InitType type) {
  static_assert(std::is_same_v<std::decay_t<SecurityConfigT>, Security::Config>,
                "SecurityConfigT must be Security::Config.");

  return std::make_unique<SecurityClient<ReqT, RespT>>(url_str, std::forward<SecurityConfigT>(sec_cfg), type);
}

template <typename ReqT, typename RespT>
template <typename SecurityConfigT>
inline typename SecurityClient<ReqT, RespT>::SharedPtr SecurityClient<ReqT, RespT>::create_shared(
    const std::string& url_str, SecurityConfigT&& sec_cfg, InitType type) {
  static_assert(std::is_same_v<std::decay_t<SecurityConfigT>, Security::Config>,
                "SecurityConfigT must be Security::Config.");

  return std::make_shared<SecurityClient<ReqT, RespT>>(url_str, std::forward<SecurityConfigT>(sec_cfg), type);
}

template <typename ReqT, typename RespT>
template <typename TransportT, typename SecurityConfigT, typename>
inline SecurityClient<ReqT, RespT>::SecurityClient(const TransportT& transport, SecurityConfigT&& sec_cfg,
                                                   InitType type)
    : Client<ReqT, RespT, SecurityType::kWithSecurity>(transport, InitType::kWithoutInit) {
  static_assert(std::is_same_v<std::decay_t<SecurityConfigT>, Security::Config>,
                "SecurityConfigT must be Security::Config.");

  this->enable_security(std::forward<SecurityConfigT>(sec_cfg));

  if VLIKELY (type == InitType::kWithInit) {
    this->init();  // NOLINT(clang-analyzer-optin.cplusplus.VirtualCall)
  }
}

template <typename ReqT, typename RespT>
template <typename SecurityConfigT>
inline SecurityClient<ReqT, RespT>::SecurityClient(const std::string& url_str, SecurityConfigT&& sec_cfg, InitType type)
    : Client<ReqT, RespT, SecurityType::kWithSecurity>(url_str, InitType::kWithoutInit) {
  static_assert(std::is_same_v<std::decay_t<SecurityConfigT>, Security::Config>,
                "SecurityConfigT must be Security::Config.");

  this->enable_security(std::forward<SecurityConfigT>(sec_cfg));

  if VLIKELY (type == InitType::kWithInit) {
    this->init();  // NOLINT(clang-analyzer-optin.cplusplus.VirtualCall)
  }
}

}  // namespace vlink
