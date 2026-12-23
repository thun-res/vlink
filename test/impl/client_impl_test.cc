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

#include "./impl/client_impl.h"

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <string_view>
#include <thread>

#include "../common_test.h"
#include "./base/bytes.h"
#include "./impl/types.h"

namespace {

class TestClientImpl : public ClientImpl {
 public:
  explicit TestClientImpl(InitState state = InitState::kReady) { init_state.store(state, std::memory_order_relaxed); }
  ~TestClientImpl() override = default;

  void init() override {}
  void deinit() override {}

  [[nodiscard]] bool is_connected() const override {
    connected_checks_.fetch_add(1, std::memory_order_relaxed);
    return connected_.load();
  }

  bool call(const Bytes& req_data, MsgCallback&& callback, std::chrono::milliseconds timeout) override {
    (void)req_data;
    (void)callback;
    (void)timeout;

    return false;
  }

  void set_connected(bool v) { connected_ = v; }

  int connected_checks() const { return connected_checks_.load(std::memory_order_relaxed); }

 private:
  std::atomic_bool connected_{false};
  mutable std::atomic<int> connected_checks_{0};
};

template <bool CallResultT, bool ReplyT = true>
struct ReplyTransport final : Transport {
  VLINK_ALLOW_IMPL_TYPE(kClient)

  bool is_valid() const override { return true; }

  std::unique_ptr<ClientImpl> create_client() const override {
    struct Writer final : TestClientImpl {
      Writer() : TestClientImpl(InitState::kIdle) {}

      bool call(const Bytes& request, MsgCallback&& reply, std::chrono::milliseconds) override {
        if constexpr (ReplyT) {
          reply(request);
        } else {
          pending = std::move(reply);
        }

        return CallResultT;
      }

      MsgCallback pending;
    };

    return std::make_unique<Writer>();
  }

  friend std::ostream& operator<<(std::ostream& out, const ReplyTransport&) { return out << "reply"; }
};

struct ConcurrentFailTransport final : Transport {
  VLINK_ALLOW_IMPL_TYPE(kClient)

  std::thread* worker{nullptr};

  explicit ConcurrentFailTransport(std::thread& target_worker) : worker(&target_worker) {}

  bool is_valid() const override { return true; }

  std::unique_ptr<ClientImpl> create_client() const override {
    struct Writer final : TestClientImpl {
      std::thread* worker{nullptr};

      explicit Writer(std::thread* target_worker) : TestClientImpl(InitState::kIdle), worker(target_worker) {}

      bool call(const Bytes& request, MsgCallback&& reply, std::chrono::milliseconds) override {
        auto barrier = std::make_shared<std::atomic<int>>(0);
        Bytes copy(request);

        *worker = std::thread([barrier, payload = std::move(copy), callback = std::move(reply)]() mutable {
          barrier->fetch_add(1, std::memory_order_acq_rel);

          while (barrier->load(std::memory_order_acquire) < 2) {
            std::this_thread::yield();
          }

          callback(payload);
        });

        barrier->fetch_add(1, std::memory_order_acq_rel);

        while (barrier->load(std::memory_order_acquire) < 2) {
          std::this_thread::yield();
        }

        return false;
      }
    };

    return std::make_unique<Writer>(worker);
  }

  friend std::ostream& operator<<(std::ostream& out, const ConcurrentFailTransport&) {
    return out << "concurrent_fail";
  }
};

}  // namespace

