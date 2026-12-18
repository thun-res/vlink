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

// NOLINTBEGIN

#include "./common_test.h"

#ifdef VLINK_SUPPORT_MQTT

#include <array>
#include <atomic>
#include <cstring>
#include <future>
#include <memory>
#include <sstream>
#include <string>
#include <thread>

#include "./base/helpers.h"
#include "./base/uuid.h"
#include "./transports/mqtt_transport.h"

static bool is_mqtt_broker_available() {
  static int result = -1;

  if (result >= 0) {
    return result != 0;
  }

  Publisher<int> probe(MqttTransport("vlink/test/probe", "probe"));
  result = probe.has_subscribers() ? 1 : 0;

  return result != 0;
}

#define MQTT_REQUIRE_BROKER()                                                  \
  do {                                                                         \
    if (!is_mqtt_broker_available()) {                                         \
      MESSAGE("MQTT broker not available at tcp://localhost:1883 - skipping"); \
      return;                                                                  \
    }                                                                          \
  } while (0)

TEST_SUITE("mqtt-init") {
  TEST_CASE("transport defaults are set correctly") {
    MESSAGE("[mqtt-init] transport defaults are set correctly");

    MqttTransport transport("vehicle/speed");

    CHECK(transport.address == "vehicle/speed");
    CHECK(transport.event.empty());
    CHECK(transport.domain == 0);
    CHECK(transport.qos == 1);
    CHECK(transport.fragment.empty());
    CHECK(transport.get_transport_type() == TransportType::kMqtt);
  }

  TEST_CASE("transport accepts all fields") {
    MESSAGE("[mqtt-init] transport accepts all fields");

    MqttTransport transport("my/topic", "my_event", 2, 0, "tcp://broker:1883");

    CHECK(transport.address == "my/topic");
    CHECK(transport.event == "my_event");
    CHECK(transport.domain == 2);
    CHECK(transport.qos == 0);
    CHECK(transport.fragment == "tcp://broker:1883");
  }

  TEST_CASE("transport equality compares all fields") {
    MESSAGE("[mqtt-init] transport equality compares all fields");

    MqttTransport a("addr1", "ev1", 0, 1, "");
    MqttTransport b("addr1", "ev1", 0, 1, "");
    MqttTransport c("addr2", "ev1", 0, 1, "");

    CHECK(a == b);
    CHECK(a != c);
  }

  TEST_CASE("url parses for all impl types") {
    MESSAGE("[mqtt-init] url parses for all impl types");

    Url url("mqtt://mqtt/init/parse1?event=ev1");

    CHECK(url.parse(kPublisher));
    CHECK(url.parse(kSubscriber));
    CHECK(url.parse(kServer));
    CHECK(url.parse(kClient));
    CHECK(url.parse(kSetter));
    CHECK(url.parse(kGetter));
  }

  TEST_CASE("unknown impl type throws on parse") {
    MESSAGE("[mqtt-init] unknown impl type throws on parse");

    Url url("mqtt://mqtt/init/parse2");

    CHECK_THROWS_AS(url.parse(kUnknownImplType), std::runtime_error);
  }

  TEST_CASE("invalid transport scheme throws on construction") { CHECK_THROWS(Publisher<int>("mqtt1://bad/url")); }

  TEST_CASE("transport with negative domain is invalid") {
    MESSAGE("[mqtt-init] transport with negative domain is invalid");

    MqttTransport transport("addr");
    transport.domain = -1;

    CHECK(!transport.is_valid());
  }

  TEST_CASE("transport with qos above 2 is invalid") {
    MESSAGE("[mqtt-init] transport with qos above 2 is invalid");

    MqttTransport transport("addr");
    transport.qos = 3;

    CHECK(!transport.is_valid());
  }

  TEST_CASE("transport with empty address is invalid") {
    MESSAGE("[mqtt-init] transport with empty address is invalid");

    MqttTransport transport("");

    CHECK(!transport.is_valid());
  }

  TEST_CASE("transport is valid for all qos levels 0 to 2") {
    MESSAGE("[mqtt-init] transport is valid for all qos levels 0 to 2");

    for (int q = 0; q <= 2; ++q) {
      MqttTransport transport("addr", "", 0, q);

      CHECK(transport.is_valid());
    }
  }

  TEST_CASE("global and node mqtt properties resolve precedence and defaults") {
    MESSAGE("[mqtt-init] global and node mqtt properties resolve precedence and defaults");

    struct GlobalPropertyGuard final {
      std::string prev_domain;
      std::string prev_qos;
      std::string prev_broker;
      std::string prev_keepalive;

      GlobalPropertyGuard()
          : prev_domain(MqttTransport::get_global_property("mqtt.domain")),
            prev_qos(MqttTransport::get_global_property("mqtt.qos")),
            prev_broker(MqttTransport::get_global_property("mqtt.broker")),
            prev_keepalive(MqttTransport::get_global_property("mqtt.keepalive")) {}

      ~GlobalPropertyGuard() {
        MqttTransport::set_global_property("mqtt.domain", prev_domain);
        MqttTransport::set_global_property("mqtt.qos", prev_qos);
        MqttTransport::set_global_property("mqtt.broker", prev_broker);
        MqttTransport::set_global_property("mqtt.keepalive", prev_keepalive);
      }
    } guard;

    MqttTransport::set_global_property("mqtt.domain", "7");
    MqttTransport::set_global_property("mqtt.qos", "2");
    MqttTransport::set_global_property("mqtt.broker", "tcp://127.0.0.1:1");

    Url default_url("mqtt://sensor/prop_defaults?event=data");
    REQUIRE(default_url.parse(kPublisher));
    REQUIRE_EQ(default_url.get_transport_type(), TransportType::kMqtt);
    const auto* parsed_default = static_cast<const MqttTransport*>(default_url.get_target());
    REQUIRE(parsed_default != nullptr);
    CHECK_EQ(parsed_default->domain, 7);
    CHECK_EQ(parsed_default->qos, 2);

    Url override_url("mqtt://sensor/prop_defaults?event=data&domain=3&qos=0#tcp://127.0.0.1:2");
    REQUIRE(override_url.parse(kPublisher));
    REQUIRE_EQ(override_url.get_transport_type(), TransportType::kMqtt);
    const auto* parsed_override = static_cast<const MqttTransport*>(override_url.get_target());
    REQUIRE(parsed_override != nullptr);
    CHECK_EQ(parsed_override->domain, 3);
    CHECK_EQ(parsed_override->qos, 0);
    CHECK_EQ(parsed_override->fragment, "tcp://127.0.0.1:2");

    const std::string topic = "mqtt/init/props_" + Utils::get_pid_str();

    Publisher<int> global_pub("mqtt://" + topic + "?event=data", InitType::kWithoutInit);
    global_pub.set_property("mqtt.auto_reconnect", "false");
    global_pub.set_property("mqtt.connect_timeout", "1");
    REQUIRE(global_pub.init());

    Publisher<int> frag_pub("mqtt://" + topic + "?event=data#tcp://127.0.0.1:2", InitType::kWithoutInit);
    frag_pub.set_property("mqtt.keepalive", "60");
    frag_pub.set_property("mqtt.clean_session", "true");
    frag_pub.set_property("mqtt.auto_reconnect", "false");
    frag_pub.set_property("mqtt.connect_timeout", "1");
    frag_pub.set_property("mqtt.unknown_ignored_key", "value");
    REQUIRE(frag_pub.init());

    Publisher<int> node_pub("mqtt://" + topic + "?event=data#tcp://127.0.0.1:3", InitType::kWithoutInit);
    node_pub.set_property("mqtt.broker", "tcp://127.0.0.1:2");
    node_pub.set_property("mqtt.keepalive", "60");
    node_pub.set_property("mqtt.clean_session", "1");
    node_pub.set_property("mqtt.auto_reconnect", "0");
    node_pub.set_property("mqtt.reconnect_interval_ms", "25");
    node_pub.set_property("mqtt.will.qos", "2");
    node_pub.set_property("mqtt.connect_timeout", "1");
    REQUIRE(node_pub.init());

    CHECK_NE(global_pub.get_abstract_node(), frag_pub.get_abstract_node());
    CHECK_EQ(frag_pub.get_abstract_node(), node_pub.get_abstract_node());
    CHECK(!frag_pub.has_subscribers());

    Publisher<int> url_domain_pub("mqtt://" + topic + "?event=data&domain=4&qos=0#tcp://127.0.0.1:2",
                                  InitType::kWithoutInit);
    url_domain_pub.set_property("mqtt.keepalive", "60");
    url_domain_pub.set_property("mqtt.clean_session", "true");
    url_domain_pub.set_property("mqtt.auto_reconnect", "false");
    url_domain_pub.set_property("mqtt.connect_timeout", "1");
    REQUIRE(url_domain_pub.init());

    Publisher<int> prop_domain_pub("mqtt://" + topic + "?event=data#tcp://127.0.0.1:2", InitType::kWithoutInit);
    prop_domain_pub.set_property("mqtt.domain", "4");
    prop_domain_pub.set_property("mqtt.qos", "0");
    prop_domain_pub.set_property("mqtt.keepalive", "60");
    prop_domain_pub.set_property("mqtt.clean_session", "true");
    prop_domain_pub.set_property("mqtt.auto_reconnect", "false");
    prop_domain_pub.set_property("mqtt.connect_timeout", "1");
    REQUIRE(prop_domain_pub.init());
    CHECK_EQ(url_domain_pub.get_abstract_node(), prop_domain_pub.get_abstract_node());

    REQUIRE(prop_domain_pub.deinit());
    prop_domain_pub.set_property("mqtt.domain", "");
    prop_domain_pub.set_property("mqtt.qos", "");
    REQUIRE(prop_domain_pub.init());
    CHECK_EQ(prop_domain_pub.get_abstract_node(), frag_pub.get_abstract_node());

    Publisher<int> custom_pub("mqtt://" + topic + "?event=data", InitType::kWithoutInit);
    custom_pub.set_property("mqtt.broker", "tcp://127.0.0.1:2");
    custom_pub.set_property("mqtt.domain", "4");
    custom_pub.set_property("mqtt.qos", "0");
    custom_pub.set_property("mqtt.client_id", "exact_cid_" + Utils::get_pid_str());
    custom_pub.set_property("mqtt.clean_session", "false");
    custom_pub.set_property("mqtt.keepalive", "30");
    custom_pub.set_property("mqtt.connect_timeout", "1");
    custom_pub.set_property("mqtt.auto_reconnect", "false");
    custom_pub.set_property("mqtt.reconnect_interval_ms", "20");
    custom_pub.set_property("mqtt.reconnect_max_interval_ms", "80");
    custom_pub.set_property("mqtt.reconnect_max_retries", "2");
    custom_pub.set_property("mqtt.retained", "true");
    custom_pub.set_property("mqtt.will.topic", topic + "/will");
    custom_pub.set_property("mqtt.will.payload", "offline");
    custom_pub.set_property("mqtt.will.qos", "1");
    custom_pub.set_property("mqtt.will.retained", "false");
    REQUIRE(custom_pub.init());

    CHECK_NE(custom_pub.get_abstract_node(), node_pub.get_abstract_node());
    CHECK(!custom_pub.has_subscribers());

    Publisher<int> raw_hash_pub("mqtt://" + topic + "?event=data#tcp://127.0.0.1:2#raw", InitType::kWithoutInit);
    raw_hash_pub.set_property("mqtt.keepalive", "60");
    raw_hash_pub.set_property("mqtt.clean_session", "true");
    raw_hash_pub.set_property("mqtt.auto_reconnect", "false");
    raw_hash_pub.set_property("mqtt.connect_timeout", "1");
    REQUIRE(raw_hash_pub.init());

    Publisher<int> raw_comma_pub("mqtt://" + topic + "?event=data#raw,tcp://127.0.0.1:2", InitType::kWithoutInit);
    raw_comma_pub.set_property("mqtt.keepalive", "60");
    raw_comma_pub.set_property("mqtt.clean_session", "true");
    raw_comma_pub.set_property("mqtt.auto_reconnect", "false");
    raw_comma_pub.set_property("mqtt.connect_timeout", "1");
    REQUIRE(raw_comma_pub.init());

    CHECK_EQ(raw_hash_pub.get_abstract_node(), raw_comma_pub.get_abstract_node());
    CHECK_NE(raw_hash_pub.get_abstract_node(), frag_pub.get_abstract_node());

    Publisher<int> wildcard_will_pub("mqtt://" + topic + "?event=data#tcp://127.0.0.1:2", InitType::kWithoutInit);
    wildcard_will_pub.set_property("mqtt.keepalive", "60");
    wildcard_will_pub.set_property("mqtt.clean_session", "true");
    wildcard_will_pub.set_property("mqtt.auto_reconnect", "false");
    wildcard_will_pub.set_property("mqtt.connect_timeout", "1");
    wildcard_will_pub.set_property("mqtt.will.topic", "status/#");
    REQUIRE(wildcard_will_pub.init());
    CHECK_EQ(wildcard_will_pub.get_abstract_node(), frag_pub.get_abstract_node());

    MqttTransport::set_global_property("mqtt.keepalive", "45");
    Publisher<int> valid_ka_pub("mqtt://" + topic + "?event=data#tcp://127.0.0.1:2", InitType::kWithoutInit);
    valid_ka_pub.set_property("mqtt.clean_session", "true");
    valid_ka_pub.set_property("mqtt.auto_reconnect", "false");
    valid_ka_pub.set_property("mqtt.connect_timeout", "1");
    REQUIRE(valid_ka_pub.init());

    Publisher<int> invalid_ka_pub("mqtt://" + topic + "?event=data#tcp://127.0.0.1:2", InitType::kWithoutInit);
    invalid_ka_pub.set_property("mqtt.keepalive", "not_a_number");
    invalid_ka_pub.set_property("mqtt.clean_session", "true");
    invalid_ka_pub.set_property("mqtt.auto_reconnect", "false");
    invalid_ka_pub.set_property("mqtt.connect_timeout", "1");
    REQUIRE(invalid_ka_pub.init());
    CHECK_EQ(invalid_ka_pub.get_abstract_node(), valid_ka_pub.get_abstract_node());
    MqttTransport::set_global_property("mqtt.keepalive", "");

    MqttTransport comma_pw_hash("sensor/temp", "", 0, 1, "tcp://alice:a,b@broker:1883#raw");
    std::ostringstream oss_hash;
    oss_hash << comma_pw_hash;
    CHECK(oss_hash.str().find("alice") == std::string::npos);
    CHECK(oss_hash.str().find("a,b") == std::string::npos);
    CHECK(oss_hash.str().find("[fragment]tcp://broker:1883#raw") != std::string::npos);

    MqttTransport comma_pw_tail("sensor/temp", "", 0, 1, "tcp://alice:a,b@broker:1883,raw");
    std::ostringstream oss_tail;
    oss_tail << comma_pw_tail;
    CHECK(oss_tail.str().find("alice") == std::string::npos);
    CHECK(oss_tail.str().find("a,b") == std::string::npos);
    CHECK(oss_tail.str().find("[fragment]tcp://broker:1883,raw") != std::string::npos);

    MqttTransport pub_wildcard("sensor/+");
    REQUIRE(pub_wildcard.parse(kPublisher));
    CHECK_FALSE(pub_wildcard.is_valid());
    MqttTransport sub_wildcard("sensor/+");
    REQUIRE(sub_wildcard.parse(kSubscriber));
    CHECK(sub_wildcard.is_valid());

    {
      Subscriber<int> prop_dom_wildcard("mqtt://sensor/+?domain=0#tcp://127.0.0.1:2", InitType::kWithoutInit);
      prop_dom_wildcard.set_property("mqtt.domain", "1");
      prop_dom_wildcard.set_property("mqtt.auto_reconnect", "false");
      prop_dom_wildcard.set_property("mqtt.connect_timeout", "1");
      CHECK_THROWS_AS((void)prop_dom_wildcard.init(), std::exception);
      CHECK_THROWS_AS((void)prop_dom_wildcard.listen([](const int&) {}), std::exception);
      CHECK_FALSE(prop_dom_wildcard.has_inited());
      CHECK_FALSE(prop_dom_wildcard.deinit());

      prop_dom_wildcard.set_property("mqtt.domain", "0");
      REQUIRE(prop_dom_wildcard.init());
      REQUIRE(prop_dom_wildcard.listen([](const int&) {}));
    }

    {
      Publisher<int> bare_ssl_pub("mqtt://" + topic + "?event=data#127.0.0.1:8883", InitType::kWithoutInit);
      bare_ssl_pub.set_property("ssl.ca", "/nonexistent/ca.pem");
      bare_ssl_pub.set_property("mqtt.auto_reconnect", "false");
      bare_ssl_pub.set_property("mqtt.connect_timeout", "1");
      REQUIRE(bare_ssl_pub.init());

      Publisher<int> mqtt_scheme_ssl_pub("mqtt://" + topic + "?event=data", InitType::kWithoutInit);
      mqtt_scheme_ssl_pub.set_property("mqtt.broker", " mqtt://127.0.0.1:8883 ");
      mqtt_scheme_ssl_pub.set_property("ssl.ca", "/nonexistent/ca.pem");
      mqtt_scheme_ssl_pub.set_property("mqtt.auto_reconnect", "false");
      mqtt_scheme_ssl_pub.set_property("mqtt.connect_timeout", "1");
      REQUIRE(mqtt_scheme_ssl_pub.init());

      Publisher<int> explicit_ssl_pub("mqtt://" + topic + "?event=data#ssl://127.0.0.1:8883", InitType::kWithoutInit);
      explicit_ssl_pub.set_property("ssl.ca", "/nonexistent/ca.pem");
      explicit_ssl_pub.set_property("mqtt.auto_reconnect", "false");
      explicit_ssl_pub.set_property("mqtt.connect_timeout", "1");
      REQUIRE(explicit_ssl_pub.init());
      CHECK_EQ(bare_ssl_pub.get_abstract_node(), explicit_ssl_pub.get_abstract_node());
      CHECK_EQ(mqtt_scheme_ssl_pub.get_abstract_node(), explicit_ssl_pub.get_abstract_node());
    }

    {
      Subscriber<int> url_dom_override("mqtt://sensor/+?domain=7#tcp://127.0.0.1:2", InitType::kWithoutInit);
      url_dom_override.set_property("mqtt.domain", "0");
      url_dom_override.set_property("mqtt.auto_reconnect", "false");
      url_dom_override.set_property("mqtt.connect_timeout", "1");
      REQUIRE(url_dom_override.init());
      CHECK(url_dom_override.has_inited());

      Getter<int> getter_dom_override("mqtt://sensor/+?domain=7#tcp://127.0.0.1:2", InitType::kWithoutInit);
      getter_dom_override.set_property("mqtt.domain", "0");
      getter_dom_override.set_property("mqtt.auto_reconnect", "false");
      getter_dom_override.set_property("mqtt.connect_timeout", "1");
      REQUIRE(getter_dom_override.init());
      CHECK(getter_dom_override.has_inited());

      Subscriber<int> mid_wildcard("mqtt://sensor/+/temp?domain=7#tcp://127.0.0.1:2", InitType::kWithoutInit);
      mid_wildcard.set_property("mqtt.auto_reconnect", "false");
      mid_wildcard.set_property("mqtt.connect_timeout", "1");
      REQUIRE(mid_wildcard.init());

      Subscriber<int> raw_wildcard("mqtt://sensor/+?domain=7#tcp://127.0.0.1:2#raw", InitType::kWithoutInit);
      raw_wildcard.set_property("mqtt.auto_reconnect", "false");
      raw_wildcard.set_property("mqtt.connect_timeout", "1");
      REQUIRE(raw_wildcard.init());
    }

    Publisher<int> bare_host_pub("mqtt://" + topic + "?event=data#127.0.0.1:2", InitType::kWithoutInit);
    bare_host_pub.set_property("mqtt.keepalive", "60");
    bare_host_pub.set_property("mqtt.clean_session", "true");
    bare_host_pub.set_property("mqtt.auto_reconnect", "false");
    bare_host_pub.set_property("mqtt.connect_timeout", "1");
    REQUIRE(bare_host_pub.init());
    CHECK_NE(bare_host_pub.get_abstract_node(), global_pub.get_abstract_node());

    Publisher<int> bare_hostname_pub("mqtt://" + topic + "?event=data#127.0.0.2", InitType::kWithoutInit);
    bare_hostname_pub.set_property("mqtt.keepalive", "60");
    bare_hostname_pub.set_property("mqtt.clean_session", "true");
    bare_hostname_pub.set_property("mqtt.auto_reconnect", "false");
    bare_hostname_pub.set_property("mqtt.connect_timeout", "1");
    REQUIRE(bare_hostname_pub.init());
    CHECK_NE(bare_hostname_pub.get_abstract_node(), global_pub.get_abstract_node());
    CHECK_NE(bare_hostname_pub.get_abstract_node(), bare_host_pub.get_abstract_node());
  }
}

