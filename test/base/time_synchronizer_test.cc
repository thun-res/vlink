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

#include "./base/time_synchronizer.h"

#include <doctest/doctest.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "../common_test.h"
#include "./impl/types.h"
#include "./zerocopy/camera_frame.h"
#include "./zerocopy/fast_buffer_pool.h"
#include "./zerocopy/header.h"
#include "./zerocopy/point_cloud.h"
#include "./zerocopy/proxy_data.h"
#include "./zerocopy/tensor.h"

namespace time_sync_test {

struct ImuSample {
  uint64_t timestamp{0U};
  float accel_z{0.0F};
  uint32_t seq{0U};

  void operator>>(vlink::Bytes& out) const {
    out = vlink::Bytes::deep_copy(reinterpret_cast<const uint8_t*>(this), sizeof(ImuSample));
  }

  void operator<<(const vlink::Bytes& in) {
    if (in.size() >= sizeof(ImuSample)) {
      std::memcpy(this, in.data(), sizeof(ImuSample));
    }
  }
};

struct HeaderStampedMsg {
  struct InnerHeader {
    uint64_t timestamp{0U};
  };

  InnerHeader header{};
  int value{0};
};

struct MethodStampedMsg {
  uint64_t ts{0U};
  int payload{0};

  [[nodiscard]] uint64_t timestamp() const noexcept { return ts; }
};

struct NonDefaultMsg {
  uint64_t timestamp{0U};
  int code{0};
  std::shared_ptr<int> owner;

  explicit NonDefaultMsg(uint64_t ts, int c) noexcept : timestamp(ts), code(c) {}

  NonDefaultMsg(NonDefaultMsg&&) noexcept = default;
  NonDefaultMsg& operator=(NonDefaultMsg&&) noexcept = default;
};

struct CustomOwnedZerocopyMsg final {
  zerocopy::Header header{};
  uint32_t value{0U};

  bool operator>>(Bytes& out) const noexcept {
    out = Bytes::deep_copy(reinterpret_cast<const uint8_t*>(this), sizeof(CustomOwnedZerocopyMsg));
    return out.size() == sizeof(CustomOwnedZerocopyMsg);
  }

  bool operator<<(const Bytes& in) noexcept {
    if (in.size() < sizeof(CustomOwnedZerocopyMsg)) {
      return false;
    }

    std::memcpy(this, in.data(), sizeof(CustomOwnedZerocopyMsg));
    return true;
  }

  void clear() noexcept {
    header = zerocopy::Header{};
    value = 0U;
  }

  VLINK_ZEROCOPY_TYPE(CustomOwnedZerocopyMsg, true, false)
};

}  // namespace time_sync_test