TEST_SUITE("impl-ClientImpl") {
  TEST_CASE("deinit releases pending futures before the client is destroyed") {
    Client<int, int> client(ReplyTransport<true, false>{});
    auto pending = client.async_invoke(42);
    REQUIRE(pending.wait_for(0ms) == std::future_status::timeout);
    REQUIRE(client.deinit());
    REQUIRE(pending.wait_for(0ms) == std::future_status::ready);

    try {
      pending.get();
      FAIL("expected a broken promise");
    } catch (const std::future_error& e) {
      CHECK(e.code() == std::make_error_code(std::future_errc::broken_promise));
    }

    auto inactive = client.async_invoke(42);
    REQUIRE(inactive.wait_for(0ms) == std::future_status::ready);
    CHECK_THROWS_AS(inactive.get(), Exception::RuntimeError);

    REQUIRE(client.init());
    auto next = client.async_invoke(43);
    REQUIRE(next.wait_for(0ms) == std::future_status::timeout);
    REQUIRE(client.deinit());
    CHECK(next.wait_for(0ms) == std::future_status::ready);
  }

  TEST_CASE_TEMPLATE("async_invoke keeps a reply received before the send fails", T, Bytes, int) {
    Client<T, T> client(ReplyTransport<false>{});
    const T request{42};
    auto future = client.async_invoke(request);
    REQUIRE(future.wait_for(0ms) == std::future_status::ready);
    CHECK(future.get() == request);
  }

  TEST_CASE("async_invoke safely races concurrent early reply against send failure") {
    std::thread worker;
    Client<int, int> client(ConcurrentFailTransport{worker});

    for (int i = 0; i < 32; ++i) {
      auto future = client.async_invoke(100 + i);

      if (worker.joinable()) {
        worker.join();
      }

      REQUIRE(future.wait_for(1000ms) == std::future_status::ready);

      try {
        const int value = future.get();
        CHECK_EQ(value, 100 + i);
      } catch (const Exception::RuntimeError& err) {
        CHECK_NE(std::string_view(err.what()).find("Failed to call"), std::string_view::npos);
      }
    }
  }

  TEST_CASE("async_invoke delivers a response decoder exception through its future") {
    struct Response {
      void operator<<(const Bytes&) { throw std::logic_error("invalid response"); }
      void operator>>(Bytes&) const {}
    };

    Client<Bytes, Response> client(ReplyTransport<false>{});
    auto future = client.async_invoke(Bytes{42});
    REQUIRE(future.wait_for(0ms) == std::future_status::ready);
    CHECK_THROWS_AS(future.get(), std::logic_error);
  }

  TEST_CASE("secure async_invoke distinguishes failed decryption from an empty response") {
    bool decrypt_ok = false;
    Security::Config cfg;
    cfg.encrypt_callback = [](const Bytes& in, Bytes& out) {
      out = in;
      return true;
    };
    cfg.decrypt_callback = [&](const Bytes&, Bytes&) { return decrypt_ok; };
    SecurityClient<Bytes, Bytes> client(ReplyTransport<true>{}, std::move(cfg));

    auto failed = client.async_invoke(Bytes{42});
    REQUIRE(failed.wait_for(0ms) == std::future_status::ready);
    CHECK_THROWS_AS(failed.get(), Exception::RuntimeError);

    bool called = false;
    REQUIRE(client.invoke(Bytes{42}, [&](const Bytes&) { called = true; }));
    CHECK_FALSE(called);

    decrypt_ok = true;
    auto empty = client.async_invoke(Bytes{42});
    REQUIRE(empty.wait_for(0ms) == std::future_status::ready);
    CHECK(empty.get().empty());
  }

  TEST_CASE("constructor sets kClient impl_type") {
    TestClientImpl client;
    CHECK_EQ(client.impl_type, kClient);
  }

  TEST_CASE("is_connected returns false on construction") {
    TestClientImpl client;
    CHECK(client.is_connected() == false);
  }

  TEST_CASE("is_resp_type defaults to false") {
    TestClientImpl client;
    CHECK(client.is_resp_type == false);
  }

  TEST_CASE("is_interrupted returns false on construction") {
    TestClientImpl client;
    CHECK(client.is_interrupted() == false);
  }

  TEST_CASE("detect_connected callback not called when not connected") {
    TestClientImpl client;
    bool called = false;
    client.detect_connected([&](bool) { called = true; });
    CHECK(called == false);
  }

  TEST_CASE("an idle client ignores cached connections and late updates") {
    TestClientImpl client;
    client.set_connected(true);
    client.update_connected();

    client.init_state.store(NodeImpl::InitState::kIdle, std::memory_order_release);
    int calls = 0;
    client.detect_connected([&](bool) { ++calls; });
    client.reset_connected();
    client.update_connected();
    CHECK_EQ(calls, 0);

    client.init_state.store(NodeImpl::InitState::kReady, std::memory_order_release);
    client.update_connected();
    CHECK_EQ(calls, 1);
  }

  TEST_CASE("detect_connected callback fires immediately when already connected") {
    TestClientImpl client;
    client.set_connected(true);
    client.update_connected();

    bool called = false;
    bool received = false;
    client.detect_connected([&](bool v) {
      called = true;
      received = v;
    });

    CHECK(called == true);
    CHECK(received == true);
  }

  TEST_CASE("detect_connected keeps the active callback alive while replacing it") {
    TestClientImpl client;
    int old_count = 0;
    int new_count = 0;
    client.detect_connected([&client, &old_count, &new_count](bool connected) {
      if (!connected) {
        client.detect_connected([&new_count](bool) { ++new_count; });
      }

      ++old_count;
    });

    client.set_connected(true);
    client.update_connected();
    client.set_connected(false);
    client.update_connected();
    CHECK(old_count == 2);
    CHECK(new_count == 0);

    client.set_connected(true);
    client.update_connected();
    client.set_connected(false);
    client.update_connected();
    CHECK(old_count == 2);
    CHECK(new_count == 2);
  }

  TEST_CASE("detect_connected can clear a callback while already connected") {
    TestClientImpl client;
    client.set_connected(true);
    client.update_connected();

    int count = 0;
    client.detect_connected([&](bool) { ++count; });
    CHECK(count == 1);
    client.detect_connected(nullptr);

    client.set_connected(false);
    client.update_connected();
    client.set_connected(true);
    client.update_connected();
    CHECK(count == 1);
  }

  TEST_CASE("detect_connected callback fires when server appears after registration") {
    TestClientImpl client;
    std::atomic_bool called{false};
    std::atomic_bool received{false};

    client.detect_connected([&](bool v) {
      called = true;
      received = v;
    });

    CHECK(called == false);

    client.set_connected(true);
    client.update_connected();

    CHECK(called == true);
    CHECK(received == true);
  }

  TEST_CASE("detect_connected callback fires on disconnect after connect") {
    TestClientImpl client;
    int count = 0;
    bool last = false;

    client.set_connected(true);
    client.update_connected();

    client.detect_connected([&count, &last, calls = 0](bool v) mutable {
      CHECK_EQ(++calls, 1);
      ++count;
      last = v;
    });

    CHECK(count == 1);
    CHECK(last == true);

    client.set_connected(false);
    client.update_connected();

    CHECK(count == 2);
    CHECK(last == false);
  }

  TEST_CASE("update_connected is no-op when state has not changed") {
    TestClientImpl client;
    int count = 0;
    client.detect_connected([&](bool) { ++count; });

    client.update_connected();

    CHECK(count == 0);
  }

  TEST_CASE("update_connected fires callback on each state transition") {
    TestClientImpl client;
    int count = 0;
    client.detect_connected([&](bool) { ++count; });

    client.set_connected(true);
    client.update_connected();
    CHECK(count == 1);

    client.set_connected(false);
    client.update_connected();
    CHECK(count == 2);
  }

  TEST_CASE("wait_for_connected returns true immediately when already connected") {
    TestClientImpl client;
    client.set_connected(true);
    CHECK(client.wait_for_connected(100ms) == true);
  }

  TEST_CASE("wait_for_connected returns false on timeout when not connected") {
    TestClientImpl client;
    auto start = std::chrono::steady_clock::now();
    bool result = client.wait_for_connected(50ms);
    auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK(result == false);
    CHECK(elapsed >= 40ms);
  }

  TEST_CASE("wait_for_connected does not query transport state under its wait lock") {
    TestClientImpl client;

    CHECK_FALSE(client.wait_for_connected(20ms));
    CHECK_EQ(client.connected_checks(), 1);
  }

  TEST_CASE("wait_for_connected rechecks a stale discovery state") {
    TestClientImpl client;
    int callbacks = 0;
    client.detect_connected([&](bool) { ++callbacks; });

    client.set_connected(true);
    client.update_connected();
    client.set_connected(false);

    CHECK_FALSE(client.wait_for_connected(20ms));

    const int checks = client.connected_checks();
    bool connected = false;
    std::thread waiter([&]() { connected = client.wait_for_connected(2s); });

    CHECK(common_test::wait_until([&]() { return client.connected_checks() >= checks + 3; }, 1s));
    client.set_connected(true);
    waiter.join();

    CHECK(connected);
    CHECK_EQ(callbacks, 1);
  }

  TEST_CASE("wait_for_connected returns true when server appears during wait") {
    TestClientImpl client;

    std::thread t([&]() {
      std::this_thread::sleep_for(20ms);
      client.set_connected(true);
      client.update_connected();
    });

    bool result = client.wait_for_connected(500ms);
    t.join();
    CHECK(result == true);
  }

  TEST_CASE("interrupt sets interrupted flag") {
    TestClientImpl client;
    client.interrupt();
    CHECK(client.is_interrupted() == true);
  }

  TEST_CASE("interrupt unblocks wait_for_connected") {
    TestClientImpl client;
    std::atomic_bool done{false};

    std::thread t([&]() {
      client.wait_for_connected(-1ms);
      done = true;
    });

    std::this_thread::sleep_for(20ms);
    client.interrupt();
    t.join();

    CHECK(done == true);
    CHECK(client.is_interrupted() == true);
  }

  TEST_CASE("DDS detach during a connection update does not fall back to the listener thread") {
    struct ClientWithPausedQuery : TestClientImpl {
      mutable std::promise<void> entered;
      mutable std::promise<void> resume;

      bool is_connected() const override {
        entered.set_value();
        resume.get_future().wait();
        return true;
      }
    } client;

    MessageLoop loop;
    client.transport_type = TransportType::kDds;
    REQUIRE(client.attach(&loop));
    int calls = 0;
    client.detect_connected([&](bool) { ++calls; });

    auto entered = client.entered.get_future();
    auto update = std::async(std::launch::async, [&client] { client.update_connected(); });
    const auto status = entered.wait_for(2s);
    CHECK(client.detach());
    client.resume.set_value();
    update.get();

    REQUIRE(status == std::future_status::ready);
    CHECK_EQ(calls, 0);
    CHECK_EQ(loop.get_task_count(), 0U);
    client.detect_connected([&](bool connected) { calls += connected ? 1 : -1; });
    CHECK_EQ(calls, 1);
  }

  TEST_CASE("a new connection wait cannot clear an older waiter's interrupt") {
    struct ClientWithPausedQuery : TestClientImpl {
      mutable std::promise<void> entered;
      mutable std::promise<void> resume;

      bool is_connected() const override {
        const bool connected = TestClientImpl::is_connected();

        if (connected_checks() == 3) {
          entered.set_value();
          resume.get_future().wait();
        }

        return connected;
      }
    } client;

    client.set_connected(true);
    client.update_connected();
    client.set_connected(false);
    auto entered = client.entered.get_future();
    auto first = std::async(std::launch::async, [&]() { return client.wait_for_connected(3s); });
    const auto status = entered.wait_for(1s);

    if (status == std::future_status::ready) {
      client.interrupt();
      CHECK_FALSE(client.wait_for_connected(0ms));
    }

    client.set_connected(true);
    client.resume.set_value();

    CHECK(status == std::future_status::ready);
    CHECK_FALSE(first.get());
    CHECK(client.wait_for_connected(0ms));
  }

  TEST_CASE("reset_interrupted clears the interrupted flag") {
    TestClientImpl client;
    client.interrupt();
    CHECK(client.is_interrupted() == true);
    client.reset_interrupted();
    CHECK(client.is_interrupted() == false);
  }

  TEST_CASE("impl_type is kClient not other roles") {
    TestClientImpl client;

    CHECK_NE(client.impl_type, kPublisher);
    CHECK_NE(client.impl_type, kSubscriber);
    CHECK_NE(client.impl_type, kServer);
    CHECK_EQ(client.impl_type, kClient);
  }

  TEST_CASE("set_property and get_property persist on client") {
    TestClientImpl client;

    client.set_property("timeout.ms", "500");
    CHECK_EQ(client.get_property("timeout.ms"), "500");
  }

  TEST_CASE("get_property returns empty for unset key") {
    TestClientImpl client;

    CHECK(client.get_property("no.such.key").empty());
  }

  TEST_CASE("detect_connected fires on multiple transitions") {
    TestClientImpl client;
    std::vector<bool> events;

    client.detect_connected([&](bool v) { events.push_back(v); });

    client.set_connected(true);
    client.update_connected();
    client.set_connected(false);
    client.update_connected();
    client.set_connected(true);
    client.update_connected();

    REQUIRE_EQ(events.size(), 3u);
    CHECK(events[0]);
    CHECK_FALSE(events[1]);
    CHECK(events[2]);
  }

  TEST_CASE("is_resp_type can be set and read back") {
    TestClientImpl client;

    client.is_resp_type = true;
    CHECK(client.is_resp_type == true);

    client.is_resp_type = false;
    CHECK(client.is_resp_type == false);
  }

  TEST_CASE("concurrent update_connected calls do not crash") {
    TestClientImpl client;
    std::atomic<int> count{0};

    client.detect_connected([&](bool) { count.fetch_add(1, std::memory_order_relaxed); });
    client.set_connected(true);

    std::vector<std::thread> threads;
    threads.reserve(4);

    for (int i = 0; i < 4; ++i) {
      threads.emplace_back([&] { client.update_connected(); });
    }

    for (auto& t : threads) {
      t.join();
    }

    CHECK(count.load() >= 1);
  }

  TEST_CASE("wait_for_connected with infinite timeout unblocks on interrupt") {
    TestClientImpl client;
    std::atomic<bool> returned{false};

    std::thread t([&] {
      client.wait_for_connected(-1ms);
      returned.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(30ms);
    client.interrupt();
    t.join();

    CHECK(returned.load(std::memory_order_acquire));
    CHECK(client.is_interrupted());
  }

  TEST_CASE("call always returns false in base implementation") {
    TestClientImpl client;
    Bytes req;
    bool called = false;

    bool ok = client.call(req, [&](const Bytes&) { called = true; }, 100ms);

    CHECK_FALSE(ok);
    CHECK_FALSE(called);
  }
}

// NOLINTEND