TEST_SUITE("mqtt-pubsub") {
  TEST_CASE("shared subscribers deliver on their own loops") {
    MQTT_REQUIRE_BROKER();
    MessageLoop first_loop;
    MessageLoop second_loop;
    REQUIRE(first_loop.async_run());
    REQUIRE(second_loop.async_run());
    const auto first_thread = first_loop.invoke_task([] { return std::this_thread::get_id(); }).get();
    const auto second_thread = second_loop.invoke_task([] { return std::this_thread::get_id(); }).get();
    std::promise<std::thread::id> first_received;
    std::promise<std::thread::id> second_received;
    auto first_result = first_received.get_future();
    auto second_result = second_received.get_future();
    const MqttTransport transport("mqtt/evt/owner_loops", "data");
    Subscriber<Bytes> first(transport);
    REQUIRE(first.attach(&first_loop));
    REQUIRE(first.listen([&](const Bytes&) { first_received.set_value(std::this_thread::get_id()); }));
    Subscriber<Bytes> second(transport);
    REQUIRE(second.attach(&second_loop));
    REQUIRE(second.listen([&](const Bytes&) { second_received.set_value(std::this_thread::get_id()); }));
    Publisher<Bytes> publisher(transport);
    REQUIRE(publisher.publish(Bytes{1, 2, 3}, true));
    REQUIRE(first_result.wait_for(3s) == std::future_status::ready);
    REQUIRE(second_result.wait_for(3s) == std::future_status::ready);
    CHECK(first_result.get() == first_thread);
    CHECK(second_result.get() == second_thread);
  }

  TEST_CASE("framed messages isolate domains even when broker topics coincide") {
    MQTT_REQUIRE_BROKER();

    const std::string prefix = "mqtt/domain/" + Uuid::generate_random().to_compact_string() + "/";
    std::atomic<int> local{0};
    std::atomic<int> remote{0};
    std::atomic<bool> crossed{false};
    Subscriber<int> wildcard(MqttTransport(prefix + "+", "data", 0));
    Subscriber<int> exact(MqttTransport(prefix + "temp", "data", 7));
    REQUIRE(wildcard.listen([&](const int& value) {
      if (value != 1) {
        crossed = true;
      }
      local = value;
    }));
    REQUIRE(exact.listen([&](const int& value) {
      if (value != 2 && value != 3) {
        crossed = true;
      }
      remote = value;
    }));

    Publisher<int> pub7(MqttTransport(prefix + "temp", "data", 7));
    Publisher<int> pub0(MqttTransport(prefix + "temp_7", "data", 0));
    REQUIRE(pub7.publish(2));
    REQUIRE(common_test::wait_until([&] { return remote == 2; }, 3s));
    REQUIRE(pub0.publish(1));
    REQUIRE(common_test::wait_until([&] { return local == 1; }, 3s));
    REQUIRE(pub7.publish(3));
    REQUIRE(common_test::wait_until([&] { return remote == 3; }, 3s));
    CHECK_FALSE(crossed.load());
  }

  TEST_CASE("bytes payload is delivered to subscriber") {
    MESSAGE("[mqtt-pubsub] bytes payload is delivered to subscriber");

    MQTT_REQUIRE_BROKER();

    std::atomic<bool> received{false};
    Bytes captured;

    Publisher<Bytes> pub(MqttTransport("mqtt/evt/pubsub1", "data"));
    Subscriber<Bytes> sub("mqtt://mqtt/evt/pubsub1?event=data");

    sub.listen([&](const Bytes& data) {
      captured = data;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.has_subscribers());

    Bytes payload{0xDE, 0xAD, 0xBE, 0xEF};
    CHECK(pub.publish(payload));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
    REQUIRE(captured.size() == 4u);
    CHECK(captured[0] == 0xDE);
    CHECK(captured[3] == 0xEF);
  }

  TEST_CASE("string payload round trips correctly") {
    MESSAGE("[mqtt-pubsub] string payload round trips correctly");

    MQTT_REQUIRE_BROKER();

    std::atomic<bool> received{false};
    std::string captured;

    Publisher<std::string> pub(MqttTransport("mqtt/evt/str1", "data"));
    Subscriber<std::string> sub("mqtt://mqtt/evt/str1?event=data");

    sub.listen([&](const std::string& val) {
      captured = val;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(std::string("hello_mqtt")));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
    CHECK(captured == "hello_mqtt");
  }

  TEST_CASE("integer payload round trips correctly") {
    MESSAGE("[mqtt-pubsub] integer payload round trips correctly");

    MQTT_REQUIRE_BROKER();

    std::atomic<int> captured{0};
    std::atomic<bool> received{false};

    Publisher<int> pub(MqttTransport("mqtt/evt/int1", "data"));
    Subscriber<int> sub("mqtt://mqtt/evt/int1?event=data");

    sub.listen([&](const int& v) {
      captured.store(v, std::memory_order_relaxed);
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(7654));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
    CHECK(captured.load() == 7654);
  }

  TEST_CASE("all published messages are received") {
    MESSAGE("[mqtt-pubsub] all published messages are received");

    MQTT_REQUIRE_BROKER();

    std::atomic<int> count{0};

    Publisher<int> pub(MqttTransport("mqtt/evt/multi1", "data"));
    Subscriber<int> sub("mqtt://mqtt/evt/multi1?event=data");

    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub.wait_for_subscribers(1s));

    for (int i = 0; i < 10; ++i) {
      pub.publish(i);
      std::this_thread::sleep_for(20ms);
    }

    std::this_thread::sleep_for(100ms);

    CHECK(count.load() >= 10);
  }

  TEST_CASE("multiple subscribers each receive all messages") {
    MESSAGE("[mqtt-pubsub] multiple subscribers each receive all messages");

    MQTT_REQUIRE_BROKER();

    std::atomic<int> count1{0};
    std::atomic<int> count2{0};

    Publisher<Bytes> pub(MqttTransport("mqtt/evt/multisub1", "data"));
    Subscriber<Bytes> sub1("mqtt://mqtt/evt/multisub1?event=data");
    Subscriber<Bytes> sub2("mqtt://mqtt/evt/multisub1?event=data");

    sub1.listen([&](const Bytes& d) {
      (void)d;

      count1.fetch_add(1, std::memory_order_relaxed);
    });
    sub2.listen([&](const Bytes& d) {
      (void)d;

      count2.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub.wait_for_subscribers(1s));

    for (int i = 0; i < 3; ++i) {
      pub.publish(Bytes{static_cast<uint8_t>(i)});
      std::this_thread::sleep_for(50ms);
    }

    std::this_thread::sleep_for(100ms);

    CHECK(count1.load() >= 3);
    CHECK(count2.load() >= 3);
  }

  TEST_CASE("force publish succeeds without subscribers") {
    MESSAGE("[mqtt-pubsub] force publish succeeds without subscribers");

    MQTT_REQUIRE_BROKER();

    Publisher<Bytes> pub(MqttTransport("mqtt/evt/force1", "data"));

    for (int i = 0; i < 5; ++i) {
      CHECK(pub.publish(Bytes{static_cast<uint8_t>(i)}, true));
    }
  }
}

TEST_SUITE("mqtt-method") {
  TEST_CASE("queued replies cannot cross a client restart") {
    MQTT_REQUIRE_BROKER();
    common_test::check_client_restart(MqttTransport("mqtt/mth/client_restart", "call"));
  }

  TEST_CASE("shared methods preserve server and client callback loops") {
    MQTT_REQUIRE_BROKER();
    MessageLoop first_loop;
    MessageLoop second_loop;
    REQUIRE(first_loop.async_run());
    REQUIRE(second_loop.async_run());
    const auto first_thread = first_loop.invoke_task([] { return std::this_thread::get_id(); }).get();
    const auto second_thread = second_loop.invoke_task([] { return std::this_thread::get_id(); }).get();
    const MqttTransport first_transport("mqtt/rpc/owner_loops", "first");
    const MqttTransport second_transport("mqtt/rpc/owner_loops", "second");
    std::atomic<bool> first_on_loop{true};
    std::atomic<bool> second_on_loop{true};
    std::promise<std::thread::id> received;
    auto result = received.get_future();
    std::promise<int> pending_response;
    auto pending_result = pending_response.get_future();
    std::optional<int> nested_response;
    Server<int, int> first_server(first_transport);
    REQUIRE(first_server.attach(&first_loop));
    REQUIRE(first_server.listen([&](const int& req, int& resp) {
      if (std::this_thread::get_id() != first_thread) {
        first_on_loop.store(false, std::memory_order_relaxed);
      }

      resp = req + 1;
    }));
    Server<int, int> second_server(second_transport);
    REQUIRE(second_server.attach(&second_loop));
    REQUIRE(second_server.listen([&](const int& req, int& resp) {
      if (std::this_thread::get_id() != second_thread) {
        second_on_loop.store(false, std::memory_order_relaxed);
      }

      resp = req + 2;
    }));
    Client<int, int> first(first_transport);
    REQUIRE(first.attach(&second_loop));
    Client<int, int> second(second_transport);
    REQUIRE(second.attach(&first_loop));
    auto first_sync = second_loop.invoke_task([&] { return first.invoke(10, 2s); });
    REQUIRE(first_sync.wait_for(3s) == std::future_status::ready);
    CHECK(first_sync.get() == std::optional<int>(11));
    auto second_sync = first_loop.invoke_task([&] { return second.invoke(20, 2s); });
    REQUIRE(second_sync.wait_for(3s) == std::future_status::ready);
    CHECK(second_sync.get() == std::optional<int>(22));
    REQUIRE(first.invoke(1, [&](const int&) {
      CHECK(first.invoke(2, [&](const int& resp) { pending_response.set_value(resp); }));
      nested_response = first.invoke(3, 2s);
      received.set_value(std::this_thread::get_id());
    }));
    REQUIRE(result.wait_for(3s) == std::future_status::ready);
    CHECK(result.get() == second_thread);
    CHECK(nested_response == std::optional<int>(4));
    REQUIRE(pending_result.wait_for(3s) == std::future_status::ready);
    CHECK_EQ(pending_result.get(), 3);
    CHECK(first_on_loop.load(std::memory_order_relaxed));
    CHECK(second_on_loop.load(std::memory_order_relaxed));
  }

  TEST_CASE("fire and forget send increments server counter") {
    MESSAGE("[mqtt-method] fire and forget send increments server counter");

    MQTT_REQUIRE_BROKER();

    std::atomic<int> counter{0};

    Server<std::string> server(MqttTransport("mqtt/mth/send1", "req"));
    server.listen([&](const std::string& req) {
      (void)req;

      counter.fetch_add(1, std::memory_order_relaxed);
    });

    Client<std::string> client("mqtt://mqtt/mth/send1?event=req");
    CHECK(client.wait_for_connected(1s));
    CHECK(client.is_connected());

    CHECK(client.send("fire1"));
    std::this_thread::sleep_for(100ms);
    CHECK(counter.load() == 1);

    CHECK(client.send("fire2"));
    std::this_thread::sleep_for(100ms);
    CHECK(counter.load() == 2);
  }

  TEST_CASE("invoke returns correct response for all overloads") {
    MESSAGE("[mqtt-method] invoke returns correct response for all overloads");

    MQTT_REQUIRE_BROKER();

    Server<std::string, std::string> server(MqttTransport("mqtt/mth/invoke1", "req"));
    server.listen([](const std::string& req, std::string& resp) { resp = "mqtt:" + req; });

    Client<std::string, std::string> client("mqtt://mqtt/mth/invoke1?event=req");
    CHECK(client.wait_for_connected(1s));

    SUBCASE("sync optional") {
      auto resp = client.invoke("ping");
      REQUIRE(resp.has_value());
      CHECK(*resp == "mqtt:ping");
    }

    SUBCASE("sync ref overload") {
      std::string out;
      CHECK(client.invoke("pong", out, 5s));
      CHECK(out == "mqtt:pong");
    }

    SUBCASE("async future") {
      auto fut = client.async_invoke("async");
      REQUIRE(fut.wait_for(5s) == std::future_status::ready);
      CHECK(fut.get() == "mqtt:async");
    }

    SUBCASE("multiple sequential calls") {
      for (int i = 0; i < 128; ++i) {
        auto resp = client.invoke("r" + std::to_string(i), 10s);
        REQUIRE(resp.has_value());
        CHECK(*resp == "mqtt:r" + std::to_string(i));
      }
    }
  }

  TEST_CASE("recreated clients use distinct first request identifiers") {
    MQTT_REQUIRE_BROKER();
    const MqttTransport transport("mqtt/mth/recreated", "req");
    Server<int, uint64_t> server(transport);
    REQUIRE(server.listen_for_reply([&server](uint64_t req_id, const int&) { server.reply(req_id, req_id); }));

    std::array<uint64_t, 2> ids{};
    for (auto& id : ids) {
      Client<int, uint64_t> client(transport);
      REQUIRE(client.wait_for_connected(1s));
      const auto reply = client.invoke(1, 3s);
      REQUIRE(reply.has_value());
      id = *reply;
    }

    CHECK_NE(ids[0], ids[1]);
  }

  TEST_CASE("deferred reply is delivered via async invoke") {
    MESSAGE("[mqtt-method] deferred reply is delivered via async invoke");

    MQTT_REQUIRE_BROKER();

    std::atomic<uint64_t> saved_id{0};
    std::atomic<bool> req_received{false};

    Server<std::string, std::string> server(MqttTransport("mqtt/mth/async_reply1", "req"));
    server.listen_for_reply([&](uint64_t req_id, const std::string& req) {
      (void)req;

      saved_id.store(req_id, std::memory_order_release);
      req_received.store(true, std::memory_order_release);
    });

    Client<std::string, std::string> client("mqtt://mqtt/mth/async_reply1?event=req");
    CHECK(client.wait_for_connected(1s));

    auto fut = client.async_invoke("defer");

    REQUIRE(common_test::wait_until([&req_received] { return req_received.load(std::memory_order_acquire); }, 3s));
    CHECK(server.reply(saved_id.load(), std::string("deferred_mqtt")));

    REQUIRE(fut.wait_for(5s) == std::future_status::ready);
    CHECK(fut.get() == "deferred_mqtt");
  }

  TEST_CASE("async callback receives the response") {
    MESSAGE("[mqtt-method] async callback receives the response");

    MQTT_REQUIRE_BROKER();

    Server<std::string, std::string> server(MqttTransport("mqtt/mth/cb1", "req"));
    server.listen([](const std::string& req, std::string& resp) {
      (void)req;

      resp = "mqtt_cb";
    });

    Client<std::string, std::string> client("mqtt://mqtt/mth/cb1?event=req");
    CHECK(client.wait_for_connected(1s));

    std::atomic<bool> got{false};
    std::string resp_val;

    bool ok = client.invoke("msg", [&](const std::string& resp) {
      resp_val = resp;
      got.store(true, std::memory_order_release);
    });

    CHECK(ok);

    CHECK(common_test::wait_until([&got] { return got.load(std::memory_order_acquire); }, 3s));
    CHECK(resp_val == "mqtt_cb");
  }
}

TEST_SUITE("mqtt-field") {
  TEST_CASE("suspending one getter leaves shared readers running") {
    MQTT_REQUIRE_BROKER();
    const MqttTransport transport("mqtt/fld/owner_suspend", "value");
    Getter<int> first(transport);
    Getter<int> second(transport);
    Setter<int> setter(transport);
    setter.set(1);
    REQUIRE(first.wait_for_value(3s));
    REQUIRE(second.wait_for_value(3s));
    REQUIRE(first.suspend());
    CHECK(first.is_suspend());
    setter.set(2);
    REQUIRE(common_test::wait_until([&] { return second.get() == std::optional<int>(2); }, 3s));
    CHECK(first.get() == std::optional<int>(1));
    REQUIRE(first.resume());
    CHECK_FALSE(first.is_suspend());
    setter.set(3);
    REQUIRE(common_test::wait_until([&] { return first.get() == std::optional<int>(3); }, 3s));
  }

  TEST_CASE("setter and getter exchange values") {
    MESSAGE("[mqtt-field] setter and getter exchange values");

    MQTT_REQUIRE_BROKER();

    SUBCASE("polling get") {
      Setter<Bytes> setter(MqttTransport("mqtt/fld/poll1", "val"));
      Getter<Bytes> getter("mqtt://mqtt/fld/poll1?event=val");

      setter.set(Bytes{0xAA, 0xBB, 0xCC});
      std::this_thread::sleep_for(100ms);

      auto v = getter.get();
      REQUIRE(v.has_value());
      REQUIRE(v->size() == 3u);
      CHECK((*v)[0] == 0xAA);
      CHECK((*v)[2] == 0xCC);
    }

    SUBCASE("wait for value") {
      Setter<Bytes> setter(MqttTransport("mqtt/fld/wait1", "val"));
      Getter<Bytes> getter("mqtt://mqtt/fld/wait1?event=val");

      std::thread writer([&] {
        std::this_thread::sleep_for(50ms);
        setter.set(Bytes{0x12, 0x34});
      });

      CHECK(getter.wait_for_value(1s));
      auto v = getter.get();
      REQUIRE(v.has_value());
      CHECK((*v)[0] == 0x12);

      writer.join();
    }

    SUBCASE("listen callback is invoked on set") {
      std::atomic<bool> notified{false};

      Setter<Bytes> setter(MqttTransport("mqtt/fld/cb1", "val"));
      Getter<Bytes> getter("mqtt://mqtt/fld/cb1?event=val");

      getter.listen([&](const Bytes& val) {
        (void)val;

        notified.store(true, std::memory_order_release);
      });

      std::this_thread::sleep_for(50ms);
      setter.set(Bytes{0x5A});

      CHECK(common_test::wait_until([&notified] { return notified.load(std::memory_order_acquire); }, 3s));
    }

    SUBCASE("change reporting suppresses duplicate values") {
      std::atomic<int> cb_count{0};

      Setter<Bytes> setter(MqttTransport("mqtt/fld/cr1", "val"));
      Getter<Bytes> getter("mqtt://mqtt/fld/cr1?event=val");

      getter.set_change_reporting(true);
      getter.listen([&](const Bytes& v) {
        (void)v;

        cb_count.fetch_add(1, std::memory_order_relaxed);
      });

      std::this_thread::sleep_for(50ms);

      setter.set(Bytes{0x77});
      std::this_thread::sleep_for(50ms);
      setter.set(Bytes{0x77});
      std::this_thread::sleep_for(50ms);

      CHECK(cb_count.load() <= 1);
    }
  }
}

TEST_SUITE("mqtt-qos") {
  TEST_CASE("latency and loss tracking can be enabled and disabled") {
    MESSAGE("[mqtt-qos] latency and loss tracking can be enabled and disabled");

    MQTT_REQUIRE_BROKER();

    Publisher<int> pub(MqttTransport("mqtt/lat/sub1", "data"));
    Subscriber<int> sub("mqtt://mqtt/lat/sub1?event=data");

    sub.set_latency_and_lost_enabled(true);
    Subscriber<int> peer(sub.get_url());
    REQUIRE(peer.get_abstract_node() == sub.get_abstract_node());
    CHECK(sub.is_latency_and_lost_enabled());
    CHECK_FALSE(peer.is_latency_and_lost_enabled());
    peer.set_latency_and_lost_enabled(true);
    peer.set_latency_and_lost_enabled(false);
    Getter<int> getter(sub.get_url());
    REQUIRE(getter.get_abstract_node() == sub.get_abstract_node());
    getter.set_latency_and_lost_enabled(true);
    REQUIRE(getter.deinit());
    getter.set_latency_and_lost_enabled(false);
    REQUIRE(getter.init());
    CHECK(sub.is_latency_and_lost_enabled());

    std::atomic<int> count{0};
    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub.wait_for_subscribers(1s));

    for (int i = 0; i < 10; ++i) {
      pub.publish(i);
      std::this_thread::sleep_for(10ms);
    }

    std::this_thread::sleep_for(100ms);

    CHECK(count.load() > 0);
    CHECK(sub.get_latency() >= 0);
    const auto lost = sub.get_lost();
    CHECK(lost.total > 0U);
    CHECK(peer.get_latency() == 0);
    CHECK(peer.get_lost().total == 0U);
    CHECK(getter.get_latency() == 0);
    CHECK(getter.get_lost().total == 0U);
    CHECK(lost.total >= lost.lost);

    sub.set_latency_and_lost_enabled(false);
    CHECK(!sub.is_latency_and_lost_enabled());
  }
}

TEST_SUITE("mqtt-pubsub") {
  TEST_CASE("dynamic data payload is delivered correctly") {
    MESSAGE("[mqtt-pubsub] dynamic data payload is delivered correctly");

    MQTT_REQUIRE_BROKER();

    std::atomic<bool> received{false};
    DynamicData captured;

    Publisher<DynamicData> pub(MqttTransport("mqtt/dyn/int1", "data"));
    Subscriber<DynamicData> sub("mqtt://mqtt/dyn/int1?event=data");

    sub.listen([&](const DynamicData& d) {
      captured = d;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    DynamicData d;
    d.load("int", 321);
    CHECK(pub.publish(d));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
    CHECK(captured.as<int>() == 321);
  }

  TEST_CASE("each node has a distinct abstract node pointer") {
    MESSAGE("[mqtt-pubsub] each node has a distinct abstract node pointer");

    MQTT_REQUIRE_BROKER();

    Publisher<int> pub1(MqttTransport("mqtt/id/p1", "data"));
    Publisher<int> pub2(MqttTransport("mqtt/id/p2", "data"));
    Subscriber<int> sub("mqtt://mqtt/id/p1?event=data");

    CHECK(pub1.get_abstract_node() != nullptr);
    CHECK(pub2.get_abstract_node() != nullptr);
    CHECK(pub1.get_abstract_node() != pub2.get_abstract_node());
    CHECK(pub1.get_abstract_node() != sub.get_abstract_node());
  }
}

TEST_SUITE("mqtt-pubsub") {
  TEST_CASE("concurrent 4 publishers 4 subscribers deliver all messages") {
    MESSAGE("[mqtt-pubsub] concurrent 4 publishers 4 subscribers deliver all messages");

    MQTT_REQUIRE_BROKER();

    static constexpr int kPubs = 4;
    static constexpr int kSubs = 4;
    static constexpr int kMsgsPerPub = 10;

    std::vector<std::atomic<int>> counts(kSubs);

    for (auto& c : counts) {
      c.store(0, std::memory_order_relaxed);
    }

    std::vector<std::unique_ptr<Publisher<int>>> pubs;
    pubs.reserve(kPubs);

    for (int p = 0; p < kPubs; ++p) {
      pubs.emplace_back(std::make_unique<Publisher<int>>(MqttTransport("mqtt/cc/4x4/pub" + std::to_string(p), "data")));
    }

    std::vector<std::unique_ptr<Subscriber<int>>> subs;
    subs.reserve(kSubs * kPubs);

    for (int p = 0; p < kPubs; ++p) {
      for (int s = 0; s < kSubs; ++s) {
        subs.emplace_back(
            std::make_unique<Subscriber<int>>("mqtt://mqtt/cc/4x4/pub" + std::to_string(p) + "?event=data"));
        subs.back()->listen([&counts, s](const int& v) {
          (void)v;

          counts[s].fetch_add(1, std::memory_order_relaxed);
        });
      }
    }

    for (auto& pub : pubs) {
      CHECK(pub->wait_for_subscribers(1s));
    }

    std::vector<std::thread> writers;
    writers.reserve(kPubs);

    for (int p = 0; p < kPubs; ++p) {
      writers.emplace_back([&pubs, p]() {
        for (int i = 0; i < kMsgsPerPub; ++i) {
          pubs[p]->publish(i);
          std::this_thread::sleep_for(20ms);
        }
      });
    }

    for (auto& w : writers) {
      w.join();
    }

    std::this_thread::sleep_for(300ms);

    for (int s = 0; s < kSubs; ++s) {
      CHECK(counts[s].load() >= kPubs * kMsgsPerPub);
    }
  }

  TEST_CASE("subscriber created before publisher receives messages") {
    MESSAGE("[mqtt-pubsub] subscriber created before publisher receives messages");

    MQTT_REQUIRE_BROKER();

    std::atomic<int> count{0};
    Subscriber<int> sub("mqtt://mqtt/lc/sub_before_pub1?event=data");
    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    std::this_thread::sleep_for(100ms);

    Publisher<int> pub(MqttTransport("mqtt/lc/sub_before_pub1", "data"));
    CHECK(pub.wait_for_subscribers(1s));

    for (int i = 0; i < 5; ++i) {
      pub.publish(i);
      std::this_thread::sleep_for(30ms);
    }

    std::this_thread::sleep_for(200ms);

    CHECK(count.load() >= 5);
  }

  TEST_CASE("publisher destroyed mid flight does not crash subscriber") {
    MESSAGE("[mqtt-pubsub] publisher destroyed mid flight does not crash subscriber");

    MQTT_REQUIRE_BROKER();

    std::atomic<int> count{0};
    Subscriber<int> sub("mqtt://mqtt/lc/pub_destroy1?event=data");
    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    {
      Publisher<int> pub(MqttTransport("mqtt/lc/pub_destroy1", "data"));
      CHECK(pub.wait_for_subscribers(1s));

      for (int i = 0; i < 3; ++i) {
        pub.publish(i);
        std::this_thread::sleep_for(30ms);
      }
    }

    std::this_thread::sleep_for(200ms);

    CHECK(count.load() >= 3);
  }

  TEST_CASE("large payload round trips correctly") {
    MESSAGE("[mqtt-pubsub] large payload round trips correctly");

    MQTT_REQUIRE_BROKER();

    static constexpr size_t k1KB = 1024;
    static constexpr size_t k64KB = 64 * 1024;

    const std::string pid_suffix = Utils::get_pid_str();
    size_t payload_size = 0;
    std::string topic;

    SUBCASE("1 KB") {
      payload_size = k1KB;
      topic = "mqtt/large/rtt1_1k_" + pid_suffix;
    }
    SUBCASE("64 KB") {
      payload_size = k64KB;
      topic = "mqtt/large/rtt1_64k_" + pid_suffix;
    }

    std::atomic<bool> sync_done{false};
    std::atomic<bool> first_loop_done{false};
    std::atomic<bool> second_loop_done{false};
    std::promise<uintptr_t> sync_address;
    std::promise<uintptr_t> first_loop_address;
    std::promise<uintptr_t> second_loop_address;
    auto sync_result = sync_address.get_future();
    auto first_loop_result = first_loop_address.get_future();
    auto second_loop_result = second_loop_address.get_future();
    Bytes captured;
    MessageLoop first_loop;
    MessageLoop second_loop;
    REQUIRE(first_loop.async_run());
    REQUIRE(second_loop.async_run());

    const MqttTransport transport(topic, "data");
    Publisher<Bytes> pub(transport);
    Subscriber<Bytes> sub(transport);
    Subscriber<Bytes> first_attached(transport);
    Subscriber<Bytes> second_attached(transport);

    REQUIRE(sub.listen([&](const Bytes& data) {
      if (!sync_done.exchange(true, std::memory_order_relaxed)) {
        sync_address.set_value(reinterpret_cast<uintptr_t>(data.data()));
      }
    }));
    REQUIRE(first_attached.attach(&first_loop));
    REQUIRE(first_attached.listen([&](const Bytes& data) {
      if (!first_loop_done.exchange(true, std::memory_order_relaxed)) {
        captured = data;
        first_loop_address.set_value(reinterpret_cast<uintptr_t>(data.data()));
      }
    }));
    REQUIRE(second_attached.attach(&second_loop));
    REQUIRE(second_attached.listen([&](const Bytes& data) {
      if (!second_loop_done.exchange(true, std::memory_order_relaxed)) {
        second_loop_address.set_value(reinterpret_cast<uintptr_t>(data.data()));
      }
    }));

    CHECK(pub.wait_for_subscribers(1s));

    std::vector<uint8_t> raw(payload_size);

    for (size_t i = 0; i < payload_size; ++i) {
      raw[i] = static_cast<uint8_t>((i * 131U + 0xE7U) & 0xFFU);
    }

    Bytes payload = Bytes::deep_copy(raw.data(), raw.size());
    CHECK(pub.publish(payload));

    REQUIRE(sync_result.wait_for(5s) == std::future_status::ready);
    REQUIRE(first_loop_result.wait_for(5s) == std::future_status::ready);
    REQUIRE(second_loop_result.wait_for(5s) == std::future_status::ready);
    const uintptr_t sync_addr = sync_result.get();
    CHECK(sync_addr != 0U);
    CHECK(sync_addr == first_loop_result.get());
    CHECK(sync_addr == second_loop_result.get());
    CHECK(captured == payload);
  }

  TEST_CASE("independent subscribers share retained packet across sbo and heap payloads") {
    MESSAGE("[mqtt-pubsub] independent subscribers share retained packet across sbo and heap payloads");

    MQTT_REQUIRE_BROKER();

    const std::string pid_suffix = Utils::get_pid_str();
    size_t payload_size = 0;
    std::string suffix;

    SUBCASE("0 B") {
      payload_size = 0U;
      suffix = "0b";
    }
    SUBCASE("64 B SBO boundary") {
      payload_size = 64U;
      suffix = "64b";
    }
    SUBCASE("65 B heap boundary") {
      payload_size = 65U;
      suffix = "65b";
    }
    SUBCASE("64 KB") {
      payload_size = 64U * 1024U;
      suffix = "64k";
    }

    const std::string topic = "mqtt/retain/shared_" + suffix + "_" + pid_suffix;

    std::atomic<bool> first_done{false};
    std::atomic<bool> second_sync_done{false};
    std::atomic<bool> second_loop_done{false};
    std::promise<uintptr_t> first_address;
    std::promise<uintptr_t> second_sync_address;
    std::promise<uintptr_t> second_loop_address;
    auto first_result = first_address.get_future();
    auto second_sync_result = second_sync_address.get_future();
    auto second_loop_result = second_loop_address.get_future();
    Bytes first_captured;
    Bytes second_sync_captured;
    Bytes second_loop_captured;

    MessageLoop first_loop;
    MessageLoop second_loop;
    REQUIRE(first_loop.async_run());
    REQUIRE(second_loop.async_run());

    const MqttTransport qos1_transport(topic, "data", 0, 1);
    const MqttTransport qos2_transport(topic, "data", 0, 2);
    Publisher<Bytes> pub(qos1_transport);
    Subscriber<Bytes> first_attached(qos1_transport);
    Subscriber<Bytes> second_sync(qos2_transport);
    Subscriber<Bytes> second_attached(qos2_transport);
    REQUIRE(first_attached.get_abstract_node() != second_attached.get_abstract_node());

    REQUIRE(first_attached.attach(&first_loop));
    REQUIRE(first_attached.listen([&](const Bytes& data) {
      if (!first_done.exchange(true, std::memory_order_relaxed)) {
        first_captured = data;
        first_address.set_value(reinterpret_cast<uintptr_t>(data.data()));
      }
    }));
    REQUIRE(second_sync.listen([&](const Bytes& data) {
      if (!second_sync_done.exchange(true, std::memory_order_relaxed)) {
        second_sync_captured = data;
        second_sync_address.set_value(reinterpret_cast<uintptr_t>(data.data()));
      }
    }));
    REQUIRE(second_attached.attach(&second_loop));
    REQUIRE(second_attached.listen([&](const Bytes& data) {
      if (!second_loop_done.exchange(true, std::memory_order_relaxed)) {
        second_loop_captured = data;
        second_loop_address.set_value(reinterpret_cast<uintptr_t>(data.data()));
      }
    }));

    CHECK(pub.wait_for_subscribers(1s));

    Bytes payload;

    if (payload_size > 0U) {
      std::vector<uint8_t> raw(payload_size);

      for (size_t i = 0; i < payload_size; ++i) {
        raw[i] = static_cast<uint8_t>((i * 73U + 0x3DU) & 0xFFU);
      }

      payload = Bytes::deep_copy(raw.data(), raw.size());
    }

    CHECK(pub.publish(payload));

    REQUIRE(first_result.wait_for(5s) == std::future_status::ready);
    REQUIRE(second_sync_result.wait_for(5s) == std::future_status::ready);
    REQUIRE(second_loop_result.wait_for(5s) == std::future_status::ready);

    const uintptr_t first_addr = first_result.get();
    const uintptr_t second_sync_addr = second_sync_result.get();
    const uintptr_t second_loop_addr = second_loop_result.get();

    if (payload_size == 0U) {
      CHECK(first_addr == 0U);
      CHECK(second_sync_addr == 0U);
      CHECK(second_loop_addr == 0U);
    } else {
      CHECK(first_addr != 0U);
      CHECK(first_addr == second_loop_addr);

      if (payload_size > 64U) {
        CHECK(first_addr == second_sync_addr);
      }
    }

    CHECK(first_captured == payload);
    CHECK(second_sync_captured == payload);
    CHECK(second_loop_captured == payload);
  }

  TEST_CASE("retained publish delivers cached message to late subscriber with session options") {
    MESSAGE("[mqtt-pubsub] retained publish delivers cached message to late subscriber with session options");

    MQTT_REQUIRE_BROKER();

    const std::string run_id = Utils::get_pid_str() + "_" + Uuid::generate_random().to_compact_string().substr(0, 8);
    const std::string topic = "mqtt/retained/late_" + run_id;
    const std::string will_topic = "mqtt/retained/will_" + run_id;

    Publisher<Bytes> pub(MqttTransport(topic, "data", 0, 1), InitType::kWithoutInit);
    pub.set_property("mqtt.client_id", "vlink_retained_pub_" + run_id);
    pub.set_property("mqtt.keepalive", "30");
    pub.set_property("mqtt.connect_timeout", "5");
    pub.set_property("mqtt.retained", "true");
    pub.set_property("mqtt.auto_reconnect", "true");
    pub.set_property("mqtt.reconnect_interval_ms", "50");
    pub.set_property("mqtt.reconnect_max_interval_ms", "200");
    pub.set_property("mqtt.reconnect_max_retries", "3");
    pub.set_property("mqtt.will.topic", will_topic);
    pub.set_property("mqtt.will.payload", "offline");
    pub.set_property("mqtt.will.qos", "1");
    pub.set_property("mqtt.will.retained", "false");
    REQUIRE(pub.init());
    REQUIRE(pub.wait_for_subscribers(1s));

    const Bytes payload = Bytes::from_string("retained_payload_" + run_id);
    REQUIRE(pub.publish(payload));

    struct RetainedClearGuard final {
      std::string clear_topic;
      ~RetainedClearGuard() {
        Publisher<Bytes> clear_pub("mqtt://" + clear_topic + "?domain=0&qos=1#raw", InitType::kWithoutInit);
        clear_pub.set_property("mqtt.retained", "true");
        if (clear_pub.init()) {
          (void)clear_pub.publish(Bytes{}, true);
        }
      }
    } clear_guard{topic};

    std::atomic<bool> received{false};
    std::promise<Bytes> retained_promise;
    auto retained_future = retained_promise.get_future();

    Subscriber<Bytes> late_sub(MqttTransport(topic, "data", 0, 1));
    REQUIRE(late_sub.listen([&](const Bytes& data) {
      if (!received.exchange(true, std::memory_order_relaxed)) {
        retained_promise.set_value(data);
      }
    }));

    REQUIRE(retained_future.wait_for(5s) == std::future_status::ready);
    CHECK(retained_future.get() == payload);
  }

  TEST_CASE("raw fragment bypasses mqtt header for pubsub and field") {
    MESSAGE("[mqtt-pubsub] raw fragment bypasses mqtt header for pubsub and field");

    MQTT_REQUIRE_BROKER();

    const std::string run_id = Utils::get_pid_str() + "_" + Uuid::generate_random().to_compact_string().substr(0, 8);
    const std::string topic = "mqtt/raw/payload_" + run_id;
    const std::string field_topic = "mqtt/raw/field_" + run_id;

    MessageLoop loop;
    MessageLoop loop2;
    REQUIRE(loop.async_run());
    REQUIRE(loop2.async_run());

    std::atomic<bool> sync_done{false};
    std::atomic<bool> loop_done{false};
    std::atomic<bool> loop2_done{false};
    std::promise<Bytes> sync_promise;
    std::promise<Bytes> loop_promise;
    std::promise<Bytes> loop2_promise;
    std::promise<uintptr_t> sync_ptr_promise;
    std::promise<uintptr_t> loop_ptr_promise;
    std::promise<uintptr_t> loop2_ptr_promise;
    std::promise<bool> loop_barrier_promise;
    std::promise<bool> loop2_barrier_promise;
    std::promise<void> both_entered_promise;
    std::shared_future<void> both_entered = both_entered_promise.get_future().share();
    std::atomic<int> in_flight{0};
    auto sync_future = sync_promise.get_future();
    auto loop_future = loop_promise.get_future();
    auto loop2_future = loop2_promise.get_future();
    auto sync_ptr_future = sync_ptr_promise.get_future();
    auto loop_ptr_future = loop_ptr_promise.get_future();
    auto loop2_ptr_future = loop2_ptr_promise.get_future();
    auto loop_barrier_future = loop_barrier_promise.get_future();
    auto loop2_barrier_future = loop2_barrier_promise.get_future();

    Subscriber<Bytes> sync_sub("mqtt://" + topic + "?domain=0&qos=1#raw");
    REQUIRE(sync_sub.listen([&](const Bytes& data) {
      if (!sync_done.exchange(true, std::memory_order_relaxed)) {
        sync_ptr_promise.set_value(reinterpret_cast<uintptr_t>(data.data()));
        sync_promise.set_value(data);
      }
    }));

    Subscriber<Bytes> loop_sub("mqtt://" + topic + "?domain=0&qos=1#raw");
    REQUIRE(loop_sub.attach(&loop));
    REQUIRE(loop_sub.listen([&](const Bytes& data) {
      if (!loop_done.exchange(true, std::memory_order_relaxed)) {
        const uintptr_t addr = reinterpret_cast<uintptr_t>(data.data());
        if (in_flight.fetch_add(1, std::memory_order_acq_rel) == 1) {
          both_entered_promise.set_value();
        }
        loop_barrier_promise.set_value(both_entered.wait_for(3s) == std::future_status::ready);
        loop_ptr_promise.set_value(addr);
        loop_promise.set_value(data);
      }
    }));

    Subscriber<Bytes> loop2_sub("mqtt://" + topic + "?domain=0&qos=0#raw");
    REQUIRE(loop2_sub.attach(&loop2));
    REQUIRE(loop2_sub.listen([&](const Bytes& data) {
      if (!loop2_done.exchange(true, std::memory_order_relaxed)) {
        const uintptr_t addr = reinterpret_cast<uintptr_t>(data.data());
        if (in_flight.fetch_add(1, std::memory_order_acq_rel) == 1) {
          both_entered_promise.set_value();
        }
        loop2_barrier_promise.set_value(both_entered.wait_for(3s) == std::future_status::ready);
        loop2_ptr_promise.set_value(addr);
        loop2_promise.set_value(data);
      }
    }));

    CHECK_NE(loop_sub.get_abstract_node(), loop2_sub.get_abstract_node());

    Publisher<Bytes> raw_pub("mqtt://" + topic + "?domain=0&qos=1#raw");
    REQUIRE(raw_pub.wait_for_subscribers(2s));

    std::vector<uint8_t> raw_buf(64U * 1024U);
    for (size_t i = 0; i < raw_buf.size(); ++i) {
      raw_buf[i] = static_cast<uint8_t>((i * 17U + 5U) & 0xFFU);
    }
    const Bytes expected = Bytes::deep_copy(raw_buf.data(), raw_buf.size());
    REQUIRE(raw_pub.publish(expected, true));

    REQUIRE(sync_future.wait_for(5s) == std::future_status::ready);
    REQUIRE(loop_future.wait_for(5s) == std::future_status::ready);
    REQUIRE(loop2_future.wait_for(5s) == std::future_status::ready);
    CHECK(loop_barrier_future.get());
    CHECK(loop2_barrier_future.get());
    CHECK(sync_future.get() == expected);
    CHECK(loop_future.get() == expected);
    CHECK(loop2_future.get() == expected);
    const uintptr_t sync_addr = sync_ptr_future.get();
    const uintptr_t loop_addr = loop_ptr_future.get();
    const uintptr_t loop2_addr = loop2_ptr_future.get();
    CHECK(sync_addr != 0U);
    CHECK(sync_addr == loop_addr);
    CHECK(loop_addr == loop2_addr);

    std::atomic<bool> empty_done{false};
    std::promise<size_t> empty_promise;
    auto empty_future = empty_promise.get_future();
    Subscriber<Bytes> empty_sub("mqtt://" + topic + "_empty#raw");
    REQUIRE(empty_sub.listen([&](const Bytes& data) {
      if (!empty_done.exchange(true, std::memory_order_relaxed)) {
        empty_promise.set_value(data.size());
      }
    }));
    Publisher<Bytes> empty_pub("mqtt://" + topic + "_empty#raw");
    REQUIRE(empty_pub.wait_for_subscribers(2s));
    REQUIRE(empty_pub.publish(Bytes{}, true));
    REQUIRE(empty_future.wait_for(5s) == std::future_status::ready);
    CHECK_EQ(empty_future.get(), 0U);

    std::atomic<bool> wire_done{false};
    std::promise<Bytes> wire_promise;
    auto wire_future = wire_promise.get_future();
    Subscriber<Bytes> raw_wire_sub("mqtt://" + topic + "_wire?domain=0&qos=1#raw");
    REQUIRE(raw_wire_sub.listen([&](const Bytes& data) {
      if (!wire_done.exchange(true, std::memory_order_relaxed)) {
        wire_promise.set_value(data);
      }
    }));
    Publisher<Bytes> normal_wire_pub("mqtt://" + topic + "_wire?domain=0&qos=1&event=data");
    REQUIRE(normal_wire_pub.wait_for_subscribers(2s));
    const Bytes wire_payload = Bytes::from_string("vlink_wire");
    REQUIRE(normal_wire_pub.publish(wire_payload, true));
    REQUIRE(wire_future.wait_for(5s) == std::future_status::ready);
    const Bytes raw_wire_bytes = wire_future.get();
    REQUIRE_EQ(raw_wire_bytes.size(), 32U + wire_payload.size());
    uint64_t channel = 0;

    for (size_t i = 16; i < 24; ++i) {
      channel = (channel << 8U) | raw_wire_bytes[i];
    }

    CHECK_EQ(channel, Helpers::get_hash_code("data"));
    CHECK(std::memcmp(raw_wire_bytes.data() + 32U, wire_payload.data(), wire_payload.size()) == 0);

    std::atomic<bool> dom_done{false};
    std::promise<std::string> dom_promise;
    auto dom_future = dom_promise.get_future();
    Subscriber<std::string> raw_dom_sub("mqtt://" + topic + "_dom?domain=0&qos=1#raw");
    REQUIRE(raw_dom_sub.listen([&](const std::string& val) {
      if (!dom_done.exchange(true, std::memory_order_relaxed)) {
        dom_promise.set_value(val);
      }
    }));
    Publisher<std::string> raw_dom_pub("mqtt://" + topic + "_dom?domain=1&qos=1#raw");
    REQUIRE(raw_dom_pub.wait_for_subscribers(2s));
    REQUIRE(raw_dom_pub.publish("domain_independent_raw", true));
    REQUIRE(dom_future.wait_for(5s) == std::future_status::ready);
    CHECK_EQ(dom_future.get(), "domain_independent_raw");

    Setter<std::string> raw_setter("mqtt://" + field_topic + "?domain=0&qos=1#raw");
    Getter<std::string> raw_getter("mqtt://" + field_topic + "?domain=0&qos=1#raw");
    raw_setter.set("{\"temp\":25.6}");
    REQUIRE(raw_getter.wait_for_value(3s));
    const auto field_opt = raw_getter.get();
    REQUIRE(field_opt.has_value());
    CHECK_EQ(*field_opt, "{\"temp\":25.6}");

    const std::string raw_rpc_topic = "mqtt/raw/rpc_" + run_id;
    Server<std::string, std::string> raw_rpc_server("mqtt://" + raw_rpc_topic + "?domain=0&qos=1#raw");
    REQUIRE(raw_rpc_server.listen([](const std::string& req, std::string& resp) { resp = req + "_rpc"; }));
    Client<std::string, std::string> raw_rpc_client("mqtt://" + raw_rpc_topic + "?domain=0&qos=1#raw");
    REQUIRE(raw_rpc_client.wait_for_connected(3s));
    std::string rpc_out;
    REQUIRE(raw_rpc_client.invoke("hi", rpc_out, 5s));
    CHECK_EQ(rpc_out, "hi_rpc");
  }

  TEST_CASE("current_message_info exposes matched topic and native flags across sync, loop, retained and rpc") {
    MESSAGE(
        "[mqtt-pubsub] current_message_info exposes matched topic and native flags across sync, loop, retained and "
        "rpc");

    MQTT_REQUIRE_BROKER();

    CHECK(MqttTransport::current_message_info() == nullptr);

    const std::string run_id = Utils::get_pid_str() + "_" + Uuid::generate_random().to_compact_string().substr(0, 8);
    const std::string wildcard_filter = "mqtt/meta/" + run_id + "/+/temp";
    const std::string concrete_topic = "mqtt/meta/" + run_id + "/dev42/temp";

    struct CapturedMeta {
      bool present{false};
      std::string topic;
      int32_t qos{-1};
      bool retained{false};
      bool dup{true};
    };

    MessageLoop loop;
    REQUIRE(loop.async_run());

    std::atomic<bool> sync_done{false};
    std::atomic<bool> loop_done{false};
    std::promise<CapturedMeta> sync_promise;
    std::promise<CapturedMeta> loop_promise;
    auto sync_future = sync_promise.get_future();
    auto loop_future = loop_promise.get_future();

    auto capture_meta = []() {
      CapturedMeta meta;

      if (const auto* info = MqttTransport::current_message_info()) {
        meta.present = true;
        meta.topic = std::string(info->topic);
        meta.qos = info->qos;
        meta.retained = info->retained;
        meta.dup = info->dup;
      }

      return meta;
    };

    Subscriber<std::string> sync_sub("mqtt://" + wildcard_filter + "?domain=0&qos=1#raw");
    REQUIRE(sync_sub.listen([&](const std::string& payload) {
      if (payload == "25.6" && !sync_done.exchange(true, std::memory_order_relaxed)) {
        sync_promise.set_value(capture_meta());
      }
    }));

    Subscriber<std::string> loop_sub("mqtt://" + wildcard_filter + "?domain=0&qos=1#raw");
    REQUIRE(loop_sub.attach(&loop));
    REQUIRE(loop_sub.listen([&](const std::string& payload) {
      if (payload == "25.6" && !loop_done.exchange(true, std::memory_order_relaxed)) {
        loop_promise.set_value(capture_meta());
      }
    }));

    Publisher<std::string> pub("mqtt://" + concrete_topic + "?domain=0&qos=1#raw", InitType::kWithoutInit);
    pub.set_property("mqtt.retained", "true");
    REQUIRE(pub.init());
    REQUIRE(pub.wait_for_subscribers(2s));
    REQUIRE(pub.publish("25.6", true));

    struct MetaRetainedClearGuard final {
      std::string clear_topic;
      ~MetaRetainedClearGuard() {
        Publisher<Bytes> clear_pub("mqtt://" + clear_topic + "?domain=0&qos=1#raw", InitType::kWithoutInit);
        clear_pub.set_property("mqtt.retained", "true");
        if (clear_pub.init()) {
          (void)clear_pub.publish(Bytes{}, true);
        }
      }
    } clear_guard{concrete_topic};

    REQUIRE(sync_future.wait_for(5s) == std::future_status::ready);
    REQUIRE(loop_future.wait_for(5s) == std::future_status::ready);
    const auto sync_meta = sync_future.get();
    const auto loop_meta = loop_future.get();

    CHECK(sync_meta.present);
    CHECK_EQ(sync_meta.topic, concrete_topic);
    CHECK_EQ(sync_meta.qos, 1);
    CHECK_FALSE(sync_meta.retained);
    CHECK_FALSE(sync_meta.dup);

    CHECK(loop_meta.present);
    CHECK_EQ(loop_meta.topic, concrete_topic);
    CHECK_EQ(loop_meta.qos, 1);
    CHECK_FALSE(loop_meta.retained);
    CHECK_FALSE(loop_meta.dup);

    std::atomic<bool> retained_done{false};
    std::promise<CapturedMeta> retained_promise;
    auto retained_future = retained_promise.get_future();

    Subscriber<std::string> late_sub("mqtt://" + wildcard_filter + "?domain=0&qos=0#raw", InitType::kWithoutInit);
    late_sub.set_property("mqtt.client_id", "vlink_meta_late_" + run_id);
    REQUIRE(late_sub.init());
    REQUIRE(late_sub.listen([&](const std::string& payload) {
      if (payload == "25.6" && !retained_done.exchange(true, std::memory_order_relaxed)) {
        retained_promise.set_value(capture_meta());
      }
    }));

    REQUIRE(retained_future.wait_for(5s) == std::future_status::ready);
    const auto retained_meta = retained_future.get();
    CHECK(retained_meta.present);
    CHECK_EQ(retained_meta.topic, concrete_topic);
    CHECK_EQ(retained_meta.qos, 0);
    CHECK(retained_meta.retained);
    CHECK_FALSE(retained_meta.dup);

    const std::string getter_topic = "mqtt/meta/getter_" + run_id;
    std::atomic<bool> getter_done{false};
    std::promise<CapturedMeta> getter_promise;
    auto getter_future = getter_promise.get_future();
    Getter<std::string> meta_getter("mqtt://" + getter_topic + "?domain=0&qos=1#raw");
    REQUIRE(meta_getter.listen([&](const std::string& val) {
      if (val == "field_val" && !getter_done.exchange(true, std::memory_order_relaxed)) {
        getter_promise.set_value(capture_meta());
      }
    }));
    Setter<std::string> meta_setter("mqtt://" + getter_topic + "?domain=0&qos=1#raw");
    meta_setter.set("field_val");
    REQUIRE(getter_future.wait_for(5s) == std::future_status::ready);
    const auto getter_meta = getter_future.get();
    CHECK(getter_meta.present);
    CHECK_EQ(getter_meta.topic, getter_topic);
    CHECK_EQ(getter_meta.qos, 1);
    CHECK_FALSE(getter_meta.retained);
    CHECK_FALSE(getter_meta.dup);

    const std::string rpc_topic = "mqtt/meta/rpc_" + run_id;
    std::promise<CapturedMeta> srv_promise;
    std::promise<CapturedMeta> cli_promise;
    auto srv_future = srv_promise.get_future();
    auto cli_future = cli_promise.get_future();
    std::atomic<bool> srv_done{false};
    std::atomic<bool> cli_done{false};
    const std::string large_reply(256U, 'R');

    Server<std::string, std::string> server(MqttTransport(rpc_topic, "", 0, 1));
    REQUIRE(server.attach(&loop));
    REQUIRE(server.listen([&](const std::string& req, std::string& resp) {
      if (!srv_done.exchange(true, std::memory_order_relaxed)) {
        srv_promise.set_value(capture_meta());
      }
      resp = req + "_" + large_reply;
    }));

    Client<std::string, std::string> client(MqttTransport(rpc_topic, "", 0, 1));
    REQUIRE(client.attach(&loop));
    REQUIRE(client.wait_for_connected(3s));
    REQUIRE(client.invoke("ping", [&](const std::string& resp) {
      if (resp == ("ping_" + large_reply) && !cli_done.exchange(true, std::memory_order_relaxed)) {
        cli_promise.set_value(capture_meta());
      }
    }));

    REQUIRE(srv_future.wait_for(5s) == std::future_status::ready);
    REQUIRE(cli_future.wait_for(5s) == std::future_status::ready);
    const auto srv_meta = srv_future.get();
    const auto cli_meta = cli_future.get();

    CHECK(srv_meta.present);
    CHECK_EQ(srv_meta.topic, rpc_topic);
    CHECK_EQ(srv_meta.qos, 1);
    CHECK_FALSE(srv_meta.retained);
    CHECK_FALSE(srv_meta.dup);

    CHECK(cli_meta.present);
    CHECK_EQ(cli_meta.topic, rpc_topic + MqttTransport::kRespSuffix);
    CHECK_EQ(cli_meta.qos, 1);
    CHECK_FALSE(cli_meta.retained);
    CHECK_FALSE(cli_meta.dup);

    std::promise<bool> loop_clean_promise;
    auto loop_clean_future = loop_clean_promise.get_future();
    loop.post_task([&]() { loop_clean_promise.set_value(MqttTransport::current_message_info() == nullptr); });
    REQUIRE(loop_clean_future.wait_for(3s) == std::future_status::ready);
    CHECK(loop_clean_future.get());
    CHECK(MqttTransport::current_message_info() == nullptr);
  }

  TEST_CASE("empty bytes payload is delivered and size is zero") {
    MESSAGE("[mqtt-pubsub] empty bytes payload is delivered and size is zero");

    MQTT_REQUIRE_BROKER();

    std::atomic<bool> received{false};
    size_t captured_size = 99;

    Publisher<Bytes> pub(MqttTransport("mqtt/empty/bytes1", "data"));
    Subscriber<Bytes> sub("mqtt://mqtt/empty/bytes1?event=data");

    sub.listen([&](const Bytes& data) {
      captured_size = data.size();
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(Bytes{}, true));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
    CHECK_EQ(captured_size, 0u);
  }

  TEST_CASE("re-subscription after unlisten receives fresh messages") {
    MESSAGE("[mqtt-pubsub] re-subscription after unlisten receives fresh messages");

    MQTT_REQUIRE_BROKER();

    std::atomic<int> count{0};
    Publisher<int> pub(MqttTransport("mqtt/resub/round1", "data"));

    {
      Subscriber<int> sub1("mqtt://mqtt/resub/round1?event=data");
      sub1.listen([&](const int& v) {
        (void)v;

        count.fetch_add(1, std::memory_order_relaxed);
      });
      CHECK(pub.wait_for_subscribers(1s));
      pub.publish(1);
      std::this_thread::sleep_for(200ms);
    }

    int after_first = count.load();
    CHECK(after_first >= 1);

    Subscriber<int> sub2("mqtt://mqtt/resub/round1?event=data");
    sub2.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });
    CHECK(pub.wait_for_subscribers(1s));
    pub.publish(2);
    std::this_thread::sleep_for(200ms);

    CHECK(count.load() > after_first);
  }
}

TEST_SUITE("mqtt-qos") {
  TEST_CASE("qos level 0 best effort delivers messages") {
    MESSAGE("[mqtt-qos] qos level 0 best effort delivers messages");

    MQTT_REQUIRE_BROKER();

    std::atomic<int> count{0};
    Publisher<int> pub(MqttTransport("mqtt/qos/be1", "data", 0, 0));
    Subscriber<int> sub("mqtt://mqtt/qos/be1?event=data");
    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub.wait_for_subscribers(1s));

    for (int i = 0; i < 5; ++i) {
      pub.publish(i);
      std::this_thread::sleep_for(30ms);
    }

    std::this_thread::sleep_for(200ms);

    CHECK(count.load() >= 1);
  }

  TEST_CASE("qos level 1 at least once delivers messages") {
    MESSAGE("[mqtt-qos] qos level 1 at least once delivers messages");

    MQTT_REQUIRE_BROKER();

    std::atomic<int> count{0};
    Publisher<int> pub(MqttTransport("mqtt/qos/atleastonce1", "data", 0, 1));
    Subscriber<int> sub("mqtt://mqtt/qos/atleastonce1?event=data");
    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub.wait_for_subscribers(1s));

    for (int i = 0; i < 5; ++i) {
      pub.publish(i);
      std::this_thread::sleep_for(30ms);
    }

    std::this_thread::sleep_for(200ms);

    CHECK(count.load() >= 5);
  }

  TEST_CASE("qos level 2 exactly once delivers messages") {
    MESSAGE("[mqtt-qos] qos level 2 exactly once delivers messages");

    MQTT_REQUIRE_BROKER();

    const MqttTransport transport("mqtt/qos/exactlyonce1", "data", 0, 2);
    Publisher<int> pub(transport);
    std::vector<int> received;
    std::atomic<bool> finished{false};
    Subscriber<int> sub(transport);
    REQUIRE(sub.listen([&](const int& value) {
      received.push_back(value);

      if (value == 5) {
        finished.store(true, std::memory_order_release);
      }
    }));

    REQUIRE(pub.wait_for_subscribers(1s));

    for (int i = 0; i <= 5; ++i) {
      REQUIRE(pub.publish(i));
    }

    REQUIRE(common_test::wait_until([&] { return finished.load(std::memory_order_acquire); }, 3s));
    REQUIRE(sub.deinit());
    CHECK((received == std::vector<int>{0, 1, 2, 3, 4, 5}));
  }
}

TEST_SUITE("mqtt-method") {
  TEST_CASE("invoke times out when no server is present") {
    MESSAGE("[mqtt-method] invoke times out when no server is present");

    MQTT_REQUIRE_BROKER();

    Client<std::string, std::string> client("mqtt://mqtt/timeout/noserver1?event=req");

    std::string out;
    CHECK_FALSE(client.invoke("never", out, 300ms));
  }

  TEST_CASE("sync invoke interrupted by concurrent deinit exits safely") {
    MESSAGE("[mqtt-method] sync invoke interrupted by concurrent deinit exits safely");

    MQTT_REQUIRE_BROKER();

    const std::string topic = "mqtt/timeout/deinit_" + Utils::get_pid_str();
    const MqttTransport transport(topic, "req");
    std::atomic<bool> req_received{false};
    Server<std::string, std::string> server(transport);
    REQUIRE(server.listen_for_reply(
        [&](uint64_t, const std::string&) { req_received.store(true, std::memory_order_release); }));

    Client<std::string, std::string> client(transport);
    REQUIRE(client.wait_for_connected(2s));

    std::atomic<bool> call_result{true};
    std::thread caller([&]() {
      std::string out;
      call_result.store(client.invoke("pending", out, 5s), std::memory_order_release);
    });

    const bool arrived = common_test::wait_until([&]() { return req_received.load(std::memory_order_acquire); }, 2s);
    ElapsedTimer timer;
    timer.start();
    const bool deinited = client.deinit();
    caller.join();

    CHECK(arrived);
    CHECK(deinited);
    CHECK_FALSE(call_result.load(std::memory_order_acquire));
    CHECK(timer.get() < 2000);
  }

  TEST_CASE("concurrent client invocations return correct responses") {
    MESSAGE("[mqtt-method] concurrent client invocations return correct responses");

    MQTT_REQUIRE_BROKER();

    Server<std::string, std::string> server(MqttTransport("mqtt/cc/invoke1", "req"));
    server.listen([](const std::string& req, std::string& resp) { resp = "mqtt_ack:" + req; });

    Client<std::string, std::string> client("mqtt://mqtt/cc/invoke1?event=req");
    REQUIRE(client.wait_for_connected(1s));

    static constexpr int kThreads = 2;
    static constexpr int kCallsPerThread = 5;
    std::atomic<int> ok_count{0};
    std::atomic<int> mismatch_count{0};
    std::vector<std::thread> workers;
    workers.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
      workers.emplace_back([&client, &ok_count, &mismatch_count, t]() {
        for (int i = 0; i < kCallsPerThread; ++i) {
          std::string out;
          std::string req = "t" + std::to_string(t) + "i" + std::to_string(i);

          if (client.invoke(req, out, 10s)) {
            if (out == "mqtt_ack:" + req) {
              ok_count.fetch_add(1, std::memory_order_relaxed);
            } else {
              mismatch_count.fetch_add(1, std::memory_order_relaxed);
            }
          }
        }
      });
    }

    for (auto& w : workers) {
      w.join();
    }

    CHECK(mismatch_count.load() == 0);
    CHECK(ok_count.load() >= kThreads * kCallsPerThread * 80 / 100);
  }

  TEST_CASE("server replying with empty body is handled correctly") {
    MESSAGE("[mqtt-method] server replying with empty body is handled correctly");

    MQTT_REQUIRE_BROKER();

    Server<std::string, std::string> server(MqttTransport("mqtt/empty/reply1", "req"));
    server.listen([](const std::string& req, std::string& resp) {
      (void)req;

      resp.clear();
    });

    Client<std::string, std::string> client("mqtt://mqtt/empty/reply1?event=req");
    REQUIRE(client.wait_for_connected(1s));

    std::string out;
    CHECK(client.invoke("any", out, 5s));
    CHECK(out.empty());
  }

  TEST_CASE("large payload async invoke preserves server and client loops") {
    MESSAGE("[mqtt-method] large payload async invoke preserves server and client loops");

    MQTT_REQUIRE_BROKER();

    const std::string pid_suffix = Utils::get_pid_str();
    size_t payload_size = 0;
    std::string suffix;

    SUBCASE("0 B") {
      payload_size = 0U;
      suffix = "0b";
    }
    SUBCASE("64 B SBO") {
      payload_size = 64U;
      suffix = "64b";
    }
    SUBCASE("65 B heap") {
      payload_size = 65U;
      suffix = "65b";
    }
    SUBCASE("96 B heap") {
      payload_size = 96U;
      suffix = "96b";
    }
    SUBCASE("97 B heap") {
      payload_size = 97U;
      suffix = "97b";
    }
    SUBCASE("64 KB") {
      payload_size = 64U * 1024U;
      suffix = "64k";
    }

    std::atomic<bool> server_done{false};
    std::atomic<bool> server_on_loop{false};
    std::promise<std::thread::id> client_callback_thread;
    auto client_thread_result = client_callback_thread.get_future();
    Bytes echoed;

    MessageLoop server_loop;
    MessageLoop client_loop;
    REQUIRE(server_loop.async_run());
    REQUIRE(client_loop.async_run());

    const auto server_thread = server_loop.invoke_task([]() { return std::this_thread::get_id(); }).get();
    const auto client_thread = client_loop.invoke_task([]() { return std::this_thread::get_id(); }).get();

    const MqttTransport transport("mqtt/rpc/large_loops_" + suffix + "_" + pid_suffix, "echo");
    Server<Bytes, Bytes> server(transport);
    REQUIRE(server.attach(&server_loop));
    REQUIRE(server.listen([&](const Bytes& req, Bytes& resp) {
      if (!server_done.exchange(true, std::memory_order_relaxed)) {
        server_on_loop.store(std::this_thread::get_id() == server_thread, std::memory_order_release);
      }

      resp = req;
    }));

    Client<Bytes, Bytes> client(transport);
    REQUIRE(client.attach(&client_loop));
    REQUIRE(client.wait_for_connected(1s));

    Bytes payload;

    if (payload_size > 0U) {
      std::vector<uint8_t> raw(payload_size);

      for (size_t i = 0; i < payload_size; ++i) {
        raw[i] = static_cast<uint8_t>((i * 53U + 0x5AU) & 0xFFU);
      }

      payload = Bytes::deep_copy(raw.data(), raw.size());
    }

    REQUIRE(client.invoke(payload, [&](const Bytes& resp) {
      echoed = resp;
      client_callback_thread.set_value(std::this_thread::get_id());
    }));

    REQUIRE(client_thread_result.wait_for(5s) == std::future_status::ready);
    CHECK(server_on_loop.load(std::memory_order_acquire));
    CHECK(client_thread_result.get() == client_thread);
    CHECK(echoed == payload);
  }
}

