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

#include <vlink/base/logger.h>
#include <vlink/base/time_synchronizer.h>
#include <vlink/zerocopy/camera_frame.h>
#include <vlink/zerocopy/point_cloud.h>

#include <cstdint>
#include <cstring>

struct ImuSample {
  uint64_t timestamp{0U};
  float gyro_z{0.0F};
  uint32_t seq{0U};
};

static vlink::zerocopy::CameraFrame make_camera_frame(uint64_t timestamp_ms, uint32_t seq) {
  vlink::zerocopy::CameraFrame frame;
  frame.header.seq = seq;
  frame.header.time_meas = timestamp_ms * 1'000'000ULL;
  frame.set_width(16U);
  frame.set_height(16U);
  frame.set_format(vlink::zerocopy::CameraFrame::kFormatMono8);

  if (!frame.create(256U)) {
    VLOG_F("Camera frame allocation failed.");
    return {};
  }

  std::memset(const_cast<uint8_t*>(frame.data()), static_cast<int>(seq & 0xFFU), frame.size());
  return frame;
}

static vlink::zerocopy::PointCloud make_point_cloud(uint64_t timestamp_ms, uint32_t seq) {
  vlink::zerocopy::PointCloud cloud;
  cloud.header.seq = seq;
  cloud.header.time_meas = timestamp_ms * 1'000'000ULL;

  if (!cloud.create_v3f<float>(4U, {"intensity"})) {
    VLOG_F("Point cloud allocation failed.");
    return {};
  }

  cloud.push_value_v3f(1.0F, 2.0F, 0.5F, static_cast<float>(seq));
  return cloud;
}

// -----------------------------------------------------------------------------
// TimeSynchronizer example
//
// Module:   vlink/base/time_synchronizer.h
// Scenario: Aligns multi-rate sensor streams (30 Hz CameraFrame, 10 Hz
//           PointCloud and 200 Hz IMU POD samples) using the sliding-window
//           kPolicyApproximate solver, then demonstrates kPolicyExact matching.
//           Pure in-process base component -- can also bind directly to
//           vlink::Subscriber instances via sync.bind(cam_sub, lidar_sub, ...).
// -----------------------------------------------------------------------------
int main() {
  VLOG_I("=== TimeSynchronizer Basic Example ===");

  // 1. Approximate multi-rate fusion: 30 Hz camera + 10 Hz LiDAR + 200 Hz IMU
  //    with a 15 ms maximum tuple span (15,000,000 ns).
  {
    vlink::TimeSynchronizer<vlink::zerocopy::CameraFrame, vlink::zerocopy::PointCloud, ImuSample> sync(
        /*queue_size=*/32U, /*max_interval_ns=*/15'000'000ULL,
        [](const vlink::zerocopy::CameraFrame& cam, const vlink::zerocopy::PointCloud& lidar, const ImuSample& imu) {
          VLOG_I("[Approximate] cam=", cam.header.time_meas / 1'000'000ULL, "ms(seq=", cam.header.seq,
                 ") lidar=", lidar.header.time_meas / 1'000'000ULL, "ms(pts=", lidar.size(),
                 ") imu=", imu.timestamp / 1'000'000ULL, "ms(seq=", imu.seq, ")");
        });

    uint32_t imu_seq = 0U;

    for (uint64_t t_ms = 0U; t_ms <= 220U; t_ms += 5U) {
      (void)sync.push<2>(ImuSample{t_ms * 1'000'000ULL, 0.02F, ++imu_seq});
    }

    const uint64_t cam_times_ms[] = {33U, 66U, 99U, 132U, 165U, 198U};

    for (uint32_t i = 0U; i < 6U; ++i) {
      // Passing an owned rvalue transfers the CameraFrame buffer via move_copy() without copying pixels.
      (void)sync.push<0>(make_camera_frame(cam_times_ms[i], i + 1U));
    }

    (void)sync.push<1>(make_point_cloud(101U, 1U));
    (void)sync.push<1>(make_point_cloud(202U, 2U));

    // Flush end-of-stream pending candidates that already satisfy max_interval_ns.
    (void)sync.flush();

    const auto stats = sync.get_stats();
    VLOG_I("Approximate stats: matched=", stats.matched, " dropped=", stats.dropped);
  }

  // 2. Exact timestamp matching with explicit nanosecond timestamps.
  {
    vlink::TimeSynchronizer<vlink::Bytes, vlink::Bytes> exact_sync(
        vlink::TimeSynchronizerBase::Config(vlink::TimeSynchronizerBase::kPolicyExact, /*queue_size=*/8U),
        [](const vlink::Bytes& left, const vlink::Bytes& right) {
          VLOG_I("[Exact] left=\"", left.to_string(), "\" right=\"", right.to_string(), "\"");
        });

    (void)exact_sync.push<0>(100'000'000ULL, vlink::Bytes::from_string("left_t100"));
    (void)exact_sync.push<0>(200'000'000ULL, vlink::Bytes::from_string("left_t200"));
    (void)exact_sync.push<1>(200'000'000ULL, vlink::Bytes::from_string("right_t200"));
  }

  VLOG_I("=== TimeSynchronizer Basic Example Complete ===");
  return 0;
}