TEST_SUITE("base-TimeSynchronizer") {
  using time_sync_test::HeaderStampedMsg;
  using time_sync_test::ImuSample;
  using time_sync_test::MethodStampedMsg;
  using time_sync_test::NonDefaultMsg;

  TEST_CASE("configuration validation and observers") {
    CHECK_THROWS_AS((TimeSynchronizer<ImuSample, ImuSample>(0U)), std::invalid_argument);
    CHECK_THROWS_AS((TimeSynchronizer<ImuSample, ImuSample>(
                        TimeSynchronizerBase::Config(TimeSynchronizerBase::kPolicyExact, 0U, 0U))),
                    std::invalid_argument);

    auto owner = std::make_shared<int>(1);
    std::weak_ptr<int> weak = owner;
    TimeSynchronizer<ImuSample, HeaderStampedMsg> sync(
        TimeSynchronizerBase::Config(TimeSynchronizerBase::kPolicyExact, 8U, 500U),
        [owner = std::move(owner)](const ImuSample&, const HeaderStampedMsg&) { (void)owner; });
    sync.set_callback(nullptr);
    CHECK(weak.expired());

    CHECK_EQ(sync.get_policy(), TimeSynchronizerBase::kPolicyExact);
    CHECK_EQ(sync.get_channel_count(), 2U);
    CHECK_EQ(sync.get_queue_size(), 8U);
    CHECK_EQ(sync.get_max_interval_ns(), 500U);
    CHECK(sync.empty());
    CHECK_EQ(sync.size(0U), 0U);
    CHECK_EQ(sync.size(1U), 0U);

    sync.set_max_interval_ns(1200U);
    CHECK_EQ(sync.get_max_interval_ns(), 1200U);

    sync.set_inter_message_lower_bound(0U, 10'000U);
    CHECK_EQ(sync.get_inter_message_lower_bound(0U), 10'000U);

    CHECK_THROWS_AS(sync.set_inter_message_lower_bound(2U, 100U), std::out_of_range);
    CHECK_THROWS_AS((void)sync.get_inter_message_lower_bound(2U), std::out_of_range);
    CHECK_THROWS_AS((void)sync.size(2U), std::out_of_range);
  }

  TEST_CASE("exact policy aligns multi-rate and mildly out-of-order streams") {
    std::vector<std::pair<uint32_t, int>> matched;
    TimeSynchronizer<ImuSample, MethodStampedMsg> sync(
        TimeSynchronizerBase::Config(TimeSynchronizerBase::kPolicyExact, 8U),
        [&matched](const ImuSample& imu, const MethodStampedMsg& other) {
          matched.emplace_back(imu.seq, other.payload);
        });

    REQUIRE(sync.push<0>(ImuSample{200U, 9.8F, 2U}));
    REQUIRE(sync.push<1>(MethodStampedMsg{100U, 10}));
    CHECK_EQ(matched.size(), 0U);
    CHECK(!sync.empty());

    REQUIRE(sync.push<0>(ImuSample{100U, 9.8F, 1U}));
    REQUIRE_EQ(matched.size(), 1U);
    CHECK_EQ(matched[0].first, 1U);
    CHECK_EQ(matched[0].second, 10);

    REQUIRE(sync.push<0>(ImuSample{250U, 9.8F, 25U}));
    REQUIRE(sync.push<0>(ImuSample{300U, 9.8F, 3U}));
    REQUIRE(sync.push<1>(MethodStampedMsg{300U, 30}));

    REQUIRE_EQ(matched.size(), 2U);
    CHECK_EQ(matched[1].first, 3U);
    CHECK_EQ(matched[1].second, 30);

    const auto stats = sync.get_stats();
    CHECK_EQ(stats.matched, 2U);
    CHECK_EQ(stats.dropped, 2U);
    CHECK(sync.empty());

    sync.reset_stats();
    CHECK_EQ(sync.get_stats().matched, 0U);
    CHECK_EQ(sync.get_stats().dropped, 0U);
  }

  TEST_CASE("approximate policy fuses camera + lidar + imu with minimax tuple span") {
    struct FusedRecord {
      uint64_t cam_ts{0U};
      uint64_t lidar_ts{0U};
      uint64_t imu_ts{0U};
      uint32_t cam_seq{0U};
      size_t lidar_points{0U};
      uint32_t imu_seq{0U};
    };

    std::vector<FusedRecord> fused;
    TimeSynchronizer<zerocopy::CameraFrame, zerocopy::PointCloud, ImuSample> sync(
        32U, 15'000'000ULL,
        [&fused](const zerocopy::CameraFrame& cam, const zerocopy::PointCloud& lidar, const ImuSample& imu) {
          fused.push_back(FusedRecord{cam.header.time_meas, lidar.header.time_meas, imu.timestamp, cam.header.seq,
                                      lidar.size(), imu.seq});
        });

    auto push_imu_range = [&sync](uint64_t start_ms, uint64_t end_ms, uint32_t& seq) {
      for (uint64_t t_ms = start_ms; t_ms <= end_ms; t_ms += 5U) {
        REQUIRE(sync.push<2>(ImuSample{t_ms * 1'000'000ULL, 9.81F, ++seq}));
      }
    };

    auto make_cam = [](uint64_t ts_ms, uint32_t seq) {
      zerocopy::CameraFrame frame;
      frame.header.seq = seq;
      frame.header.time_meas = ts_ms * 1'000'000ULL;
      frame.set_width(8U);
      frame.set_height(4U);
      frame.set_format(zerocopy::CameraFrame::kFormatMono8);
      REQUIRE(frame.create(32U));
      std::memset(const_cast<uint8_t*>(frame.data()), static_cast<int>(seq), frame.size());
      return frame;
    };

    auto make_lidar = [](uint64_t ts_ms, uint32_t seq) {
      zerocopy::PointCloud pc;
      pc.header.seq = seq;
      pc.header.time_meas = ts_ms * 1'000'000ULL;
      REQUIRE(pc.create_v3f<float>(4U, {"intensity"}));
      pc.push_value_v3f(1.0F, 2.0F, 3.0F, static_cast<float>(seq));
      return pc;
    };

    uint32_t imu_seq = 0U;
    push_imu_range(0U, 95U, imu_seq);
    REQUIRE(sync.push<0>(make_cam(33U, 1U)));
    REQUIRE(sync.push<0>(make_cam(66U, 2U)));
    REQUIRE(sync.push<0>(make_cam(99U, 3U)));
    REQUIRE(sync.push<1>(make_lidar(101U, 1U)));

    CHECK_EQ(fused.size(), 0U);

    push_imu_range(100U, 110U, imu_seq);
    REQUIRE(sync.push<0>(make_cam(132U, 4U)));

    REQUIRE_EQ(fused.size(), 1U);
    CHECK_EQ(fused[0].cam_ts, 99'000'000ULL);
    CHECK_EQ(fused[0].lidar_ts, 101'000'000ULL);
    CHECK_EQ(fused[0].imu_ts, 100'000'000ULL);
    CHECK_EQ(fused[0].cam_seq, 3U);
    CHECK_EQ(fused[0].lidar_points, 1U);

    push_imu_range(115U, 200U, imu_seq);
    REQUIRE(sync.push<0>(make_cam(165U, 5U)));
    REQUIRE(sync.push<0>(make_cam(198U, 6U)));
    REQUIRE(sync.push<1>(make_lidar(202U, 2U)));
    CHECK_EQ(fused.size(), 1U);

    CHECK_EQ(sync.flush(), 1U);
    REQUIRE_EQ(fused.size(), 2U);
    CHECK_EQ(fused[1].cam_ts, 198'000'000ULL);
    CHECK_EQ(fused[1].lidar_ts, 202'000'000ULL);
    CHECK_EQ(fused[1].imu_ts, 200'000'000ULL);
  }

  TEST_CASE("approximate minimax solver beats per-channel greedy pivot distance") {
    std::vector<std::array<uint64_t, 3>> matched;
    TimeSynchronizer<ImuSample, ImuSample, ImuSample> sync(
        3U, 10U, [&matched](const ImuSample& a, const ImuSample& b, const ImuSample& c) {
          matched.push_back({a.timestamp, b.timestamp, c.timestamp});
        });

    REQUIRE(sync.push<0>(ImuSample{100U, 0.0F, 1U}));
    REQUIRE(sync.push<1>(ImuSample{94U, 0.0F, 1U}));
    REQUIRE(sync.push<1>(ImuSample{105U, 0.0F, 2U}));
    REQUIRE(sync.push<2>(ImuSample{93U, 0.0F, 1U}));
    REQUIRE(sync.push<1>(ImuSample{110U}));
    REQUIRE(sync.push<1>(ImuSample{115U}));

    REQUIRE_EQ(matched.size(), 1U);
    CHECK_EQ(matched[0][0], 100U);
    CHECK_EQ(matched[0][1], 94U);
    CHECK_EQ(matched[0][2], 93U);

    sync.clear();
    REQUIRE(sync.push<0>(ImuSample{100U}));
    REQUIRE(sync.push<1>(ImuSample{90U}));
    REQUIRE(sync.push<1>(ImuSample{100U}));
    REQUIRE(sync.push<1>(ImuSample{105U}));
    REQUIRE(sync.push<2>(ImuSample{93U}));
    REQUIRE(sync.push<1>(ImuSample{110U}));
    CHECK_EQ(matched.size(), 1U);
    REQUIRE(sync.push<2>(ImuSample{100U}));
    REQUIRE_EQ(matched.size(), 2U);
    CHECK_EQ(matched.back(), (std::array<uint64_t, 3>{100U, 100U, 100U}));

    sync.clear();
    REQUIRE(sync.push<0>(ImuSample{100U}));
    REQUIRE(sync.push<1>(ImuSample{94U}));
    REQUIRE(sync.push<1>(ImuSample{101U}));
    REQUIRE(sync.push<2>(ImuSample{99U}));
    REQUIRE(sync.push<2>(ImuSample{120U}));
    REQUIRE_EQ(matched.size(), 3U);
    CHECK_EQ(matched.back(), (std::array<uint64_t, 3>{100U, 101U, 99U}));
  }

  TEST_CASE("inter-message lower bound enables zero-wait emission and overflow rescues pending tuple") {
    int count = 0;
    TimeSynchronizer<HeaderStampedMsg, HeaderStampedMsg> sync(
        4U, 5'000'000ULL, [&count](const HeaderStampedMsg& left, const HeaderStampedMsg& right) {
          CHECK_EQ(left.header.timestamp, 100'000'000ULL);
          CHECK_EQ(right.header.timestamp, 100'200'000ULL);
          ++count;
        });

    sync.set_inter_message_lower_bound(0U, 50'000'000ULL);
    REQUIRE(sync.push<0>(HeaderStampedMsg{{100'000'000ULL}, 1}));
    REQUIRE(sync.push<1>(HeaderStampedMsg{{100'200'000ULL}, 2}));
    CHECK_EQ(count, 1);

    int rescued = 0;
    TimeSynchronizer<ImuSample, ImuSample> rescue_sync(3U, 5U,
                                                       [&rescued](const ImuSample& slow, const ImuSample& fast) {
                                                         CHECK_EQ(slow.timestamp, 100U);
                                                         CHECK_EQ(fast.timestamp, 102U);
                                                         ++rescued;
                                                       });

    REQUIRE(rescue_sync.push<0>(ImuSample{100U, 0.0F, 1U}));
    REQUIRE(rescue_sync.push<1>(ImuSample{102U, 0.0F, 1U}));
    REQUIRE(rescue_sync.push<1>(ImuSample{110U, 0.0F, 2U}));
    REQUIRE(rescue_sync.push<1>(ImuSample{120U, 0.0F, 3U}));
    CHECK_EQ(rescued, 0);
    REQUIRE(rescue_sync.push<1>(ImuSample{130U, 0.0F, 4U}));
    CHECK_EQ(rescued, 1);

    rescue_sync.clear();
    rescue_sync.reset_stats();
    REQUIRE(rescue_sync.push<0>(ImuSample{1U}));
    REQUIRE(rescue_sync.push<0>(ImuSample{100U}));
    REQUIRE(rescue_sync.push<1>(ImuSample{50U}));
    CHECK_EQ(rescue_sync.get_stats().dropped, 2U);
    CHECK_EQ(rescue_sync.size(1U), 0U);
    CHECK_EQ(rescued, 1);

    TimeSynchronizer<ImuSample, ImuSample> single(1U, 5U);
    REQUIRE(single.push<0>(ImuSample{100U}));
    REQUIRE(single.push<1>(ImuSample{99U}));
    REQUIRE(single.push<1>(ImuSample{120U}));
    CHECK_EQ(single.get_stats().matched, 1U);
    CHECK_EQ(single.get_stats().dropped, 0U);
  }

  TEST_CASE("zerocopy borrowing, rvalue move transfer, FastBuffer pool recycling and custom extractors") {
    const uint8_t* expected_tensor_ptr = nullptr;
    uint8_t first_pixel = 0U;
    float tensor_first = 0.0F;

    TimeSynchronizer<zerocopy::CameraFrame, zerocopy::Tensor> zc_sync(
        4U, 1'000ULL,
        [&expected_tensor_ptr, &first_pixel, &tensor_first](const zerocopy::CameraFrame& cam,
                                                            const zerocopy::Tensor& tensor) {
          CHECK(cam.is_owner());
          REQUIRE(cam.is_valid());
          first_pixel = cam.data()[0];
          CHECK_EQ(tensor.data(), expected_tensor_ptr);
          std::memcpy(&tensor_first, tensor.data(), sizeof(float));
        });

    uint8_t scratch_pixels[16]{};
    std::memset(scratch_pixels, 0x5A, sizeof(scratch_pixels));
    zerocopy::CameraFrame borrowed_cam;
    borrowed_cam.header.time_pub = 5'000U;
    borrowed_cam.set_width(4U);
    borrowed_cam.set_height(4U);
    borrowed_cam.set_format(zerocopy::CameraFrame::kFormatMono8);
    REQUIRE(borrowed_cam.shallow_copy(scratch_pixels, sizeof(scratch_pixels)));
    REQUIRE(!borrowed_cam.is_owner());

    REQUIRE(zc_sync.push<0>(borrowed_cam));
    std::memset(scratch_pixels, 0x00, sizeof(scratch_pixels));

    zerocopy::Tensor owned_tensor;
    owned_tensor.header.time_meas = 5'100U;
    owned_tensor.set_dtype(zerocopy::Tensor::kFloat32);
    const uint32_t tensor_shape[] = {2U, 2U};
    owned_tensor.set_shape(tensor_shape, 2U);
    REQUIRE(owned_tensor.create(owned_tensor.num_elements() * sizeof(float)));
    const float sample_val = 3.25F;
    std::memcpy(const_cast<uint8_t*>(owned_tensor.data()), &sample_val, sizeof(float));
    expected_tensor_ptr = owned_tensor.data();

    REQUIRE(zc_sync.push<1>(std::move(owned_tensor)));
    CHECK_EQ(zc_sync.flush(), 1U);
    CHECK_EQ(first_pixel, 0x5AU);
    CHECK_EQ(tensor_first, doctest::Approx(3.25F));

    zerocopy::FastBufferPool pool;
    REQUIRE(pool.create(32U, 2U));

    int fb_matches = 0;
    TimeSynchronizer<zerocopy::FastBuffer, Bytes> fb_sync(
        4U, 100U, [&fb_matches](const zerocopy::FastBuffer& fb, const Bytes& raw) {
          Bytes host;
          REQUIRE(fb.copy_to_host(host));
          CHECK_EQ(host.to_string(), "gpu-or-shm-frame----------------");
          CHECK_EQ(raw.to_string(), "meta-pkt");
          ++fb_matches;
        });

    fb_sync.set_timestamp_extractor<1>([](const Bytes& b) -> uint64_t { return b.empty() ? 0U : 10'000U; });

    for (int round = 0; round < 4; ++round) {
      zerocopy::FastBuffer fb;
      REQUIRE(pool.acquire(fb));
      fb.header.time_meas = 10'000U;
      const auto payload = Bytes::from_string("gpu-or-shm-frame----------------");
      REQUIRE(fb.copy_from_host(payload));
      const uintptr_t orig_addr = fb.address();

      const zerocopy::FastBuffer& const_fb = fb;
      REQUIRE(fb_sync.push<0>(const_fb));
      fb.clear();

      uint8_t raw_alias[] = {'m', 'e', 't', 'a', '-', 'p', 'k', 't'};
      const Bytes borrowed_bytes = Bytes::shallow_copy(raw_alias, sizeof(raw_alias));
      REQUIRE(fb_sync.push<1>(borrowed_bytes));
      CHECK_NE(orig_addr, 0U);
    }

    CHECK_EQ(fb_matches, 4);

    TimeSynchronizer<std::shared_ptr<ImuSample>, NonDefaultMsg> sp_sync(
        TimeSynchronizerBase::Config(TimeSynchronizerBase::kPolicyExact, 4U));
    int sp_matched = 0;
    sp_sync.set_callback([&sp_matched](const std::shared_ptr<ImuSample>& a, const NonDefaultMsg& b) {
      REQUIRE(a != nullptr);
      CHECK_EQ(a->seq, 7U);
      CHECK_EQ(b.code, 42);
      ++sp_matched;
    });

    std::shared_ptr<ImuSample> null_imu;
    CHECK(!sp_sync.push<0>(null_imu));
    CHECK(!sp_sync.push<0>(100U, null_imu));

    auto valid_imu = std::make_shared<ImuSample>(ImuSample{777U, 1.0F, 7U});
    std::weak_ptr<ImuSample> weak_imu = valid_imu;
    REQUIRE(sp_sync.push<0>(std::move(valid_imu)));
    CHECK(!weak_imu.expired());
    REQUIRE(sp_sync.push<1>(NonDefaultMsg(777U, 42)));
    CHECK_EQ(sp_matched, 1);
    CHECK(weak_imu.expired());

    NonDefaultMsg pending(778U, 42);
    pending.owner = std::make_shared<int>(1);
    std::weak_ptr<int> retained = pending.owner;
    REQUIRE(sp_sync.push<1>(std::move(pending)));
    CHECK_FALSE(retained.expired());
    sp_sync.clear();
    CHECK(retained.expired());

    TimeSynchronizer<ImuSample, ImuSample, ImuSample, ImuSample, ImuSample, ImuSample, ImuSample, ImuSample, ImuSample>
        nine_sync(TimeSynchronizerBase::Config(TimeSynchronizerBase::kPolicyExact, 4U));
    int nine_matched = 0;
    nine_sync.set_callback([&nine_matched](const ImuSample& m0, const ImuSample&, const ImuSample&, const ImuSample&,
                                           const ImuSample&, const ImuSample&, const ImuSample&, const ImuSample&,
                                           const ImuSample& m8) {
      CHECK_EQ(m0.timestamp, 500U);
      CHECK_EQ(m8.timestamp, 500U);
      ++nine_matched;
    });

    REQUIRE(nine_sync.push<0>(ImuSample{500U, 0.0F, 0U}));
    REQUIRE(nine_sync.push<1>(ImuSample{500U, 0.0F, 1U}));
    REQUIRE(nine_sync.push<2>(ImuSample{500U, 0.0F, 2U}));
    REQUIRE(nine_sync.push<3>(ImuSample{500U, 0.0F, 3U}));
    REQUIRE(nine_sync.push<4>(ImuSample{500U, 0.0F, 4U}));
    REQUIRE(nine_sync.push<5>(ImuSample{500U, 0.0F, 5U}));
    REQUIRE(nine_sync.push<6>(ImuSample{500U, 0.0F, 6U}));
    REQUIRE(nine_sync.push<7>(ImuSample{500U, 0.0F, 7U}));
    REQUIRE(nine_sync.push<8>(ImuSample{500U, 0.0F, 8U}));
    CHECK_EQ(nine_matched, 1);
  }

  TEST_CASE("approximate matching preserves duplicate order and considers a catching-up channel") {
    std::vector<uint32_t> matched;
    TimeSynchronizer<ImuSample, ImuSample> sync(4U, 15U, [&matched](const ImuSample& a, const ImuSample& b) {
      CHECK_EQ(a.timestamp, b.timestamp);
      matched.push_back(b.seq);
    });

    REQUIRE(sync.push<0>(ImuSample{100U}));

    for (const auto ts : {86U, 88U, 90U, 92U, 95U, 95U, 95U, 95U, 95U, 100U}) {
      REQUIRE(sync.push<1>(ImuSample{ts, 0.0F, ts}));
    }

    REQUIRE(sync.push<1>(ImuSample{200U, 0.0F, 1U}));
    REQUIRE(sync.push<1>(ImuSample{200U, 0.0F, 2U}));
    REQUIRE(sync.push<0>(ImuSample{200U}));
    REQUIRE(sync.push<0>(ImuSample{200U}));
    CHECK_EQ(matched, (std::vector<uint32_t>{100U, 1U, 2U}));
    CHECK_EQ(sync.get_stats().dropped, 9U);
  }

  TEST_CASE("timestamp and retention exceptions preserve pooled slots") {
    struct Sample {
      std::shared_ptr<int> payload;

      uint64_t timestamp() const { throw std::runtime_error("timestamp"); }

      Sample& operator=(const Sample& other) {
        payload = other.payload;
        throw std::runtime_error("assignment");
      }

      Sample& operator=(Sample&&) noexcept = default;
    };

    TimeSynchronizer<Sample, ImuSample> sync(1U);
    Sample sample{std::make_shared<int>(1)};
    CHECK_THROWS_AS(sync.push<0>(sample), std::runtime_error);
    CHECK_THROWS_AS(sync.push<0>(1U, sample), std::runtime_error);
    CHECK_EQ(sync.size(0U), 0U);
    sync.clear();
    CHECK_EQ(sample.payload.use_count(), 1);
  }

  TEST_CASE("automatic timestamp extraction requires integer nanoseconds") {
    struct Measured {
      struct Header {
        uint64_t time_meas{0U};
      };

      Header header{};
    };

    TimeSynchronizer<Measured, ImuSample> zero(TimeSynchronizerBase::Config(TimeSynchronizerBase::kPolicyExact, 2U));
    REQUIRE(zero.push<0>(Measured{}));
    REQUIRE(zero.push<1>(ImuSample{}));
    CHECK_EQ(zero.get_stats().matched, 1U);

    struct PartialHeader {
      struct Header {
        uint64_t time_meas{0U};
        uint64_t timestamp{123U};
      };

      Header header{};
    };

    TimeSynchronizer<PartialHeader, ImuSample> exact(
        TimeSynchronizerBase::Config(TimeSynchronizerBase::kPolicyExact, 2U));
    REQUIRE(exact.push<0>(PartialHeader{}));
    REQUIRE(exact.push<1>(ImuSample{123U}));
    REQUIRE(exact.push<0>(PartialHeader{{999U}}));
    REQUIRE(exact.push<1>(ImuSample{999U}));
    CHECK_EQ(exact.get_stats().matched, 2U);

    struct Seconds {
      double timestamp{0.0};
    };

    TimeSynchronizer<Seconds, ImuSample> sync;
    CHECK_FALSE(sync.push<0>(Seconds{1.5}));
    CHECK_FALSE(sync.push<0>(Seconds{std::numeric_limits<double>::quiet_NaN()}));
    CHECK(sync.push<0>(1'500'000'000ULL, Seconds{1.5}));
    CHECK(sync.push<1>(ImuSample{1'500'000'000ULL}));
    CHECK_EQ(sync.get_stats().matched, 1U);
  }

  TEST_CASE("recycled Bytes preserve empty payloads and offsets without retaining borrowed pointers") {
    int delivered = 0;
    TimeSynchronizer<Bytes, std::shared_ptr<Bytes>> sync(
        1U, 1U, [&delivered](const Bytes& bytes, const std::shared_ptr<Bytes>& shared) {
          CHECK_EQ(bytes.empty(), delivered == 1);

          if (delivered == 2) {
            CHECK_EQ(bytes.offset(), 4U);
            CHECK_EQ(bytes.real_data()[0], 0xAB);
          } else if (delivered == 3) {
            REQUIRE_EQ(bytes.size(), 128U);
            CHECK_EQ(bytes.data()[0], 0xCD);
          }

          CHECK(shared->is_owner());
          CHECK_EQ(shared->offset(), 4U);
          CHECK_EQ(shared->real_data()[0], 0xAB);
          ++delivered;
        });

    auto payload = Bytes::create(128U, 4U);
    payload.real_data()[0] = 0xAB;
    auto borrowed = std::make_shared<Bytes>();
    borrowed->shallow_copy(payload);
    const Bytes empty;

    REQUIRE_FALSE(sync.push<1>(0U, nullptr));
    CHECK(sync.push<0>(0U, Bytes::create(128U)));
    CHECK(sync.push<1>(0U, borrowed));
    CHECK(sync.push<0>(1U, empty));
    CHECK(sync.push<1>(1U, borrowed));
    CHECK(sync.push<0>(2U, payload));
    CHECK(sync.push<1>(2U, borrowed));
    CHECK_FALSE(sync.push<0>(3U, Bytes::shallow_copy_ptr(&delivered)));

    std::vector<uint8_t> data(128U, 0xCD);
    CHECK(sync.push<0>(3U, data));
    data[0] = 0;
    CHECK(sync.push<1>(3U, borrowed));
    CHECK_EQ(delivered, 4);
  }

  TEST_CASE("bind integrates directly with intra Publisher and Subscriber across concurrent threads") {
    Subscriber<zerocopy::CameraFrame> cam_sub("intra://test/time_sync/cam#direct");
    Subscriber<zerocopy::PointCloud> lidar_sub("intra://test/time_sync/lidar#direct");
    Subscriber<ImuSample> imu_sub("intra://test/time_sync/imu#direct");

    std::atomic<int> fused_count{0};
    std::mutex record_mtx;
    std::vector<uint64_t> spans;

    TimeSynchronizer<zerocopy::CameraFrame, zerocopy::PointCloud, ImuSample> sync(32U, 10'000'000ULL);
    sync.set_callback([&fused_count, &record_mtx, &spans, &sync](
                          const zerocopy::CameraFrame& cam, const zerocopy::PointCloud& lidar, const ImuSample& imu) {
      const uint64_t min_ts = std::min(cam.header.time_meas, std::min(lidar.header.time_meas, imu.timestamp));
      const uint64_t max_ts = std::max(cam.header.time_meas, std::max(lidar.header.time_meas, imu.timestamp));

      {
        std::lock_guard lock(record_mtx);
        spans.push_back(max_ts - min_ts);
      }

      CHECK(sync.get_stats().matched >= 1U);
      fused_count.fetch_add(1, std::memory_order_release);
    });

    REQUIRE(sync.bind(cam_sub, lidar_sub, imu_sub));

    Publisher<zerocopy::CameraFrame> cam_pub("intra://test/time_sync/cam#direct");
    Publisher<zerocopy::PointCloud> lidar_pub("intra://test/time_sync/lidar#direct");
    Publisher<ImuSample> imu_pub("intra://test/time_sync/imu#direct");

    REQUIRE(cam_pub.wait_for_subscribers(2s));
    REQUIRE(lidar_pub.wait_for_subscribers(2s));
    REQUIRE(imu_pub.wait_for_subscribers(2s));

    static constexpr int kFrames = 12;

    std::thread t_cam([&cam_pub]() {
      for (int i = 1; i <= kFrames + 1; ++i) {
        zerocopy::CameraFrame frame;
        frame.header.seq = static_cast<uint32_t>(i);
        frame.header.time_meas = static_cast<uint64_t>(i) * 50'000'000ULL;
        frame.set_width(4U);
        frame.set_height(4U);
        frame.set_format(zerocopy::CameraFrame::kFormatMono8);
        (void)frame.create(16U);
        (void)cam_pub.publish(frame);
      }
    });

    std::thread t_lidar([&lidar_pub]() {
      for (int i = 1; i <= kFrames + 1; ++i) {
        zerocopy::PointCloud pc;
        pc.header.seq = static_cast<uint32_t>(i);
        pc.header.time_meas = static_cast<uint64_t>(i) * 50'000'000ULL + 2'000'000ULL;
        (void)pc.create_v3f<float>(2U, {"intensity"});
        pc.push_value_v3f(1.0F, 0.0F, 0.0F, 1.0F);
        (void)lidar_pub.publish(pc);
      }
    });

    std::thread t_imu([&imu_pub]() {
      for (int i = 1; i <= (kFrames + 1) * 2; ++i) {
        ImuSample sample{static_cast<uint64_t>(i) * 25'000'000ULL + 1'000'000ULL, 9.8F, static_cast<uint32_t>(i)};
        (void)imu_pub.publish(sample);
      }
    });

    t_cam.join();
    t_lidar.join();
    t_imu.join();

    CHECK_EQ(fused_count.load(std::memory_order_acquire), kFrames);
    CHECK_EQ(sync.flush(), 1U);
    CHECK_EQ(fused_count.load(std::memory_order_acquire), kFrames + 1);

    std::lock_guard lock(record_mtx);
    CHECK(!spans.empty());

    for (uint64_t span : spans) {
      CHECK(span <= 10'000'000ULL);
    }

    sync.clear();
    CHECK(sync.empty());
  }

  TEST_CASE("borrowed payloads, microsecond Frame/ProxyData units, reverse teardown and exceptions") {
    using time_sync_test::CustomOwnedZerocopyMsg;

    {
      uint8_t observed_pixel = 0U;
      TimeSynchronizer<std::shared_ptr<zerocopy::CameraFrame>, CustomOwnedZerocopyMsg> sync(
          4U, 2'000ULL,
          [&observed_pixel](const std::shared_ptr<zerocopy::CameraFrame>& cam, const CustomOwnedZerocopyMsg& custom) {
            REQUIRE(cam != nullptr);
            CHECK(cam->is_owner());
            observed_pixel = cam->data()[0];
            CHECK_EQ(custom.value, 77U);
          });

      zerocopy::CameraFrame src_cam;
      src_cam.header.time_meas = 20'000U;
      src_cam.set_width(4U);
      src_cam.set_height(4U);
      src_cam.set_format(zerocopy::CameraFrame::kFormatMono8);
      REQUIRE(src_cam.create(16U));
      std::memset(const_cast<uint8_t*>(src_cam.data()), 0xA5, src_cam.size());

      Bytes wire_bytes;
      REQUIRE((src_cam >> wire_bytes));

      auto decoded_cam = std::make_shared<zerocopy::CameraFrame>();
      REQUIRE((*decoded_cam << wire_bytes));
      REQUIRE_FALSE(decoded_cam->is_owner());

      REQUIRE(sync.push<0>(decoded_cam));
      std::memset(wire_bytes.data(), 0x11, wire_bytes.size());
      wire_bytes.clear();

      CustomOwnedZerocopyMsg custom_msg;
      custom_msg.header.time_meas = 20'500U;
      custom_msg.value = 77U;
      REQUIRE(sync.push<1>(custom_msg));
      CHECK_EQ(sync.flush(), 1U);
      CHECK_EQ(observed_pixel, 0xA5U);
    }

    {
      int matched_us = 0;
      TimeSynchronizer<Frame, zerocopy::ProxyData, ImuSample, std::shared_ptr<Frame>> us_sync(
          8U, 15'000'000ULL,
          [&matched_us](const Frame& f, const zerocopy::ProxyData& pd, const ImuSample& imu,
                        const std::shared_ptr<Frame>& shared) {
            REQUIRE_EQ(shared->data.size(), 1U);
            CHECK_EQ(shared->data[0], 42U);
            CHECK_EQ(f.timestamp, 100'000);
            REQUIRE_EQ(f.data.size(), 1U);
            CHECK_EQ(f.data[0], 42U);
            CHECK_EQ(pd.timestamp(), 102'000);
            CHECK_EQ(imu.timestamp, 101'000'000ULL);
            ++matched_us;
          });

      Frame invalid_frame;
      invalid_frame.timestamp = -1;
      CHECK_FALSE(us_sync.push<0>(invalid_frame));

      Frame f_early;
      f_early.timestamp = 100'000;
      zerocopy::ProxyData pd_far;
      pd_far.create(Bytes::create(4U), "intra://time_sync", "Bytes");
      REQUIRE(pd_far.is_valid());
      pd_far.set_timestamp(200'000);
      REQUIRE(us_sync.push<0>(f_early));
      REQUIRE(us_sync.push<3>(std::make_shared<Frame>(f_early)));
      REQUIRE(us_sync.push<1>(std::move(pd_far)));
      REQUIRE(us_sync.push<2>(ImuSample{200'000'000ULL, 0.0F, 1U}));
      CHECK_EQ(us_sync.flush(), 0U);
      us_sync.clear();

      Frame f_ok;
      f_ok.timestamp = 100'000;
      zerocopy::ProxyData pd_ok;
      pd_ok.create(Bytes::create(4U), "intra://time_sync", "Bytes");
      REQUIRE(pd_ok.is_valid());
      pd_ok.set_timestamp(102'000);
      uint8_t payload[] = {42U};
      f_ok.data = Bytes::shallow_copy(payload, sizeof(payload));
      auto shared = std::make_shared<Frame>();
      shared->timestamp = f_ok.timestamp;
      shared->data = Bytes::shallow_copy(payload, sizeof(payload));
      REQUIRE(us_sync.push<3>(std::move(shared)));
      REQUIRE(us_sync.push<0>(std::move(f_ok)));
      payload[0] = 0U;
      REQUIRE(us_sync.push<1>(std::move(pd_ok)));
      REQUIRE(us_sync.push<2>(ImuSample{101'000'000ULL, 0.0F, 2U}));
      CHECK_EQ(us_sync.flush(), 1U);
      CHECK_EQ(matched_us, 1);
    }

    {
      int calls = 0;
      TimeSynchronizer<std::shared_ptr<ImuSample>, std::shared_ptr<ImuSample>> throw_sync(
          4U, 1'000ULL, [&calls](const std::shared_ptr<ImuSample>&, const std::shared_ptr<ImuSample>&) {
            ++calls;
            throw std::runtime_error("boom");
          });

      auto a1 = std::make_shared<ImuSample>(ImuSample{100U, 0.0F, 1U});
      auto a2 = std::make_shared<ImuSample>(ImuSample{200U, 0.0F, 2U});
      auto b1 = std::make_shared<ImuSample>(ImuSample{110U, 0.0F, 1U});
      auto b2 = std::make_shared<ImuSample>(ImuSample{200U, 0.0F, 2U});
      std::weak_ptr<ImuSample> w_a2 = a2;
      std::weak_ptr<ImuSample> w_b2 = b2;

      REQUIRE(throw_sync.push<0>(std::move(a1)));
      REQUIRE(throw_sync.push<1>(std::move(b1)));
      REQUIRE(throw_sync.push<1>(std::move(b2)));

      CHECK_THROWS_AS(throw_sync.push<0>(std::move(a2)), std::runtime_error);
      CHECK_EQ(calls, 1);
      CHECK(w_a2.expired());
      CHECK(w_b2.expired());
    }

    {
      Subscriber<ImuSample> sub_a("intra://test/time_sync/rev_a?qos=stream");
      Subscriber<ImuSample> sub_b("intra://test/time_sync/rev_b?qos=stream");
      Publisher<ImuSample> pub_a("intra://test/time_sync/rev_a?qos=stream");
      Publisher<ImuSample> pub_b("intra://test/time_sync/rev_b?qos=stream");

      std::atomic_bool stop_pub{false};
      std::atomic<int> matched_before_destroy{0};
      std::thread producer;

      {
        TimeSynchronizer<ImuSample, ImuSample> scoped_sync(16U, 5'000'000ULL);
        REQUIRE(scoped_sync.bind(sub_a, sub_b));
        REQUIRE(pub_a.wait_for_subscribers(2s));
        REQUIRE(pub_b.wait_for_subscribers(2s));

        producer = std::thread([&pub_a, &pub_b, &stop_pub]() {
          uint64_t step = 1U;

          while (!stop_pub.load(std::memory_order_acquire)) {
            const uint64_t ts = step * 1'000'000ULL;
            (void)pub_a.publish(ImuSample{ts, 1.0F, static_cast<uint32_t>(step)});
            (void)pub_b.publish(ImuSample{ts, 1.0F, static_cast<uint32_t>(step)});
            ++step;
          }
        });

        scoped_sync.set_callback([&matched_before_destroy](const ImuSample&, const ImuSample&) {
          matched_before_destroy.fetch_add(1, std::memory_order_acq_rel);
        });

        CHECK(common_test::wait_until(
            [&matched_before_destroy]() { return matched_before_destroy.load(std::memory_order_acquire) >= 4; }, 2s));
      }

      stop_pub.store(true, std::memory_order_release);
      producer.join();

      (void)pub_a.publish(ImuSample{999'000'000ULL, 1.0F, 999U});
      (void)pub_b.publish(ImuSample{999'000'000ULL, 1.0F, 999U});
      std::this_thread::sleep_for(15ms);
    }

    {
      struct Listener {
        Function<void(const ImuSample&)> callback;
        bool listen(Function<void(const ImuSample&)>&& cb) {
          callback = std::move(cb);
          return true;
        }
      } first;

      struct FailingListener {
        bool listen(Function<void(const ImuSample&)>&&) { throw std::runtime_error("listen"); }
      } second;

      {
        TimeSynchronizer<ImuSample, ImuSample> sync;
        CHECK_THROWS_AS(sync.bind(first, second), std::runtime_error);
        REQUIRE(first.callback);
        first.callback(ImuSample{});
        CHECK(sync.empty());
      }

      first.callback(ImuSample{});

      Listener other;
      TimeSynchronizer<ImuSample, ImuSample> sync;
      REQUIRE(sync.bind(first, other));
      sync.set_callback([&first](const ImuSample&, const ImuSample&) { first.callback(ImuSample{2U}); });
      first.callback(ImuSample{1U});
      other.callback(ImuSample{1U});
      CHECK_EQ(sync.size(0U), 1U);
      CHECK_EQ(sync.get_stats().matched, 1U);
    }
  }
}

// NOLINTEND