TEST_SUITE("mqtt-field") {
  TEST_CASE("concurrent setter and getter race does not corrupt data") {
    MESSAGE("[mqtt-field] concurrent setter and getter race does not corrupt data");

    MQTT_REQUIRE_BROKER();

    Setter<int> setter(MqttTransport("mqtt/fld/race1", "val"));
    Getter<int> getter("mqtt://mqtt/fld/race1?event=val");

    std::atomic<bool> stop{false};

    std::thread writer([&] {
      for (int i = 0; !stop.load(std::memory_order_relaxed); ++i) {
        setter.set(i % 1000);
        std::this_thread::sleep_for(10ms);
      }
    });

    std::this_thread::sleep_for(300ms);
    stop.store(true, std::memory_order_relaxed);
    writer.join();

    auto v = getter.get();

    if (v.has_value()) {
      CHECK(v.value() >= 0);
      CHECK(v.value() < 1000);
    }
  }

  TEST_CASE("getter returns empty optional before first set") {
    MESSAGE("[mqtt-field] getter returns empty optional before first set");

    MQTT_REQUIRE_BROKER();

    Getter<int> getter("mqtt://mqtt/fld/noset1?event=val");

    std::this_thread::sleep_for(100ms);
    auto v = getter.get();

    CHECK_FALSE(v.has_value());
  }

  TEST_CASE("late getter receives cached value after setter set") {
    MESSAGE("[mqtt-field] late getter receives cached value after setter set");

    MQTT_REQUIRE_BROKER();

    Setter<Bytes> setter(MqttTransport("mqtt/fld/late1", "val"));
    setter.set(Bytes{0xBE, 0xEF});
    std::this_thread::sleep_for(200ms);

    Getter<Bytes> late_getter("mqtt://mqtt/fld/late1?event=val");

    if (late_getter.wait_for_value(1s)) {
      auto v = late_getter.get();
      REQUIRE(v.has_value());
      CHECK((*v)[0] == 0xBE);
    }
  }
}

