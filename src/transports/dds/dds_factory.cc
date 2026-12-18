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

#include "./dds_factory.h"

#include <charconv>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "./base/helpers.h"
#include "./base/utils.h"
#include "./dds_qos.h"
#include "./dds_topic.h"
#include "./extension/qos_profile.h"
#include "./impl/ssl_options.h"

namespace vlink {

// DdsFactory
DdsFactory::DdsFactory() {
  Bytes::init_memory_pool();

  if VUNLIKELY (DdsTransport::get_thread_count() != 1) {
    VLOG_W("DdsFactory: Dds does not support setting thread count.");
  }

  {
    const auto& qos_profiles = QosProfile::get_available_qos_map();
    std::lock_guard lock(DdsTransport::mtx_);

    for (const auto& [name, qos] : qos_profiles) {
      DdsTransport::register_qos_internal(name, qos);
    }
  }

  std::string dds_debug_str = Utils::get_env("VLINK_DDS_DEBUG");

  if (dds_debug_str == "1") {
    dds::Log::SetVerbosity(dds::Log::Kind::Info);
  } else {
    dds::Log::SetVerbosity(dds::Log::Kind::Error);
  }

  dds_factory_ = dds::DomainParticipantFactory::get_instance();

  std::string qos_file = Utils::get_env("VLINK_FASTDDS_QOS_FILE");

  if (!qos_file.empty()) {
    dds_factory_->load_XML_profiles_file(qos_file);
  }

  std::string default_event_qos_str = Utils::get_env("VLINK_DDS_EVENT_QOS");
  std::string default_method_qos_str = Utils::get_env("VLINK_DDS_METHOD_QOS");
  std::string default_field_qos_str = Utils::get_env("VLINK_DDS_FIELD_QOS");

  if (default_event_qos_str.empty()) {
    default_event_qos_ = QosProfile::kEvent;
  } else {
    default_event_qos_ = DdsTransport::find_qos(default_event_qos_str);
  }

  if (default_method_qos_str.empty()) {
    default_method_qos_ = QosProfile::kMethod;
  } else {
    default_method_qos_ = DdsTransport::find_qos(default_method_qos_str);
  }

  if (default_field_qos_str.empty()) {
    default_field_qos_ = QosProfile::kField;
  } else {
    default_field_qos_ = DdsTransport::find_qos(default_field_qos_str);
  }
}

DdsFactory::~DdsFactory() = default;

std::vector<std::tuple<std::string, std::string>> DdsFactory::get_discovered_topics(int32_t _domain) {
  std::vector<std::tuple<std::string, std::string>> topics;

  static auto& factory = DdsFactory::get();
  std::lock_guard lifecycle_lock(factory.participant_mtx_);

  auto* part = factory.dds_factory_->lookup_participant(_domain);

  if VUNLIKELY (!part) {
    return topics;
  }

  std::vector<dds::InstanceHandle_t> topic_handles;
  part->get_discovered_topics(topic_handles);

  topics.reserve(topic_handles.size());

  for (const auto& instance : topic_handles) {
    dds::builtin::TopicBuiltinTopicData topic_data;
    part->get_discovered_topic_data(topic_data, instance);
    topics.emplace_back(std::forward_as_tuple(std::move(topic_data.name), std::move(topic_data.type_name)));
  }

  return topics;
}

bool DdsFactory::load_global_qos_file(const std::string& filepath) {
  static auto& factory = DdsFactory::get();

#ifdef VLINK_SUPPORT_DDS_V3
  return factory.dds_factory_->load_XML_profiles_file(filepath) == dds::RETCODE_OK;
#else
  return factory.dds_factory_->load_XML_profiles_file(filepath) == ReturnCode_t::RETCODE_OK;
#endif
}

std::shared_ptr<dds::DomainParticipant> DdsFactory::create_participant(uint8_t type, const DdsTransport& transport,
                                                                       const Transport::PropertiesMap& properties) {
  static auto& factory = DdsFactory::get();

  const auto& dds_qos_ext = get_qos_ext(transport.qos_ext, "part");
  auto id = std::make_tuple(type, transport.domain, dds_qos_ext, properties);

  std::lock_guard lifecycle_lock(factory.participant_mtx_);
  std::shared_ptr<dds::DomainParticipant> part;
  std::unique_lock lock(factory.mtx_);
  part = get_shared_ptr(factory.part_map_, id);

  if (!part) {
    lock.unlock();

    auto deleter = [id](dds::DomainParticipant* part) {
      std::lock_guard lifecycle_lock(factory.participant_mtx_);

      {
        std::lock_guard lock(factory.mtx_);
        auto iter = factory.part_map_.find(id);

        if (iter != factory.part_map_.end() && iter->second.expired()) {
          factory.part_map_.erase(iter);
        }
      }

      factory.dds_factory_->delete_participant(part);
    };

    Function<void(dds::DomainParticipant*), sizeof(deleter)> cleanup(std::move(deleter));

    dds::DomainParticipant* ptr = nullptr;

    if (dds_qos_ext.empty()) {
      auto dds_qos = dds::PARTICIPANT_QOS_DEFAULT;

      if VUNLIKELY (!set_participant_qos(dds_qos, properties)) {
        return nullptr;
      }

      ptr = factory.dds_factory_->create_participant(transport.domain, dds_qos, nullptr, dds::StatusMask::all());
    } else {
      ptr = factory.dds_factory_->create_participant_with_profile(transport.domain, dds_qos_ext, nullptr,
                                                                  dds::StatusMask::all());
    }

    if VUNLIKELY (!ptr) {
      VLOG_E("DdsFactory: Failed to create participant.");
      return nullptr;
    }

    part = std::shared_ptr<dds::DomainParticipant>(ptr, std::move(cleanup));

    lock.lock();

    auto [iter, inserted] = factory.part_map_.emplace(std::move(id), part);

    if (!inserted) {
      auto inserted_part = iter->second.lock();

      if VLIKELY (inserted_part) {
        lock.unlock();
        part = std::move(inserted_part);
      } else {
        iter->second = part;
      }
    }
  }

  return part;
}

std::shared_ptr<dds::Topic> DdsFactory::create_topic(uint8_t type, const DdsTransport& transport,
                                                     dds::DomainParticipant* part, bool is_cdr_type, std::string topic,
                                                     std::string cdr_type_name) {
  static auto& factory = DdsFactory::get();

  dds::TypeSupport type_support;
  dds::TypeSupport native_type;

  if (topic.empty()) {
    topic = transport.topic;
  }

  Function<void*()> type_support_callback = DdsTransport::find_type_support(topic);

  if (is_cdr_type) {
    if (type_support_callback) {
      native_type.reset(static_cast<dds::TopicDataType*>(type_support_callback()));

      if VUNLIKELY (!native_type) {
        VLOG_F("DdsFactory: Topic ", topic, " CDR typesupport creation failed.");
      }

      const auto& native_type_name = native_type.get_type_name();

      if VUNLIKELY (!cdr_type_name.empty() && cdr_type_name != native_type_name) {
        CLOG_W("DdsFactory: Topic [%s] CDR type [%s] => [%s].", topic.c_str(), cdr_type_name.c_str(),
               native_type_name.c_str());
      }

      cdr_type_name = native_type_name;
    }

    if VUNLIKELY (cdr_type_name.empty()) {
      VLOG_F("DdsFactory: Topic ", topic, " has no CDR type name.");
    }
  } else {
    if VUNLIKELY (type_support_callback) {
      VLOG_F("DdsFactory: Topic ", topic, " does not support BuiltIn::Raw.");
    }

    std::lock_guard raw_lock(factory.raw_typesupport_mtx_);

    if VUNLIKELY (!factory.raw_typesupport_) {
      factory.raw_typesupport_.reset(new BuiltInRawPubSubType);  // NOLINT(modernize-make-shared)
    }
  }

  const auto& dds_qos_ext = get_qos_ext(transport.qos_ext, "topic");

  if VUNLIKELY (!part) {
    VLOG_E("DdsFactory: Cannot create topic without participant.");
    return nullptr;
  }

  const auto validate_topic = [is_cdr_type, &cdr_type_name, &topic, &dds_qos_ext,
                               part](const dds::Topic* existing_topic) {
    const auto& expected_type_name = is_cdr_type ? cdr_type_name : factory.raw_typesupport_.get_type_name();

    if VUNLIKELY (existing_topic->get_type_name() != expected_type_name) {
      VLOG_E("DdsFactory: Topic type does not match: ", topic, ".");
      return false;
    }

    dds::TopicQos dds_qos;
    bool qos_valid = true;

    if (!dds_qos_ext.empty()) {
      const auto ret = part->get_topic_qos_from_profile(dds_qos_ext, dds_qos);

#ifdef VLINK_SUPPORT_DDS_V3
      qos_valid = ret == dds::RETCODE_OK;
#else
      qos_valid = ret == ReturnCode_t::RETCODE_OK;
#endif
    }

    const auto& expected_qos = dds_qos_ext.empty() ? part->get_default_topic_qos() : dds_qos;

    if VUNLIKELY (!qos_valid || !(existing_topic->get_qos() == expected_qos)) {
      VLOG_E("DdsFactory: Cannot reuse topic with requested QoS: ", topic, ".");
      return false;
    }

    return true;
  };

  auto id = std::make_tuple(type, transport.domain, topic, part);

  std::lock_guard lifecycle_lock(factory.participant_mtx_);
  std::shared_ptr<dds::Topic> dds_topic;
  std::unique_lock lock(factory.mtx_);
  dds_topic = get_shared_ptr(factory.topic_map_, id);

  if (!dds_topic) {
    lock.unlock();

    auto cache_id = id;

    if (is_cdr_type) {
      type_support.reset(new DdsCdrPubSubType(cdr_type_name, std::move(native_type)));
    } else {
      std::lock_guard raw_lock(factory.raw_typesupport_mtx_);
      type_support = factory.raw_typesupport_;
    }

    if VLIKELY (type_support) {
      part->register_type(type_support);
    } else {
      VLOG_F("DdsFactory: Topic ", topic, " registration failed.");
    }

    dds::Topic* ptr = part->find_topic(topic, get_dds_duration(0));

    if VUNLIKELY (ptr && !validate_topic(ptr)) {
      part->delete_topic(ptr);
      return nullptr;
    }

    if (!ptr && dds_qos_ext.empty()) {
      ptr = part->create_topic(topic, type_support.get_type_name(), part->get_default_topic_qos());
    } else if (!ptr) {
      ptr = part->create_topic_with_profile(topic, type_support.get_type_name(), dds_qos_ext);
    }

    if VUNLIKELY (!ptr) {
      VLOG_E("DdsFactory: Failed to create topic: ", topic, ".");
      return nullptr;
    }

    dds_topic = std::shared_ptr<dds::Topic>(ptr, [id = std::move(cache_id)](dds::Topic* topic) {
      std::lock_guard lifecycle_lock(factory.participant_mtx_);

      {
        std::lock_guard lock(factory.mtx_);
        auto iter = factory.topic_map_.find(id);

        if (iter != factory.topic_map_.end() && iter->second.expired()) {
          factory.topic_map_.erase(iter);
        }
      }

      auto* participant = const_cast<dds::DomainParticipant*>(topic->get_participant());
      participant->delete_topic(topic);
    });

    lock.lock();

    auto [iter, inserted] = factory.topic_map_.emplace(std::move(id), dds_topic);

    if (!inserted) {
      auto inserted_topic = iter->second.lock();

      if VLIKELY (inserted_topic) {
        lock.unlock();
        dds_topic = std::move(inserted_topic);
      } else {
        iter->second = dds_topic;
      }
    }
  } else {
    lock.unlock();

    if VUNLIKELY (!validate_topic(dds_topic.get())) {
      return nullptr;
    }

    type_support = part->find_type(dds_topic->get_type_name());

    if (!type_support) {
      if (is_cdr_type) {
        type_support.reset(new DdsCdrPubSubType(cdr_type_name, std::move(native_type)));
      } else {
        std::lock_guard raw_lock(factory.raw_typesupport_mtx_);
        type_support = factory.raw_typesupport_;
      }
    }

    if VLIKELY (type_support) {
      part->register_type(type_support);
    } else {
      VLOG_F("DdsFactory: Topic ", topic, " registration failed.");
    }
  }

  const auto& expected_type_name = is_cdr_type ? cdr_type_name : factory.raw_typesupport_.get_type_name();

  if VUNLIKELY (dds_topic->get_type_name() != expected_type_name) {
    VLOG_F("DdsFactory: Topic ", topic, " type mismatch.");
  }

  return dds_topic;
}

std::pair<std::shared_ptr<dds::Topic>, std::shared_ptr<dds::Topic>> DdsFactory::create_method_topic(
    uint8_t type, const DdsTransport& transport, dds::DomainParticipant* part, bool is_cdr_type,
    const std::string& cdr_type_names) {
  const std::string& resp_topic = transport.topic + DdsTransport::kRespSuffix;

  if VUNLIKELY (transport.topic.empty() || resp_topic.empty()) {
    VLOG_F("DdsFactory: Method transport topic error.");
  }

  if VUNLIKELY (transport.topic == resp_topic) {
    VLOG_F("DdsFactory: Method transport topic req and resp cannot be equal.");
  }

  std::string req_cdr_type_name;
  std::string resp_cdr_type_name;

  if (is_cdr_type) {
    const auto separator = cdr_type_names.find('|');

    if (separator == std::string::npos) {
      req_cdr_type_name = cdr_type_names;
      resp_cdr_type_name = cdr_type_names;
    } else {
      if VUNLIKELY (separator == 0U) {
        VLOG_F("DdsFactory: CDR method request type name is empty.");
      }

      if VUNLIKELY (separator + 1U == cdr_type_names.size()) {
        VLOG_F("DdsFactory: CDR method response type name is empty.");
      }

      req_cdr_type_name = cdr_type_names.substr(0U, separator);
      resp_cdr_type_name = cdr_type_names.substr(separator + 1U);
    }
  }

  return {create_topic(type, transport, part, is_cdr_type, transport.topic, std::move(req_cdr_type_name)),
          create_topic(type, transport, part, is_cdr_type, resp_topic, std::move(resp_cdr_type_name))};
}

std::shared_ptr<dds::Publisher> DdsFactory::create_publisher(uint8_t type, const DdsTransport& transport,
                                                             dds::DomainParticipant* part) {
  static auto& factory = DdsFactory::get();

  const auto& dds_qos_ext = get_qos_ext(transport.qos_ext, "pub");
  const auto& writer_qos = get_qos_ext(transport.qos_ext, "writer");

  if VUNLIKELY (!part) {
    VLOG_E("DdsFactory: Cannot create publisher without participant.");
    return nullptr;
  }

  auto id = std::make_tuple(type, transport.domain, transport.qos, dds_qos_ext, writer_qos, part);

  std::shared_ptr<dds::Publisher> publisher;
  std::unique_lock lock(factory.mtx_);
  publisher = get_shared_ptr(factory.publisher_map_, id);

  if (!publisher) {
    lock.unlock();

    auto cache_id = id;

    dds::Publisher* ptr = nullptr;

    if (dds_qos_ext.empty()) {
      auto dds_qos = dds::PUBLISHER_QOS_DEFAULT;

      ptr = part->create_publisher(dds_qos, nullptr);
    } else {
      ptr = part->create_publisher_with_profile(dds_qos_ext, nullptr);
    }

    if VUNLIKELY (!ptr) {
      VLOG_E("DdsFactory: Failed to create publisher.");
      return nullptr;
    }

    publisher = std::shared_ptr<dds::Publisher>(ptr, [id = std::move(cache_id)](dds::Publisher* publisher) {
      {
        std::lock_guard lock(factory.mtx_);
        auto iter = factory.publisher_map_.find(id);

        if (iter != factory.publisher_map_.end() && iter->second.expired()) {
          factory.publisher_map_.erase(iter);
        }
      }

      auto* participant = const_cast<dds::DomainParticipant*>(publisher->get_participant());
      participant->delete_publisher(publisher);
    });

    lock.lock();

    auto [iter, inserted] = factory.publisher_map_.emplace(std::move(id), publisher);

    if (!inserted) {
      auto inserted_publisher = iter->second.lock();

      if VLIKELY (inserted_publisher) {
        lock.unlock();
        publisher = std::move(inserted_publisher);
      } else {
        iter->second = publisher;
      }
    }
  }

  return publisher;
}

std::shared_ptr<dds::Subscriber> DdsFactory::create_subscriber(uint8_t type, const DdsTransport& transport,
                                                               dds::DomainParticipant* part) {
  static auto& factory = DdsFactory::get();

  const auto& dds_qos_ext = get_qos_ext(transport.qos_ext, "sub");
  const auto& reader_qos = get_qos_ext(transport.qos_ext, "reader");

  if VUNLIKELY (!part) {
    VLOG_E("DdsFactory: Cannot create subscriber without participant.");
    return nullptr;
  }

  auto id = std::make_tuple(type, transport.domain, transport.qos, dds_qos_ext, reader_qos, part);

  std::shared_ptr<dds::Subscriber> subscriber;
  std::unique_lock lock(factory.mtx_);
  subscriber = get_shared_ptr(factory.subscriber_map_, id);

  if (!subscriber) {
    lock.unlock();

    auto cache_id = id;

    dds::Subscriber* ptr = nullptr;

    if (dds_qos_ext.empty()) {
      auto dds_qos = dds::SUBSCRIBER_QOS_DEFAULT;
      ptr = part->create_subscriber(dds_qos, nullptr);
    } else {
      ptr = part->create_subscriber_with_profile(dds_qos_ext, nullptr);
    }

    if VUNLIKELY (!ptr) {
      VLOG_E("DdsFactory: Failed to create subscriber.");
      return nullptr;
    }

    subscriber = std::shared_ptr<dds::Subscriber>(ptr, [id = std::move(cache_id)](dds::Subscriber* subscriber) {
      {
        std::lock_guard lock(factory.mtx_);
        auto iter = factory.subscriber_map_.find(id);

        if (iter != factory.subscriber_map_.end() && iter->second.expired()) {
          factory.subscriber_map_.erase(iter);
        }
      }
      auto* participant = const_cast<dds::DomainParticipant*>(subscriber->get_participant());
      participant->delete_subscriber(subscriber);
    });

    lock.lock();

    auto [iter, inserted] = factory.subscriber_map_.emplace(std::move(id), subscriber);

    if (!inserted) {
      auto inserted_subscriber = iter->second.lock();

      if VLIKELY (inserted_subscriber) {
        lock.unlock();
        subscriber = std::move(inserted_subscriber);
      } else {
        iter->second = subscriber;
      }
    }
  }

  return subscriber;
}

std::shared_ptr<dds::DataWriter> DdsFactory::create_datawriter(uint8_t type, const DdsTransport& transport,
                                                               dds::Publisher* publisher, dds::Topic* topic,
                                                               dds::DataWriterListener* listener, bool is_cdr_type,
                                                               int32_t priority) {
  (void)is_cdr_type;

  static auto& factory = DdsFactory::get();

  const auto& dds_qos_ext = get_qos_ext(transport.qos_ext, "writer");

  if VUNLIKELY (!publisher || !topic) {
    VLOG_E("DdsFactory: Cannot create datawriter without publisher/topic.");
    return nullptr;
  }

  auto dds_qos = dds::DATAWRITER_QOS_DEFAULT;

  if (dds_qos_ext.empty()) {
    if (transport.qos.empty()) {
      if ((type & kPublisher) || (type & kSubscriber)) {
        convert_qos(dds_qos, factory.default_event_qos_, transport.depth);
      } else if ((type & kClient) || (type & kServer)) {
        convert_qos(dds_qos, factory.default_method_qos_, transport.depth);
      } else if ((type & kSetter) || (type & kGetter)) {
        convert_qos(dds_qos, factory.default_field_qos_, transport.depth);
      }
    } else {
      convert_qos(dds_qos, DdsTransport::find_qos(transport.qos), transport.depth);
    }
  } else {
    const auto ret = publisher->get_datawriter_qos_from_profile(dds_qos_ext, dds_qos);

#ifdef VLINK_SUPPORT_DDS_V3
    if VUNLIKELY (ret != dds::RETCODE_OK) {
#else
    if VUNLIKELY (ret != ReturnCode_t::RETCODE_OK) {
#endif
      VLOG_E("DdsFactory: Failed to load writer QoS profile [", dds_qos_ext, "].");
      return nullptr;
    }
  }

  if (priority >= 0) {
    dds_qos.transport_priority().value = priority;
  }

  dds_qos.endpoint().history_memory_policy = rtps::PREALLOCATED_WITH_REALLOC_MEMORY_MODE;
  auto* ptr = publisher->create_datawriter(topic, dds_qos, listener);

  if VUNLIKELY (!ptr) {
    VLOG_E("DdsFactory: Failed to create datawriter.");
    return nullptr;
  }

  return std::shared_ptr<dds::DataWriter>(ptr, [](dds::DataWriter* writer) {
    writer->set_listener(nullptr, dds::StatusMask::none());
    auto* publisher = const_cast<dds::Publisher*>(writer->get_publisher());
    publisher->delete_datawriter(writer);
  });
}

std::shared_ptr<dds::DataReader> DdsFactory::create_datareader(uint8_t type, const DdsTransport& transport,
                                                               dds::Subscriber* subscriber, dds::Topic* topic,
                                                               dds::DataReaderListener* listener, bool is_cdr_type) {
  (void)is_cdr_type;

  static auto& factory = DdsFactory::get();

  const auto& dds_qos_ext = get_qos_ext(transport.qos_ext, "reader");

  if VUNLIKELY (!subscriber || !topic) {
    VLOG_E("DdsFactory: Cannot create datareader without subscriber/topic.");
    return nullptr;
  }

  dds::DataReader* ptr = nullptr;

  if (dds_qos_ext.empty()) {
    auto dds_qos = dds::DATAREADER_QOS_DEFAULT;

    if (transport.qos.empty()) {
      if ((type & kPublisher) || (type & kSubscriber)) {
        convert_qos(dds_qos, factory.default_event_qos_, transport.depth);
      } else if ((type & kClient) || (type & kServer)) {
        convert_qos(dds_qos, factory.default_method_qos_, transport.depth);
      } else if ((type & kSetter) || (type & kGetter)) {
        convert_qos(dds_qos, factory.default_field_qos_, transport.depth);
      }
    } else {
      convert_qos(dds_qos, DdsTransport::find_qos(transport.qos), transport.depth);
    }

    dds_qos.endpoint().history_memory_policy = rtps::PREALLOCATED_WITH_REALLOC_MEMORY_MODE;

    ptr = subscriber->create_datareader(topic, dds_qos, listener);
  } else {
    auto dds_qos = dds::DATAREADER_QOS_DEFAULT;
    const auto ret = subscriber->get_datareader_qos_from_profile(dds_qos_ext, dds_qos);

#ifdef VLINK_SUPPORT_DDS_V3
    if VLIKELY (ret == dds::RETCODE_OK) {
#else
    if VLIKELY (ret == ReturnCode_t::RETCODE_OK) {
#endif
      dds_qos.endpoint().history_memory_policy = rtps::PREALLOCATED_WITH_REALLOC_MEMORY_MODE;
      ptr = subscriber->create_datareader(topic, dds_qos, listener);
    }
  }

  if VUNLIKELY (!ptr) {
    VLOG_E("DdsFactory: Failed to create datareader.");
    return nullptr;
  }

  return std::shared_ptr<dds::DataReader>(ptr, [](dds::DataReader* reader) {
    reader->set_listener(nullptr, dds::StatusMask::none());
    auto* subscriber = const_cast<dds::Subscriber*>(reader->get_subscriber());
    subscriber->delete_datareader(reader);
  });
}

bool DdsFactory::write_data(dds::DataWriter* writer, const Bytes& bytes, uint64_t id) {
#ifdef VLINK_SUPPORT_DDS_V3
  static constexpr size_t kMaxRawPayloadSize =
      std::numeric_limits<uint32_t>::max() - (4U + sizeof(id) + sizeof(uint32_t)) - 3U;
#else
  static constexpr size_t kMaxRawPayloadSize =
      std::numeric_limits<uint32_t>::max() - (4U + sizeof(id) + sizeof(uint32_t));
#endif

  if VUNLIKELY (bytes.is_ptr()) {
    VLOG_E("DdsFactory: write_data() type mismatch, expected raw bytes but received ptr type.");
    return false;
  }

  if VUNLIKELY (bytes.size() > kMaxRawPayloadSize) {
    return false;
  }

  BuiltInRaw raw;
  raw.id() = id;

  raw.data().shallow_copy(bytes);

#ifdef VLINK_SUPPORT_DDS_V3
  return writer->write(&raw) == dds::RETCODE_OK;
#else
  return writer->write(&raw);
#endif
}

bool DdsFactory::write_cdr_data(dds::DataWriter* writer, const Bytes& bytes, rtps::WriteParams* params) {
  if VUNLIKELY (bytes.is_ptr() || bytes.size() < 4U || bytes.size() > std::numeric_limits<uint32_t>::max()) {
    VLOG_E("DdsFactory: write_cdr_data() expected an encapsulated CDR payload.");
    return false;
  }

#ifdef VLINK_SUPPORT_DDS_V3

  if (params) {
    return writer->write(const_cast<Bytes*>(&bytes), *params) == dds::RETCODE_OK;
  }

  return writer->write(const_cast<Bytes*>(&bytes)) == dds::RETCODE_OK;
#else

  if (params) {
    return writer->write(const_cast<Bytes*>(&bytes), *params);
  }

  return writer->write(const_cast<Bytes*>(&bytes));
#endif
}

int32_t DdsFactory::take_data(dds::DataReader* reader, ReadMessage& msg) {
  auto ret = reader->take(msg.samples, msg.infos, kMaxBatchSize);

#ifdef VLINK_SUPPORT_DDS_V3

  if (ret == dds::RETCODE_NO_DATA) {
    return 0;
  }

  if VUNLIKELY (ret != dds::RETCODE_OK) {
    VLOG_E("DdsFactory: Failed to take data.");
    return 0;
  }
#else

  if (ret == ReturnCode_t::RETCODE_NO_DATA) {
    return 0;
  }

  if VUNLIKELY (ret != ReturnCode_t::RETCODE_OK) {
    VLOG_E("DdsFactory: Failed to take data.");
    return 0;
  }
#endif

  return msg.samples.length();
}

void DdsFactory::return_data_loan(dds::DataReader* reader, ReadMessage& msg) {
  auto ret = reader->return_loan(msg.samples, msg.infos);

#ifdef VLINK_SUPPORT_DDS_V3

  if VUNLIKELY (ret != dds::RETCODE_OK) {
    VLOG_E("DdsFactory: Failed to return data loan.");
  }
#else

  if VUNLIKELY (ret != ReturnCode_t::RETCODE_OK) {
    VLOG_E("DdsFactory: Failed to return data loan.");
  }
#endif
}

int32_t DdsFactory::take_cdr_data(dds::DataReader* reader, ReadCdrMessage& msg) {
  auto ret = reader->take(msg.samples, msg.infos, kMaxBatchSize);

#ifdef VLINK_SUPPORT_DDS_V3

  if (ret == dds::RETCODE_NO_DATA) {
    return 0;
  }

  if VUNLIKELY (ret != dds::RETCODE_OK) {
    VLOG_E("DdsFactory: Failed to take data.");
    return 0;
  }
#else

  if (ret == ReturnCode_t::RETCODE_NO_DATA) {
    return 0;
  }

  if VUNLIKELY (ret != ReturnCode_t::RETCODE_OK) {
    VLOG_E("DdsFactory: Failed to take data.");
    return 0;
  }
#endif

  return msg.samples.length();
}

void DdsFactory::return_cdr_loan(dds::DataReader* reader, ReadCdrMessage& msg) {
  auto ret = reader->return_loan(msg.samples, msg.infos);

#ifdef VLINK_SUPPORT_DDS_V3

  if VUNLIKELY (ret != dds::RETCODE_OK) {
    VLOG_E("DdsFactory: Failed to return CDR loan.");
  }
#else

  if VUNLIKELY (ret != ReturnCode_t::RETCODE_OK) {
    VLOG_E("DdsFactory: Failed to return CDR loan.");
  }
#endif
}

void DdsFactory::discard_data(dds::DataReader* reader, const NodeImpl& instance, const std::atomic_bool& quit_flag) {
  if (instance.is_cdr_type) {
    ReadCdrMessage msg;

    while (!quit_flag.load(std::memory_order_acquire) && instance.has_suspend.load(std::memory_order_acquire) &&
           take_cdr_data(reader, msg) > 0) {
      return_cdr_loan(reader, msg);
    }
  } else {
    ReadMessage msg;

    while (!quit_flag.load(std::memory_order_acquire) && instance.has_suspend.load(std::memory_order_acquire) &&
           take_data(reader, msg) > 0) {
      return_data_loan(reader, msg);
    }
  }
}

uint64_t DdsFactory::get_guid_hash(const rtps::GUID_t& guid) noexcept {
  const auto& handle = static_cast<const rtps::InstanceHandle_t&>(guid);
  uint64_t result = 14695981039346656037ULL;

  for (size_t i = 0; i < 16U; ++i) {
    result ^= static_cast<uint64_t>(handle.value[i]);
    result *= 1099511628211ULL;
  }

  return result;
}

int DdsFactory::get_default_domain_id() {
  const std::string& domain_str = Utils::get_env("VLINK_DDS_DOMAIN");
  return Helpers::to_int(domain_str, 0);
}

bool DdsFactory::set_participant_qos(dds::DomainParticipantQos& dds_qos, const Transport::PropertiesMap& properties) {
  static const std::string& discovery_ip_str = Utils::get_env("VLINK_DISCOVERY_IP");
  static const std::string& ip_str = Utils::get_env("VLINK_DDS_IP", discovery_ip_str);
  static const std::string& ip_multicast_str = Utils::get_env("VLINK_DDS_MULTICAST_IP");
  static const std::string& peer_str = Utils::get_env("VLINK_DDS_PEER");
  static const std::string& buf_str = Utils::get_env("VLINK_DDS_BUF");
  static const std::string& mtu_str = Utils::get_env("VLINK_DDS_MTU");

  static bool enable_udp = Helpers::to_int(Utils::get_env("VLINK_DDS_UDP"), 1) != 0;
  static bool enable_tcp = Helpers::to_int(Utils::get_env("VLINK_DDS_TCP"), 0) != 0;
  static bool enable_shm = Helpers::to_int(Utils::get_env("VLINK_DDS_SHM"), 0) != 0;
  static bool enable_noblock = Helpers::to_int(Utils::get_env("VLINK_DDS_NOBLOCK"), 0) != 0;

  static bool enable_less_memory = Helpers::to_int(Utils::get_env("VLINK_DDS_LESS_MEMORY"), 0) != 0;

  static bool enable_ip_filter = Helpers::to_int(Utils::get_env("VLINK_DDS_IP_FILTER"), 0) != 0;

  static std::vector<std::string> default_ip_list = Utils::get_dds_default_address(enable_ip_filter);

  std::string prop_ip_str = ip_str;
  std::string prop_ip_multicast_str = ip_multicast_str;
  std::string prop_peer_str = peer_str;
  size_t prop_buf = 0;
  size_t prop_mtu = 0;
  uint16_t tcp_port = 0;
  bool prop_enable_udp = enable_udp;
  bool prop_enable_tcp = enable_tcp;
  [[maybe_unused]] bool prop_enable_shm = enable_shm;
  bool prop_enable_noblock = enable_noblock;
  [[maybe_unused]] bool prop_enable_less_memory = enable_less_memory;

  if (!buf_str.empty()) {
    std::from_chars(buf_str.data(), buf_str.data() + buf_str.size(), prop_buf);
  }

  if (!mtu_str.empty()) {
    std::from_chars(mtu_str.data(), mtu_str.data() + mtu_str.size(), prop_mtu);
  }

  for (const auto& [prop, value] : properties) {
    if (!Helpers::has_startwith(prop, "dds.")) {
      continue;
    }

    if (prop == "dds.ip") {
      prop_ip_str = value;
    } else if (prop == "dds.multicast.ip") {
      prop_ip_multicast_str = value;
    } else if (prop == "dds.peer") {
      prop_peer_str = value;
    } else if (prop == "dds.buf") {
      std::from_chars(value.data(), value.data() + value.size(), prop_buf);
    } else if (prop == "dds.mtu") {
      std::from_chars(value.data(), value.data() + value.size(), prop_mtu);
    } else if (prop == "dds.udp") {
      prop_enable_udp = (value == "1");
    } else if (prop == "dds.tcp") {
      prop_enable_tcp = (value == "1");
    } else if (prop == "dds.tcp.port") {
      const char* const end = value.data() + value.size();
      const auto result = std::from_chars(value.data(), end, tcp_port);

      if VUNLIKELY (result.ec != std::errc() || result.ptr != end) {
        VLOG_E("DdsFactory: Invalid TCP listener port: ", value, ".");
        return false;
      }
    } else if (prop == "dds.shm") {
      prop_enable_shm = (value == "1");
    } else if (prop == "dds.noblock") {
      prop_enable_noblock = (value == "1");
    } else if (prop == "dds.less_memory") {
      prop_enable_less_memory = (value == "1");
    } else {
      dds_qos.properties().properties().emplace_back(prop, value);
    }
  }

  dds_qos.transport().use_builtin_transports = false;
  dds_qos.wire_protocol().builtin.avoid_builtin_multicast = true;

  //   dds_qos.wire_protocol().port.domainIDGain = 250;
  //   dds_qos.wire_protocol().port.participantIDGain = 2;
  //   dds_qos.wire_protocol().port.portBase = 7400;
  //   dds_qos.wire_protocol().port.offsetd0 = 0;
  //   dds_qos.wire_protocol().port.offsetd1 = 10;
  //   dds_qos.wire_protocol().port.offsetd2 = 1;
  //   dds_qos.wire_protocol().port.offsetd3 = 11;
  // #ifdef VLINK_SUPPORT_DDS_V3
  //   dds_qos.wire_protocol().builtin.discovery_config.discoveryProtocol = rtps::DiscoveryProtocol::SIMPLE;
  // #else
  //   dds_qos.wire_protocol().builtin.discovery_config.discoveryProtocol = rtps::DiscoveryProtocol_t::SIMPLE;
  // #endif
  //   dds_qos.wire_protocol().builtin.discovery_config.use_SIMPLE_EndpointDiscoveryProtocol = true;
  //   dds_qos.wire_protocol().builtin.discovery_config.m_simpleEDP.use_PublicationReaderANDSubscriptionWriter = true;
  //   dds_qos.wire_protocol().builtin.discovery_config.m_simpleEDP.use_PublicationWriterANDSubscriptionReader = true;
  //   dds_qos.wire_protocol().builtin.discovery_config.leaseDuration = get_dds_duration(20000);
  //   dds_qos.wire_protocol().builtin.discovery_config.leaseDuration_announcementperiod = get_dds_duration(3000);
  //   dds_qos.wire_protocol().builtin.discovery_config.initial_announcements.count = 5;
  //   dds_qos.wire_protocol().builtin.discovery_config.initial_announcements.period = get_dds_duration(100);
  //   dds_qos.wire_protocol().builtin.discovery_config.ignoreParticipantFlags =
  //       static_cast<rtps::ParticipantFilteringFlags>(rtps::ParticipantFilteringFlags::FILTER_SAME_PROCESS);

  if (prop_enable_less_memory) {
    dds_qos.wire_protocol().builtin.readerHistoryMemoryPolicy = rtps::DYNAMIC_RESERVE_MEMORY_MODE;
    dds_qos.wire_protocol().builtin.writerHistoryMemoryPolicy = rtps::DYNAMIC_RESERVE_MEMORY_MODE;
    // dds_qos.allocation().participants = {2, 10, 1};
    // dds_qos.allocation().readers = {2, 20, 1};
    // dds_qos.allocation().writers = {2, 20, 1};
    // dds_qos.wire_protocol().builtin.readerPayloadSize = 512;
    // dds_qos.wire_protocol().builtin.writerPayloadSize = 512;
    // dds_qos.allocation().locators.max_unicast_locators = 4;
    // dds_qos.allocation().locators.max_multicast_locators = 1;
    // dds_qos.allocation().data_limits.max_user_data = 256;
    // dds_qos.allocation().data_limits.max_properties = 512;
    // dds_qos.allocation().data_limits.max_partitions = 256;
  }

  auto ssl_cfg = SslOptions::parse_from(properties);
  const bool ssl_cfg_valid = ssl_cfg.is_valid();

  if (ssl_cfg_valid) {
#if TLS_FOUND
    prop_enable_tcp = true;
    prop_enable_udp = false;
    prop_enable_shm = false;
#else
    VLOG_E("DdsFactory: Fast DDS was built without TLS support.");
    return false;
#endif
  }

#if !defined(__ANDROID__) && !defined(_WIN32)

  if (prop_enable_shm) {
    auto shm_descriptor = std::make_shared<rtps2::SharedMemTransportDescriptor>();
    uint32_t shm_segment_size = 0U;

    if (prop_buf > 0) {
      shm_segment_size = static_cast<uint32_t>(prop_buf);
    } else if (!prop_enable_less_memory) {
      shm_segment_size = 1280U * 1024U;
    }

    if (shm_segment_size > 0U) {
      shm_descriptor->segment_size(shm_segment_size);

      if (shm_descriptor->max_message_size() > shm_segment_size) {
        shm_descriptor->max_message_size(shm_segment_size);
      }
    }

    dds_qos.transport().user_transports.emplace_back(std::move(shm_descriptor));
  }
#else
  prop_enable_shm = false;
#endif

  if (prop_enable_udp) {
    rtps::Locator_t pdp_locator;
    pdp_locator.kind = LOCATOR_KIND_UDPv4;
    rtps::IPLocator::setIPv4(pdp_locator, "239.255.0.1");
    dds_qos.wire_protocol().builtin.metatrafficMulticastLocatorList.push_back(std::move(pdp_locator));
  }

  std::vector<std::string> ip_str_list;

  if (prop_ip_str.empty()) {
    ip_str_list = default_ip_list;
  } else {
    ip_str_list = Helpers::split_any(prop_ip_str);
  }

  if (prop_enable_udp) {
    rtps::LocatorList_t ip_locators = get_locators(ip_str_list);

    if (!ip_locators.empty()) {
      if (!prop_enable_shm) {
        dds_qos.wire_protocol().default_unicast_locator_list.push_back(ip_locators);
      }

      dds_qos.wire_protocol().builtin.metatrafficUnicastLocatorList.push_back(ip_locators);
    }

    if (!prop_ip_multicast_str.empty()) {
      const auto multicast_ip_list = Helpers::split_any(prop_ip_multicast_str);
      rtps::LocatorList_t multicast_ip_locators = get_locators(multicast_ip_list);

      if (!multicast_ip_locators.empty()) {
        dds_qos.wire_protocol().default_multicast_locator_list.push_back(std::move(multicast_ip_locators));
      }
    }
  }

  if (!prop_peer_str.empty() && (prop_enable_udp || prop_enable_tcp)) {
    auto peer_str_list = Helpers::split_any(prop_peer_str);
    rtps::LocatorList_t peer_locators = get_locators(peer_str_list, !prop_enable_udp, true);

    if (!peer_locators.empty()) {
      dds_qos.wire_protocol().builtin.initialPeersList.push_back(std::move(peer_locators));
    }
  }

  const bool restrict_interfaces = ip_str_list.size() == 1 || !prop_ip_str.empty();

  auto set_interfaces = [restrict_interfaces, &ip_str_list](rtps2::SocketTransportDescriptor& descriptor) {
    if (restrict_interfaces) {
#ifdef VLINK_SUPPORT_DDS_V3
      descriptor.interface_allowlist.reserve(ip_str_list.size());

      for (const auto& ip : ip_str_list) {
        descriptor.interface_allowlist.emplace_back(ip);
      }
#else
      descriptor.interfaceWhiteList = ip_str_list;
#endif
    }
  };

  if (prop_enable_udp) {
    auto udp_descriptor = std::make_shared<rtps2::UDPv4TransportDescriptor>();
    set_interfaces(*udp_descriptor);

    if (prop_buf > 0) {
      udp_descriptor->sendBufferSize = static_cast<uint32_t>(prop_buf);
      udp_descriptor->receiveBufferSize = static_cast<uint32_t>(prop_buf);
    }

    if (prop_mtu > 0) {
      udp_descriptor->maxMessageSize = static_cast<uint32_t>(prop_mtu);
    }

    udp_descriptor->non_blocking_send = prop_enable_noblock;

    dds_qos.transport().user_transports.emplace_back(std::move(udp_descriptor));
  }

  if (prop_enable_tcp) {
    auto tcp_descriptor = std::make_shared<rtps2::TCPv4TransportDescriptor>();
#ifdef VLINK_SUPPORT_DDS_V3
    set_interfaces(*tcp_descriptor);
#else
    if (restrict_interfaces) {
      for (const auto& locator : get_locators(ip_str_list)) {
        if (locator.kind == LOCATOR_KIND_UDPv4) {
          tcp_descriptor->interfaceWhiteList.emplace_back(rtps::IPLocator::toIPv4string(locator));
        }
      }

      if (tcp_descriptor->interfaceWhiteList.empty()) {
        VLOG_E("DdsFactory: TCP transport requires an IPv4 interface.");
        return false;
      }
    }
#endif

    if (prop_buf > 0) {
      tcp_descriptor->sendBufferSize = static_cast<uint32_t>(prop_buf);
      tcp_descriptor->receiveBufferSize = static_cast<uint32_t>(prop_buf);
    }

    tcp_descriptor->keep_alive_frequency_ms = 1000;
    tcp_descriptor->keep_alive_timeout_ms = 3000;
#if defined(VLINK_SUPPORT_DDS_V3) || FASTRTPS_VERSION_MINOR >= 14
    tcp_descriptor->non_blocking_send = prop_enable_noblock;
#endif

    if (ssl_cfg_valid) {
      tcp_descriptor->apply_security = true;

      if (!ssl_cfg.ca_file.empty()) {
        tcp_descriptor->tls_config.verify_file = ssl_cfg.ca_file;
      }

      if (!ssl_cfg.cert_file.empty()) {
        tcp_descriptor->tls_config.cert_chain_file = ssl_cfg.cert_file;
      }

      if (!ssl_cfg.key_file.empty()) {
        tcp_descriptor->tls_config.private_key_file = ssl_cfg.key_file;
      }

      if (!ssl_cfg.key_password.empty()) {
        tcp_descriptor->tls_config.password = ssl_cfg.key_password;
      }

#if defined(VLINK_SUPPORT_DDS_V3) || FASTRTPS_VERSION_MINOR >= 10
      if (!ssl_cfg.server_name.empty()) {
        tcp_descriptor->tls_config.server_name = ssl_cfg.server_name;
      }
#endif

      if (ssl_cfg.verify_peer) {
        tcp_descriptor->tls_config.add_verify_mode(
            rtps2::TCPTransportDescriptor::TLSConfig::TLSVerifyMode::VERIFY_PEER);
      } else {
        tcp_descriptor->tls_config.add_verify_mode(
            rtps2::TCPTransportDescriptor::TLSConfig::TLSVerifyMode::VERIFY_NONE);
      }

      tcp_descriptor->tls_config.add_option(rtps2::TCPTransportDescriptor::TLSConfig::TLSOptions::DEFAULT_WORKAROUNDS);
      tcp_descriptor->tls_config.add_option(rtps2::TCPTransportDescriptor::TLSConfig::TLSOptions::NO_SSLV2);
      tcp_descriptor->tls_config.add_option(rtps2::TCPTransportDescriptor::TLSConfig::TLSOptions::NO_SSLV3);
    }

    tcp_descriptor->add_listener_port(tcp_port);
    rtps::Locator_t tcp_locator;
    tcp_locator.kind = LOCATOR_KIND_TCPv4;
    rtps::IPLocator::setIPv4(tcp_locator, "0.0.0.0");
    rtps::IPLocator::setPhysicalPort(tcp_locator, 0);
    rtps::IPLocator::setLogicalPort(tcp_locator, 0);
    dds_qos.wire_protocol().builtin.metatrafficUnicastLocatorList.push_back(tcp_locator);
    dds_qos.wire_protocol().default_unicast_locator_list.push_back(tcp_locator);
    dds_qos.transport().user_transports.emplace_back(std::move(tcp_descriptor));
  }

  return true;
}

rtps::LocatorList_t DdsFactory::get_locators(const std::vector<std::string>& list, bool tcp, bool allow_port) {
  rtps::LocatorList_t locator_list;

  if (list.empty()) {
    return locator_list;
  }

  for (const auto& ip : list) {
    const auto sep = ip.find(':');
    const bool is_ipv6 = sep != std::string::npos && ip.find(':', sep + 1) != std::string::npos;

    if (allow_port && sep != std::string::npos && !is_ipv6) {
      uint16_t port = 0;
      const char* const end = ip.data() + ip.size();
      const auto result = std::from_chars(ip.data() + sep + 1, end, port);

      if (result.ec != std::errc() || result.ptr != end || port == 0) {
        continue;
      }

      rtps2::Locator locator;

      if (tcp) {
        locator.kind = LOCATOR_KIND_TCPv4;
        rtps::IPLocator::setPhysicalPort(locator, port);
      } else {
        locator.kind = LOCATOR_KIND_UDPv4;
        locator.port = port;
      }

      if VLIKELY (rtps::IPLocator::setIPv4(locator, ip.substr(0, sep))) {
        locator_list.push_back(std::move(locator));
      }
    } else if (is_ipv6) {
      if (tcp) {
        continue;
      }

      rtps2::Locator locator;
      locator.kind = LOCATOR_KIND_UDPv6;
      locator.port = 0;

      if VLIKELY (rtps::IPLocator::setIPv6(locator, ip)) {
        locator_list.push_back(std::move(locator));
      }
    } else if (sep == std::string::npos) {
      rtps2::Locator locator;
      locator.kind = tcp ? LOCATOR_KIND_TCPv4 : LOCATOR_KIND_UDPv4;
      locator.port = 0;

      if VLIKELY (rtps::IPLocator::setIPv4(locator, ip)) {
        locator_list.push_back(std::move(locator));
      }
    }
  }

  return locator_list;
}

std::string DdsFactory::get_qos_ext(const Transport::PropertiesMap& ext, const std::string& key) {
  auto iter = ext.find(key);

  if (iter == ext.end()) {
    return "";
  }

  return iter->second;
}

}  // namespace vlink
