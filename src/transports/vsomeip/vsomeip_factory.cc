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

#include "./vsomeip_factory.h"

#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "./base/message_loop.h"
#include "./extension/someip_serializer.h"
#include "./impl/server_impl.h"

#ifdef VSOMEIP_DEPRECATED_UID_GID
#define VSOMEIP_SUB_HANDLE_ARG const vsomeip_sec_client_t*, const std::string&
#else
#define VSOMEIP_SUB_HANDLE_ARG someip::uid_t, someip::gid_t
#endif

namespace vlink {

static std::mutex g_vsomeip_cfg_mtx;
static bool g_vsomeip_global_config_loaded{false};

// VSomeipFactory
VSomeipFactory::VSomeipFactory() {
  Bytes::init_memory_pool();

  size_t thread_count = VSomeipTransport::get_thread_count();

  if VUNLIKELY (thread_count == 0) {
    VLOG_W("VSomeipFactory: VSomeip does not support zero thread count.");

    VSomeipTransport::set_thread_count(1);
    thread_count = 1;
  }

  // NOLINTNEXTLINE(readability-static-accessed-through-instance)
  someip::runtime::get()->set_property("threads", std::to_string(thread_count));

  std::lock_guard cfg_lock(g_vsomeip_cfg_mtx);

  if (!g_vsomeip_global_config_loaded) {
    std::string cfg_env = Utils::get_env("VLINK_VSOMEIP_CFG");

    if (!cfg_env.empty()) {
      (void)Utils::set_env("VSOMEIP_CONFIGURATION", cfg_env, true);
    }
  }
}

VSomeipFactory::~VSomeipFactory() = default;

bool VSomeipFactory::load_global_config_file(const std::string& filepath) {
  std::lock_guard cfg_lock(g_vsomeip_cfg_mtx);
  const bool loaded = Utils::set_env("VSOMEIP_CONFIGURATION", filepath, true);

  if (loaded) {
    g_vsomeip_global_config_loaded = true;
  }

  return loaded;
}

static someip::reliability_type_e get_reliability(const VSomeipTransport& transport) {
  if (transport.type.empty()) {
    return someip::reliability_type_e::RT_UNKNOWN;
  }

  return transport.type == "tcp" ? someip::reliability_type_e::RT_RELIABLE : someip::reliability_type_e::RT_UNRELIABLE;
}

// VSomeipServer
VSomeipServer::VSomeipServer(const VSomeipID& id) {
  std::tie(std::ignore, service_id_, instance_id_) = id;

  runtime_ = someip::runtime::get();

  app_ = runtime_->create_application(Utils::get_app_name());

  if VUNLIKELY (!app_ || !app_->init()) {
    VLOG_E("VSomeipServer: Failed to init app.");
    return;
  }

  initialized_.store(true, std::memory_order_release);

  app_->register_message_handler(
      service_id_, instance_id_, someip::ANY_METHOD, [this](const std::shared_ptr<someip::message>& request) {
        if VUNLIKELY (request->get_message_type() != someip::message_type_e::MT_REQUEST &&
                      request->get_message_type() != someip::message_type_e::MT_REQUEST_NO_RETURN) {
          return;
        }

        NodeImpl* owner = nullptr;
        uint64_t owner_token = 0U;
        NodeImpl::LoopGatePtr loop_gate;
        MessageLoop* message_loop = nullptr;
        bool matched_method = false;
        bool known_method = false;
        bool suspended_method = false;

        traverse_req_resp_callback([this, &request, &known_method, &suspended_method, &matched_method, &message_loop,
                                    &owner, &owner_token, &loop_gate](NodeImpl* impl, const auto& callback) {
          const auto* transport_ptr = impl->get_target_transport<VSomeipTransport>();

          if (transport_ptr->method != request->get_method()) {
            ignore_called();
            return;
          }

          known_method = true;

          if VUNLIKELY (!transport_ptr->type.empty() && (transport_ptr->type == "tcp") != request->is_reliable()) {
            ignore_called();
            return;
          }

          if VUNLIKELY (impl->has_suspend.load(std::memory_order_acquire)) {
            suspended_method = true;
            ignore_called();
            return;
          }

          if VUNLIKELY (has_called()) {
            VLOG_F(*transport_ptr, "Two identical service requests.");
            return;
          }

          matched_method = true;
          message_loop = impl->get_message_loop();

          if (message_loop) {
            owner = impl;
            owner_token = get_impl_token(impl);
            loop_gate = impl->get_loop_gate();
            return;
          }

          process_request(impl, request, callback);
        });

        if VUNLIKELY (!matched_method && (!known_method || suspended_method) &&
                      request->get_message_type() == someip::message_type_e::MT_REQUEST &&
                      request->get_return_code() == someip::return_code_e::E_OK) {
          auto error_resp = runtime_->create_response(request);
          error_resp->set_message_type(someip::message_type_e::MT_ERROR);
          error_resp->set_return_code(suspended_method ? someip::return_code_e::E_NOT_READY
                                                       : someip::return_code_e::E_UNKNOWN_METHOD);
          app_->send(error_resp);
          return;
        }

        if (message_loop) {
          const bool posted = NodeImpl::post_to_loop_gate(
              loop_gate, message_loop,
              [weak = weak_from_this(), request = request, owner, owner_token, message_loop]() {
                auto self = weak.lock();

                if VUNLIKELY (!self) {
                  return;
                }

                bool handled = false;

                self->invoke_req_resp_callback(owner, [&self, owner_token, message_loop, &handled, &request](
                                                          NodeImpl* target, const auto& target_callback) {
                  if VLIKELY (self->get_impl_token(target) == owner_token &&
                              target->get_message_loop() == message_loop &&
                              !target->has_suspend.load(std::memory_order_acquire)) {
                    handled = true;
                    self->process_request(target, request, target_callback);
                  }
                });

                if VUNLIKELY (!handled && request->get_message_type() == someip::message_type_e::MT_REQUEST &&
                              request->get_return_code() == someip::return_code_e::E_OK && self->runtime_ &&
                              self->app_ && self->is_initialized()) {
                  auto error_resp = self->runtime_->create_response(request);
                  error_resp->set_message_type(someip::message_type_e::MT_ERROR);
                  error_resp->set_return_code(someip::return_code_e::E_NOT_READY);
                  self->app_->send(error_resp);
                }
              });

          if VUNLIKELY (!posted && request->get_message_type() == someip::message_type_e::MT_REQUEST &&
                        request->get_return_code() == someip::return_code_e::E_OK) {
            auto error_resp = runtime_->create_response(request);
            error_resp->set_message_type(someip::message_type_e::MT_ERROR);
            error_resp->set_return_code(someip::return_code_e::E_NOT_READY);
            app_->send(error_resp);
          }
        }
      });
}

VSomeipServer::~VSomeipServer() {
  if (app_ && initialized_.load(std::memory_order_acquire)) {
    app_->stop_offer_service(service_id_, instance_id_);
    app_->unregister_message_handler(service_id_, instance_id_, someip::ANY_METHOD);
    app_->clear_all_handler();

    if (has_started_.load(std::memory_order_acquire)) {
      app_->stop();
    }
  }

  if (thread_.joinable()) {
    if (thread_.get_id() == std::this_thread::get_id()) {
      thread_.detach();
    } else {
      thread_.join();
    }
  }
}

std::any VSomeipServer::get_native_handle() const { return app_.get(); }

std::shared_ptr<someip::application> VSomeipServer::app() { return app_; }

void VSomeipServer::start() {
  if VUNLIKELY (!initialized_.load(std::memory_order_acquire)) {
    return;
  }

  bool expected = false;

  if (has_started_.compare_exchange_strong(expected, true, std::memory_order_acq_rel, std::memory_order_relaxed)) {
    app_->offer_service(service_id_, instance_id_);
    thread_ = std::thread([app = app_, runtime = runtime_]() {
      (void)runtime;
      app->start();
    });
  }
}

std::unordered_map<someip::eventgroup_t, std::unordered_set<someip::client_t>>& VSomeipServer::get_clients() {
  return clients_;
}

std::mutex& VSomeipServer::get_client_mtx() { return client_mtx_; }

bool VSomeipServer::acquire_event(const VSomeipTransport& transport, bool register_sub_handler) {
  auto current_app = app_;

  if VUNLIKELY (!current_app || !is_initialized()) {
    return false;
  }

  std::lock_guard event_lock(event_mtx_);

  const auto event = transport.method;
  const auto& groups = transport.groups;
  auto& entry = event_entries_[event];
  const bool first_event = entry.ref_count == 0U;
  const auto event_type = transport.field ? someip::event_type_e::ET_FIELD : someip::event_type_e::ET_EVENT;
  const auto reliability = get_reliability(transport);

  if (first_event) {
    entry.event_type = event_type;
    entry.reliability = reliability;
  } else if VUNLIKELY (entry.event_type != event_type) {
    VLOG_E(transport, "Conflicting event and field types for the same SOME/IP event.");
    return false;
  } else if VUNLIKELY (entry.reliability != reliability) {
    VLOG_E(transport, "Conflicting protocols for the same SOME/IP event.");
    return false;
  }

  ++entry.ref_count;
  bool groups_expanded = false;

  for (auto g : groups) {
    if (++entry.group_refs[g] == 1U) {
      groups_expanded = true;
    }
  }

  if (first_event) {
    current_app->offer_event(service_id_, instance_id_, event, groups, entry.event_type,
                             std::chrono::milliseconds::zero(), false, true, nullptr, entry.reliability);
  } else if VUNLIKELY (groups_expanded) {
    std::set<someip::eventgroup_t> active_groups;

    for (const auto& [g, count] : entry.group_refs) {
      if (count > 0U) {
        active_groups.emplace(g);
      }
    }

    current_app->stop_offer_event(service_id_, instance_id_, event);
    current_app->offer_event(service_id_, instance_id_, event, active_groups, entry.event_type,
                             std::chrono::milliseconds::zero(), false, true, nullptr, entry.reliability);
  }

  if (!register_sub_handler) {
    return true;
  }

  for (auto g : groups) {
    if (++sub_group_refs_[g] != 1U) {
      continue;
    }

    current_app->register_async_subscription_handler(
        service_id_, instance_id_, g,
        [weak = weak_from_this(), g](someip::client_t client_id, VSOMEIP_SUB_HANDLE_ARG, bool is_reg,
                                     const auto& accept) {
          auto object = weak.lock();

          if VUNLIKELY (!object) {
            accept(false);
            return;
          }

          accept(is_reg);

          {
            std::lock_guard lock(object->get_client_mtx());
            auto& clients = object->get_clients()[g];

            if (is_reg) {
              clients.emplace(client_id);
            } else {
              clients.erase(client_id);
            }
          }

          object->traverse_sub_connect_callback([is_reg](NodeImpl*, const auto& callback) { callback(is_reg); });
        });
  }

  return true;
}

void VSomeipServer::release_event(someip::event_t event, const std::set<someip::eventgroup_t>& groups,
                                  bool unregister_sub_handler) {
  auto current_app = app_;
  const bool app_ready = current_app && is_initialized();

  std::lock_guard event_lock(event_mtx_);

  if (unregister_sub_handler) {
    for (auto g : groups) {
      auto iter = sub_group_refs_.find(g);

      if (iter == sub_group_refs_.end()) {
        continue;
      }

      if (--iter->second > 0U) {
        continue;
      }

      sub_group_refs_.erase(iter);

      if (app_ready) {
        current_app->unregister_subscription_handler(service_id_, instance_id_, g);
      }

      std::lock_guard lock(client_mtx_);
      clients_.erase(g);
    }
  }

  auto event_iter = event_entries_.find(event);

  if (event_iter != event_entries_.end()) {
    auto& entry = event_iter->second;

    for (auto g : groups) {
      auto g_iter = entry.group_refs.find(g);

      if (g_iter != entry.group_refs.end() && --g_iter->second == 0U) {
        entry.group_refs.erase(g_iter);
      }
    }

    if (--entry.ref_count == 0U) {
      event_entries_.erase(event_iter);

      if (app_ready) {
        current_app->stop_offer_event(service_id_, instance_id_, event);
      }
    }
  }
}

void VSomeipServer::process_request(NodeImpl* impl, const std::shared_ptr<someip::message>& request,
                                    const NodeImpl::ReqRespCallback& callback) {
  auto payload = request->get_payload();
  Bytes req_data = payload ? Bytes::shallow_copy(payload->get_data(), payload->get_length()) : Bytes();

  auto* server_impl = static_cast<ServerImpl*>(impl);

  if (server_impl->is_resp_type && request->get_message_type() == someip::message_type_e::MT_REQUEST) {
    if VUNLIKELY (!server_impl->is_sync_type.load(std::memory_order_acquire)) {
      callback(0, req_data, nullptr);

      if (request->get_return_code() == someip::return_code_e::E_OK) {
        auto error_resp = runtime_->create_response(request);
        error_resp->set_message_type(someip::message_type_e::MT_ERROR);
        error_resp->set_return_code(someip::return_code_e::E_NOT_OK);
        app_->send(error_resp);
      }

      return;
    }

    Bytes resp_data;

    callback(0, req_data, &resp_data);

    if VUNLIKELY (resp_data.size() > SomeipSerializer::kMaxPayloadSize) {
      VLOG_E(*impl->get_target_transport<VSomeipTransport>(), "SOME/IP response payload exceeds the protocol limit.");

      if (request->get_return_code() == someip::return_code_e::E_OK) {
        auto error_resp = runtime_->create_response(request);
        error_resp->set_message_type(someip::message_type_e::MT_ERROR);
        error_resp->set_return_code(someip::return_code_e::E_NOT_OK);
        app_->send(error_resp);
      }

      return;
    }

    auto response = runtime_->create_response(request);

    response->set_payload(resp_data.empty()
                              ? runtime_->create_payload()
                              : runtime_->create_payload(resp_data.data(), static_cast<uint32_t>(resp_data.size())));

    app_->send(response);
  } else {
    callback(0, req_data, nullptr);
  }
}

// VSomeipClient
VSomeipClient::VSomeipClient(const VSomeipID& id) {
  std::tie(std::ignore, service_id_, instance_id_) = id;

  runtime_ = someip::runtime::get();

  app_ = runtime_->create_application(Utils::get_app_name());

  if VUNLIKELY (!app_ || !app_->init()) {
    VLOG_E("VSomeipClient: Failed to init app.");
    return;
  }

  resp_callbacks_.reserve(16U);

  initialized_.store(true, std::memory_order_release);

  app_->register_message_handler(
      service_id_, instance_id_, someip::ANY_EVENT, [this](const std::shared_ptr<someip::message>& message) {
        if (message->get_message_type() == someip::message_type_e::MT_NOTIFICATION) {
          auto payload = message->get_payload();
          Bytes msg_data = payload ? Bytes::shallow_copy(payload->get_data(), payload->get_length()) : Bytes();
          LoopRoute first_route;
          std::vector<LoopRoute> other_routes;

          traverse_msg_callback(
              [&message, &msg_data, &first_route, &other_routes](NodeImpl* impl, const auto& callback) {
                const auto* transport = impl->get_target_transport<VSomeipTransport>();

                if VUNLIKELY (transport->method != message->get_method() ||
                              impl->has_suspend.load(std::memory_order_acquire)) {
                  return;
                }

                auto* loop = impl->get_message_loop();

                if (!loop) {
                  callback(msg_data);
                } else if (!first_route.loop) {
                  first_route = {loop, impl->get_loop_gate()};
                } else if (loop != first_route.loop &&
                           std::find(other_routes.begin(), other_routes.end(), loop) == other_routes.end()) {
                  other_routes.push_back({loop, impl->get_loop_gate()});
                }
              });

          auto post = [this, &message](const LoopRoute& target) {
            post_to_subscriber_loop(target, [weak = weak_from_this(), message = message, loop = target.loop]() {
              auto self = weak.lock();

              if VUNLIKELY (!self) {
                return;
              }

              auto payload = message->get_payload();
              Bytes data = payload ? Bytes::shallow_copy(payload->get_data(), payload->get_length()) : Bytes();

              self->traverse_msg_callback([loop, &message, &data](NodeImpl* impl, const auto& callback) {
                const auto* transport = impl->get_target_transport<VSomeipTransport>();

                if (impl->get_message_loop() == loop && !impl->has_suspend.load(std::memory_order_acquire) &&
                    transport->method == message->get_method()) {
                  callback(data);
                }
              });
            });
          };

          if (first_route.loop) {
            post(first_route);
          }

          for (const auto& route : other_routes) {
            post(route);
          }
        } else if (message->get_message_type() == someip::message_type_e::MT_RESPONSE) {
          ResponseCallback response;
          {
            std::lock_guard lock(mtx_);
            auto iter = resp_callbacks_.find(message->get_request());

            if VUNLIKELY (iter == resp_callbacks_.end() || iter->second.method != message->get_method()) {
              return;
            }

            response = std::move(iter->second);
            resp_callbacks_.erase(iter);
          }

          if VUNLIKELY (message->get_return_code() != someip::return_code_e::E_OK) {
            if (response.ack) {
              AckManager::cancel(response.ack);
            }

            return;
          }

          auto payload = message->get_payload();
          Bytes resp_data = payload ? Bytes::shallow_copy(payload->get_data(), payload->get_length()) : Bytes();

          if (!response.dispatch) {
            AckManager::notify(std::move(response.ack), [&response, &resp_data]() { response.callback(resp_data); });
            return;
          }

          MessageLoop* message_loop = nullptr;
          NodeImpl::LoopGatePtr loop_gate;

          invoke_callback(response.owner, response.token, [&message_loop, &response, &resp_data, &loop_gate]() {
            message_loop = response.owner->get_message_loop();

            if (!message_loop) {
              response.callback(resp_data);
              return;
            }

            loop_gate = response.owner->get_loop_gate();
          });

          if (message_loop) {
            NodeImpl::post_to_loop_gate(
                loop_gate, message_loop,
                [weak = weak_from_this(), owner = response.owner, token = response.token, message_loop,
                 callback = std::move(response.callback), message = message]() {
                  auto self = weak.lock();

                  if VUNLIKELY (!self) {
                    return;
                  }

                  bool attached = false;
                  self->invoke_callback(owner, token, [&attached, owner, message_loop]() {
                    attached = owner->get_message_loop() == message_loop;
                  });

                  if VLIKELY (attached) {
                    auto payload = message->get_payload();

                    callback(payload ? Bytes::shallow_copy(payload->get_data(), payload->get_length()) : Bytes());
                  }
                });
          }
        } else if (message->get_message_type() == someip::message_type_e::MT_ERROR) {
          ResponseCallback response;
          {
            std::lock_guard lock(mtx_);
            auto iter = resp_callbacks_.find(message->get_request());

            if VUNLIKELY (iter == resp_callbacks_.end() || iter->second.method != message->get_method()) {
              return;
            }

            response = std::move(iter->second);
            resp_callbacks_.erase(iter);
          }

          if (response.ack) {
            AckManager::cancel(response.ack);
          }
        }
      });

  app_->register_availability_handler(
      service_id_, instance_id_, [this](someip::service_t service, someip::instance_t instance, bool is_available) {
        if VUNLIKELY (service != service_id_ || instance_id_ != instance) {
          return;
        }

        connected_.store(is_available, std::memory_order_release);

        traverse_server_connect_callback([is_available](NodeImpl*, const auto& callback) { callback(is_available); });
      });
}

VSomeipClient::~VSomeipClient() {
  if (app_ && initialized_.load(std::memory_order_acquire)) {
    app_->release_service(service_id_, instance_id_);
    app_->unregister_availability_handler(service_id_, instance_id_);
    app_->unregister_message_handler(service_id_, instance_id_, someip::ANY_EVENT);
    app_->clear_all_handler();

    if (has_started_.load(std::memory_order_acquire)) {
      app_->stop();
    }
  }

  if (thread_.joinable()) {
    if (thread_.get_id() == std::this_thread::get_id()) {
      thread_.detach();
    } else {
      thread_.join();
    }
  }
}

std::any VSomeipClient::get_native_handle() const { return app_.get(); }

std::shared_ptr<someip::application> VSomeipClient::app() { return app_; }

void VSomeipClient::start() {
  if VUNLIKELY (!initialized_.load(std::memory_order_acquire)) {
    return;
  }

  bool expected = false;

  if (has_started_.compare_exchange_strong(expected, true, std::memory_order_acq_rel, std::memory_order_relaxed)) {
    app_->request_service(service_id_, instance_id_);

    thread_ = std::thread([app = app_, runtime = runtime_]() {
      (void)runtime;
      app->start();
    });
  }
}

bool VSomeipClient::call(NodeImpl* owner, someip::method_t method, const Bytes& req_data,
                         NodeImpl::MsgCallback&& callback, uint64_t* seq_out, bool dispatch,
                         AckManager::RequestPtr ack_request, uint64_t impl_token) {
  if VUNLIKELY (!initialized_.load(std::memory_order_acquire) || (callback && dispatch && impl_token == 0U)) {
    return false;
  }

  if VUNLIKELY (req_data.size() > SomeipSerializer::kMaxPayloadSize) {
    VLOG_E("VSomeipClient: Request payload exceeds the protocol limit.");
    return false;
  }

  auto request = runtime_->create_request(owner->get_target_transport<VSomeipTransport>()->type == "tcp");

  request->set_service(service_id_);
  request->set_instance(instance_id_);
  request->set_method(method);
  request->set_client(app_->get_client());
  request->set_message_type(callback ? someip::message_type_e::MT_REQUEST
                                     : someip::message_type_e::MT_REQUEST_NO_RETURN);

  auto payload = req_data.empty() ? runtime_->create_payload()
                                  : runtime_->create_payload(req_data.data(), static_cast<uint32_t>(req_data.size()));
  request->set_payload(payload);

  if VLIKELY (callback) {
    std::lock_guard lock(mtx_);
    app_->send(request);

    uint64_t seq = request->get_request();

    if (seq_out) {
      *seq_out = seq;
    }

    resp_callbacks_[seq] =
        ResponseCallback{owner, impl_token, method, dispatch, std::move(callback), std::move(ack_request)};
    return true;
  }

  app_->send(request);
  return true;
}

void VSomeipClient::remove_response_callback(uint64_t seq) {
  std::lock_guard lock(mtx_);
  resp_callbacks_.erase(seq);
}

void VSomeipClient::cancel_calls(NodeImpl* owner) {
  std::vector<AckManager::RequestPtr> cancelled;

  {
    std::lock_guard lock(mtx_);

    for (auto it = resp_callbacks_.begin(); it != resp_callbacks_.end();) {
      if (it->second.owner == owner) {
        if (it->second.ack) {
          cancelled.emplace_back(std::move(it->second.ack));
        }

        it = resp_callbacks_.erase(it);
      } else {
        ++it;
      }
    }
  }

  for (auto& ack : cancelled) {
    AckManager::cancel(ack);
  }
}

bool VSomeipClient::is_connected() const { return connected_.load(std::memory_order_acquire); }

bool VSomeipClient::acquire_event(const VSomeipTransport& transport) {
  auto current_app = app_;

  if VUNLIKELY (!current_app || !is_initialized()) {
    return false;
  }

  std::lock_guard event_lock(event_mtx_);

  const auto event = transport.method;
  const auto& groups = transport.groups;
  auto& entry = event_entries_[event];
  const bool first_event = entry.ref_count == 0U;
  const auto event_type = transport.field ? someip::event_type_e::ET_FIELD : someip::event_type_e::ET_EVENT;
  const auto reliability = get_reliability(transport);

  if (first_event) {
    entry.event_type = event_type;
    entry.reliability = reliability;
  } else if VUNLIKELY (entry.event_type != event_type) {
    VLOG_E(transport, "Conflicting event and field types for the same SOME/IP event.");
    return false;
  } else if VUNLIKELY (entry.reliability != reliability) {
    VLOG_E(transport, "Conflicting protocols for the same SOME/IP event.");
    return false;
  }

  ++entry.ref_count;
  bool groups_expanded = false;

  for (auto g : groups) {
    if (++entry.group_refs[g] == 1U) {
      groups_expanded = true;
    }

    ++sub_group_refs_[g];
  }

  if (first_event) {
    current_app->request_event(service_id_, instance_id_, event, groups, entry.event_type, entry.reliability);
  } else if VUNLIKELY (groups_expanded) {
    std::set<someip::eventgroup_t> active_groups;

    for (const auto& [g, count] : entry.group_refs) {
      if (count > 0U) {
        active_groups.emplace(g);
      }
    }

    current_app->release_event(service_id_, instance_id_, event);
    current_app->request_event(service_id_, instance_id_, event, active_groups, entry.event_type, entry.reliability);
  }

  return true;
}

void VSomeipClient::release_event(someip::event_t event, const std::set<someip::eventgroup_t>& groups) {
  auto current_app = app_;
  const bool app_ready = current_app && is_initialized();

  std::lock_guard event_lock(event_mtx_);

  for (auto g : groups) {
    auto iter = sub_group_refs_.find(g);

    if (iter == sub_group_refs_.end()) {
      continue;
    }

    if (--iter->second > 0U) {
      continue;
    }

    sub_group_refs_.erase(iter);

    if (app_ready) {
      current_app->unsubscribe(service_id_, instance_id_, g);
    }
  }

  auto event_iter = event_entries_.find(event);

  if (event_iter != event_entries_.end()) {
    auto& entry = event_iter->second;

    for (auto g : groups) {
      auto g_iter = entry.group_refs.find(g);

      if (g_iter != entry.group_refs.end() && --g_iter->second == 0U) {
        entry.group_refs.erase(g_iter);
      }
    }

    if (--entry.ref_count == 0U) {
      event_entries_.erase(event_iter);

      if (app_ready) {
        current_app->release_event(service_id_, instance_id_, event);
      }
    }
  }
}

}  // namespace vlink