#ifdef VLINK_TEST_SUPPORT_SECURITY
#include "./security_test_helpers.h"

TEST_SUITE("mqtt-security") {
  TEST_CASE("encrypted bytes payload is delivered to subscriber") {
    MESSAGE("[mqtt-security] encrypted bytes payload is delivered to subscriber");

    MQTT_REQUIRE_BROKER();

    std::atomic<bool> received{false};
    Bytes captured;

    SecurityPublisher<Bytes> pub("mqtt://mqtt/sec/enc1?event=data");

    SecuritySubscriber<Bytes> sub("mqtt://mqtt/sec/enc1?event=data");

    sub.listen([&](const Bytes& data) {
      captured = data;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    Bytes payload{0x4D, 0x51, 0x54};
    CHECK(pub.publish(payload));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
    CHECK(captured == payload);
  }

  TEST_CASE("asymmetric rsa-oaep encrypted bytes round trip via mqtt") {
    MESSAGE("[mqtt-security] asymmetric rsa-oaep encrypted bytes round trip via mqtt");

    MQTT_REQUIRE_BROKER();

    try {
      const auto kp = vlink_test_sec::generate_rsa_keypair(2048);

      if (kp.public_pem.empty()) {
        return;
      }

      std::atomic<bool> received{false};
      Bytes captured;

      Security::Config pub_cfg;
      pub_cfg.public_key_pem = kp.public_pem;

      Security::Config sub_cfg;
      sub_cfg.private_key_pem = kp.private_pem;

      SecurityPublisher<Bytes> pub("mqtt://mqtt/sec/rsa1?event=data", std::move(pub_cfg));
      SecuritySubscriber<Bytes> sub("mqtt://mqtt/sec/rsa1?event=data", std::move(sub_cfg));

      sub.listen([&](const Bytes& data) {
        captured = data;
        received.store(true, std::memory_order_release);
      });

      if (pub.wait_for_subscribers(1s)) {
        pub.publish(Bytes{0xAA, 0xBB, 0xCC});

        CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 2s));

        REQUIRE_EQ(captured.size(), 3u);
        CHECK_EQ(captured[0], 0xAAu);
        CHECK_EQ(captured[2], 0xCCu);
      }
    } catch (const std::exception&) {
      return;
    }
  }

  TEST_CASE("asymmetric mismatched private key fails to decrypt over mqtt") {
    MESSAGE("[mqtt-security] asymmetric mismatched private key fails to decrypt over mqtt");

    MQTT_REQUIRE_BROKER();

    try {
      const auto kp1 = vlink_test_sec::generate_rsa_keypair(2048);
      const auto kp2 = vlink_test_sec::generate_rsa_keypair(2048);

      if (kp1.public_pem.empty() || kp2.private_pem.empty()) {
        return;
      }

      std::atomic<bool> received{false};

      Security::Config pub_cfg;
      pub_cfg.public_key_pem = kp1.public_pem;

      Security::Config sub_cfg;
      sub_cfg.private_key_pem = kp2.private_pem;

      SecurityPublisher<Bytes> pub("mqtt://mqtt/sec/rsa_mm1?event=data", std::move(pub_cfg));
      SecuritySubscriber<Bytes> sub("mqtt://mqtt/sec/rsa_mm1?event=data", std::move(sub_cfg));

      sub.listen([&](const Bytes& data) {
        (void)data;

        received.store(true, std::memory_order_release);
      });

      if (pub.wait_for_subscribers(1s)) {
        pub.publish(Bytes{0x01, 0x02, 0x03});

        CHECK_FALSE(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 2s));
      }
    } catch (const std::exception&) {
      return;
    }
  }
}
#endif  // VLINK_TEST_SUPPORT_SECURITY

namespace {

struct MqttCustomMsg {
  int id{0};
  std::string label;

  void operator>>(vlink::Bytes& out) const {
    std::string s = std::to_string(id) + "|" + label;
    out = vlink::Bytes::deep_copy(reinterpret_cast<const uint8_t*>(s.data()), s.size());
  }

  void operator<<(const vlink::Bytes& in) {
    std::string s(reinterpret_cast<const char*>(in.data()), in.size());
    auto p = s.find('|');
    id = std::stoi(s.substr(0, p));
    label = s.substr(p + 1);
  }
};

}  // namespace

TEST_SUITE("mqtt-custom") {
  TEST_CASE("custom type round trips id and label") {
    MESSAGE("[mqtt-custom] custom type round trips id and label");

    try {
      MQTT_REQUIRE_BROKER();

      std::atomic<bool> received{false};
      MqttCustomMsg captured{};

      Publisher<MqttCustomMsg> pub(MqttTransport("mqtt/cust/basic", "data"));
      Subscriber<MqttCustomMsg> sub("mqtt://mqtt/cust/basic?event=data");

      sub.listen([&](const MqttCustomMsg& m) {
        captured = m;
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      MqttCustomMsg msg;
      msg.id = 21;
      msg.label = "mqtt_custom";
      CHECK(pub.publish(msg));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
      CHECK_EQ(captured.id, 21);
      CHECK_EQ(captured.label, "mqtt_custom");
    } catch (const std::exception&) {
      return;
    }
  }

  TEST_CASE("serializer detects custom type as kCustomType") {
    MESSAGE("[mqtt-custom] serializer detects custom type as kCustomType");

    static constexpr auto kType = Serializer::get_type_of<MqttCustomMsg>();
    CHECK_EQ(kType, Serializer::kCustomType);
  }
}

#if defined(VLINK_TEST_SUPPORT_FLATBUFFERS)

TEST_SUITE("mqtt-flatbuffers") {
  TEST_CASE("flatbuffers message round trips through mqtt transport") {
    MESSAGE("[mqtt-flatbuffers] flatbuffers message round trips through mqtt transport");

    try {
      MQTT_REQUIRE_BROKER();

      std::atomic<bool> received{false};
      uint32_t captured_type = 0;
      std::string captured_value;

      Publisher<fbs::MessageT> pub(MqttTransport("mqtt/fbs/rt", "data"));
      Subscriber<fbs::MessageT> sub("mqtt://mqtt/fbs/rt?event=data");

      sub.listen([&](const fbs::MessageT& m) {
        captured_type = m.type;
        captured_value = m.value;
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      fbs::MessageT msg;
      msg.type = 8u;
      msg.value = "mqtt_fbs_rt";
      CHECK(pub.publish(msg));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
      CHECK_EQ(captured_type, 8u);
      CHECK_EQ(captured_value, "mqtt_fbs_rt");
    } catch (const std::exception&) {
      return;
    }
  }

  TEST_CASE("multiple subscribers receive flatbuffers message via mqtt") {
    MESSAGE("[mqtt-flatbuffers] multiple subscribers receive flatbuffers message via mqtt");

    try {
      MQTT_REQUIRE_BROKER();

      std::atomic<int> count{0};

      Publisher<fbs::MessageT> pub(MqttTransport("mqtt/fbs/multi", "data"));
      Subscriber<fbs::MessageT> sub1("mqtt://mqtt/fbs/multi?event=data");
      Subscriber<fbs::MessageT> sub2("mqtt://mqtt/fbs/multi?event=data");

      auto cb = [&](const fbs::MessageT& m) {
        (void)m;

        count.fetch_add(1, std::memory_order_relaxed);
      };
      sub1.listen(cb);
      sub2.listen(cb);

      CHECK(pub.wait_for_subscribers(1s));

      fbs::MessageT msg;
      msg.type = 1u;
      msg.value = "mqtt_fbs_multi";
      pub.publish(msg);

      std::this_thread::sleep_for(300ms);
      CHECK(count.load() >= 2);
    } catch (const std::exception&) {
      return;
    }
  }
}

#endif  // VLINK_TEST_SUPPORT_FLATBUFFERS

#include "./zerocopy/raw_data.h"

TEST_SUITE("mqtt-dynamicdata") {
  TEST_CASE("type tag and string payload survive mqtt wire transport") {
    MESSAGE("[mqtt-dynamicdata] type tag and string payload survive mqtt wire transport");

    MQTT_REQUIRE_BROKER();

    try {
      std::atomic<bool> received{false};
      DynamicData captured;

      Publisher<DynamicData> pub(MqttTransport("mqtt/dyn2/str", "data"));
      Subscriber<DynamicData> sub("mqtt://mqtt/dyn2/str?event=data");

      sub.listen([&](const DynamicData& d) {
        captured = d;
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      DynamicData d;
      d.load("mqtt_str", std::string("hello_mqtt"));
      CHECK(pub.publish(d));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
      CHECK(captured.get_type() == "mqtt_str");
      CHECK(captured.as<std::string>() == "hello_mqtt");
    } catch (const std::exception&) {
      return;
    }
  }

  TEST_CASE("two subscribers each receive the dynamicdata message") {
    MESSAGE("[mqtt-dynamicdata] two subscribers each receive the dynamicdata message");

    MQTT_REQUIRE_BROKER();

    try {
      std::atomic<int> count{0};

      Publisher<DynamicData> pub(MqttTransport("mqtt/dyn2/multi", "data"));
      Subscriber<DynamicData> sub1("mqtt://mqtt/dyn2/multi?event=data");
      Subscriber<DynamicData> sub2("mqtt://mqtt/dyn2/multi?event=data");

      auto cb = [&](const DynamicData& d) {
        (void)d;

        count.fetch_add(1, std::memory_order_relaxed);
      };
      sub1.listen(cb);
      sub2.listen(cb);

      CHECK(pub.wait_for_subscribers(1s));

      DynamicData d;
      d.load("mcast", 1);
      CHECK(pub.publish(d));

      std::this_thread::sleep_for(300ms);
      CHECK(count.load() >= 2);
    } catch (const std::exception&) {
      return;
    }
  }
}

TEST_SUITE("mqtt-zerocopy") {
  TEST_CASE("rawdata round trip preserves header seq over mqtt") {
    MESSAGE("[mqtt-zerocopy] rawdata round trip preserves header seq over mqtt");

    MQTT_REQUIRE_BROKER();

    try {
      std::atomic<bool> received{false};
      zerocopy::RawData captured;

      Publisher<zerocopy::RawData> pub(MqttTransport("mqtt/zc/raw1", "data"));
      Subscriber<zerocopy::RawData> sub("mqtt://mqtt/zc/raw1?event=data");

      sub.listen([&](const zerocopy::RawData& d) {
        captured.deep_copy(d);
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      zerocopy::RawData rd;
      rd.header.seq = 5;
      rd.create(2);
      const_cast<uint8_t*>(rd.data())[0] = 0x11;
      const_cast<uint8_t*>(rd.data())[1] = 0x22;
      CHECK(pub.publish(rd));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
      REQUIRE_EQ(captured.size(), 2u);
      CHECK_EQ(captured.header.seq, 5u);
      CHECK_EQ(captured.data()[0], 0x11u);
    } catch (const std::exception&) {
      return;
    }
  }
}

#endif  // VLINK_SUPPORT_MQTT

// NOLINTEND
