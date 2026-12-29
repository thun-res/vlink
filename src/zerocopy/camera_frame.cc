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

#include "./zerocopy/camera_frame.h"

#ifdef VLINK_ENABLE_SIMD
#include <xsimd/xsimd.hpp>
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string_view>
#include <type_traits>

namespace vlink {

namespace zerocopy {

// CameraFrameFormatEncoding
struct CameraFrameFormatEncoding final {
  std::string_view name;
  CameraFrame::Format format;
};

static std::string_view normalize_camera_encoding(std::string_view encoding, char (&buffer)[64]) noexcept {
  size_t n = 0;

  for (char c : encoding) {
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f') {
      continue;
    }

    if VUNLIKELY (n + 1 >= sizeof(buffer)) {
      return {};
    }

    char normalized = (c == '-') ? '_' : c;

    if (normalized >= 'A' && normalized <= 'Z') {
      normalized = static_cast<char>(normalized - 'A' + 'a');
    }

    buffer[n++] = normalized;
  }

  buffer[n] = '\0';

  return std::string_view(buffer, n);
}

static constexpr CameraFrameFormatEncoding kCameraFrameEncodingAliases[] = {
    {"yuv420", CameraFrame::kFormatYuv420},
    {"i420", CameraFrame::kFormatYuv420},
    {"yuv422", CameraFrame::kFormatYuv422},
    {"yuv444", CameraFrame::kFormatYuv444},
    {"nv12", CameraFrame::kFormatNv12},
    {"nv21", CameraFrame::kFormatNv21},
    {"yuyv", CameraFrame::kFormatYuyv},
    {"yuyv422", CameraFrame::kFormatYuyv},
    {"yuy2", CameraFrame::kFormatYuyv},
    {"yvyu", CameraFrame::kFormatYvyu},
    {"uyvy", CameraFrame::kFormatUyvy},
    {"vyuy", CameraFrame::kFormatVyuy},
    {"bgr8", CameraFrame::kFormatBgr888Packed},
    {"rgb8", CameraFrame::kFormatRgb888Packed},
    {"rgb8_planar", CameraFrame::kFormatRgb888Planar},
    {"mono8", CameraFrame::kFormatMono8},
    {"mono16", CameraFrame::kFormatMono16},
    {"rgba8", CameraFrame::kFormatRgba8888Packed},
    {"bgra8", CameraFrame::kFormatBgra8888Packed},
    {"rgba8888", CameraFrame::kFormatRgba8888Packed},
    {"bgra8888", CameraFrame::kFormatBgra8888Packed},
    {"8uc1", CameraFrame::kFormatUint8C1},
    {"8uc2", CameraFrame::kFormatUint8C2},
    {"8uc3", CameraFrame::kFormatUint8C3},
    {"8uc4", CameraFrame::kFormatUint8C4},
    {"8sc1", CameraFrame::kFormatInt8C1},
    {"8sc2", CameraFrame::kFormatInt8C2},
    {"8sc3", CameraFrame::kFormatInt8C3},
    {"8sc4", CameraFrame::kFormatInt8C4},
    {"16uc1", CameraFrame::kFormatUint16C1},
    {"16uc2", CameraFrame::kFormatUint16C2},
    {"16uc3", CameraFrame::kFormatUint16C3},
    {"16uc4", CameraFrame::kFormatUint16C4},
    {"16sc1", CameraFrame::kFormatInt16C1},
    {"16sc2", CameraFrame::kFormatInt16C2},
    {"16sc3", CameraFrame::kFormatInt16C3},
    {"16sc4", CameraFrame::kFormatInt16C4},
    {"32sc1", CameraFrame::kFormatInt32C1},
    {"32sc2", CameraFrame::kFormatInt32C2},
    {"32sc3", CameraFrame::kFormatInt32C3},
    {"32sc4", CameraFrame::kFormatInt32C4},
    {"32fc1", CameraFrame::kFormatFloat32C1},
    {"32fc2", CameraFrame::kFormatFloat32C2},
    {"32fc3", CameraFrame::kFormatFloat32C3},
    {"32fc4", CameraFrame::kFormatFloat32C4},
    {"64fc1", CameraFrame::kFormatFloat64C1},
    {"64fc2", CameraFrame::kFormatFloat64C2},
    {"64fc3", CameraFrame::kFormatFloat64C3},
    {"64fc4", CameraFrame::kFormatFloat64C4},
    {"bayer_rggb8", CameraFrame::kFormatBayerRggb8},
    {"bayer_bggr8", CameraFrame::kFormatBayerBggr8},
    {"bayer_gbrg8", CameraFrame::kFormatBayerGbrg8},
    {"bayer_grbg8", CameraFrame::kFormatBayerGrbg8},
    {"bayer_rggb16", CameraFrame::kFormatBayerRggb16},
    {"bayer_bggr16", CameraFrame::kFormatBayerBggr16},
    {"bayer_gbrg16", CameraFrame::kFormatBayerGbrg16},
    {"bayer_grbg16", CameraFrame::kFormatBayerGrbg16},
    {"jpeg", CameraFrame::kFormatJpeg},
    {"jpg", CameraFrame::kFormatJpeg},
    {"png", CameraFrame::kFormatPng},
    {"mjpeg", CameraFrame::kFormatMjpeg},
    {"motion_jpeg", CameraFrame::kFormatMjpeg},
    {"h264", CameraFrame::kFormatH264},
    {"avc", CameraFrame::kFormatH264},
    {"h265", CameraFrame::kFormatH265},
    {"hevc", CameraFrame::kFormatH265},
    {"h266", CameraFrame::kFormatH266},
    {"vvc", CameraFrame::kFormatH266},
    {"av1", CameraFrame::kFormatAv1},
    {"webp", CameraFrame::kFormatWebp},
};

static constexpr CameraFrameFormatEncoding kCameraFrameCanonicalEncodings[] = {
    {"unknown", CameraFrame::kFormatUnknown},
    {"yuv420", CameraFrame::kFormatYuv420},
    {"yuv422", CameraFrame::kFormatYuv422},
    {"yuv444", CameraFrame::kFormatYuv444},
    {"nv12", CameraFrame::kFormatNv12},
    {"nv21", CameraFrame::kFormatNv21},
    {"yuyv", CameraFrame::kFormatYuyv},
    {"yvyu", CameraFrame::kFormatYvyu},
    {"uyvy", CameraFrame::kFormatUyvy},
    {"vyuy", CameraFrame::kFormatVyuy},
    {"bgr8", CameraFrame::kFormatBgr888Packed},
    {"rgb8", CameraFrame::kFormatRgb888Packed},
    {"rgb8_planar", CameraFrame::kFormatRgb888Planar},
    {"mono8", CameraFrame::kFormatMono8},
    {"mono16", CameraFrame::kFormatMono16},
    {"rgba8", CameraFrame::kFormatRgba8888Packed},
    {"bgra8", CameraFrame::kFormatBgra8888Packed},
    {"8UC1", CameraFrame::kFormatUint8C1},
    {"8UC2", CameraFrame::kFormatUint8C2},
    {"8UC3", CameraFrame::kFormatUint8C3},
    {"8UC4", CameraFrame::kFormatUint8C4},
    {"8SC1", CameraFrame::kFormatInt8C1},
    {"8SC2", CameraFrame::kFormatInt8C2},
    {"8SC3", CameraFrame::kFormatInt8C3},
    {"8SC4", CameraFrame::kFormatInt8C4},
    {"16UC1", CameraFrame::kFormatUint16C1},
    {"16UC2", CameraFrame::kFormatUint16C2},
    {"16UC3", CameraFrame::kFormatUint16C3},
    {"16UC4", CameraFrame::kFormatUint16C4},
    {"16SC1", CameraFrame::kFormatInt16C1},
    {"16SC2", CameraFrame::kFormatInt16C2},
    {"16SC3", CameraFrame::kFormatInt16C3},
    {"16SC4", CameraFrame::kFormatInt16C4},
    {"32SC1", CameraFrame::kFormatInt32C1},
    {"32SC2", CameraFrame::kFormatInt32C2},
    {"32SC3", CameraFrame::kFormatInt32C3},
    {"32SC4", CameraFrame::kFormatInt32C4},
    {"32FC1", CameraFrame::kFormatFloat32C1},
    {"32FC2", CameraFrame::kFormatFloat32C2},
    {"32FC3", CameraFrame::kFormatFloat32C3},
    {"32FC4", CameraFrame::kFormatFloat32C4},
    {"64FC1", CameraFrame::kFormatFloat64C1},
    {"64FC2", CameraFrame::kFormatFloat64C2},
    {"64FC3", CameraFrame::kFormatFloat64C3},
    {"64FC4", CameraFrame::kFormatFloat64C4},
    {"bayer_rggb8", CameraFrame::kFormatBayerRggb8},
    {"bayer_bggr8", CameraFrame::kFormatBayerBggr8},
    {"bayer_gbrg8", CameraFrame::kFormatBayerGbrg8},
    {"bayer_grbg8", CameraFrame::kFormatBayerGrbg8},
    {"bayer_rggb16", CameraFrame::kFormatBayerRggb16},
    {"bayer_bggr16", CameraFrame::kFormatBayerBggr16},
    {"bayer_gbrg16", CameraFrame::kFormatBayerGbrg16},
    {"bayer_grbg16", CameraFrame::kFormatBayerGrbg16},
    {"jpeg", CameraFrame::kFormatJpeg},
    {"h264", CameraFrame::kFormatH264},
    {"h265", CameraFrame::kFormatH265},
    {"mjpeg", CameraFrame::kFormatMjpeg},
    {"png", CameraFrame::kFormatPng},
    {"webp", CameraFrame::kFormatWebp},
    {"h266", CameraFrame::kFormatH266},
    {"av1", CameraFrame::kFormatAv1},
};

static uint8_t clamp_u8(int value) noexcept { return static_cast<uint8_t>(std::clamp(value, 0, 255)); }

static void yuv_to_rgb(uint8_t y, uint8_t u, uint8_t v, uint8_t* rgb) noexcept {
  const int c = static_cast<int>(y) - 16;
  const int d = static_cast<int>(u) - 128;
  const int e = static_cast<int>(v) - 128;

  rgb[0] = clamp_u8((298 * c + 409 * e + 128) >> 8);
  rgb[1] = clamp_u8((298 * c - 100 * d - 208 * e + 128) >> 8);
  rgb[2] = clamp_u8((298 * c + 516 * d + 128) >> 8);
}

static void yuv422_to_rgb(const uint8_t* src, uint8_t* dst, size_t count, CameraFrame::Format format) noexcept {
  const size_t y = (format == CameraFrame::kFormatYuyv || format == CameraFrame::kFormatYvyu) ? 0 : 1;
  const size_t u = (format == CameraFrame::kFormatYuyv || format == CameraFrame::kFormatUyvy) ? 1 - y : 3 - y;
  const size_t v = u ^ 2U;
  size_t i = 0;

#if defined(VLINK_ENABLE_SIMD) && (XSIMD_WITH_SSE2 || XSIMD_WITH_NEON) && !(defined(__clang__) && XSIMD_WITH_AVX2)
  using Batch = xsimd::batch<int16_t>;
  using ByteBatch = xsimd::batch<uint8_t>;

  if constexpr (Bytes::is_little_endian()) {
    for (; count - i >= Batch::size; i += Batch::size) {
      const auto pairs = xsimd::bitwise_cast<uint16_t>(ByteBatch::load_unaligned(src + i * 2));
      const auto c = xsimd::bitwise_cast<int16_t>(y ? pairs >> 8 : pairs & 255) - 16;
      const auto uv = xsimd::bitwise_cast<uint32_t>(y ? pairs & 255 : pairs >> 8);
      const auto first = xsimd::bitwise_cast<int16_t>((uv & 65535U) | (uv << 16)) - 128;
      const auto second = xsimd::bitwise_cast<int16_t>((uv >> 16) | (uv & 0xFFFF0000U)) - 128;
      const auto d = u < v ? first : second;
      const auto e = u < v ? second : first;

      const auto base = 74 * c;
      const auto carry = 2 * c + 128;
      const auto luma = base + (carry >> 2);
      const auto channel = [](Batch value) { return xsimd::min(xsimd::max(value >> 6, Batch(0)), Batch(255)); };
      uint8_t red[Batch::size];
      uint8_t green[Batch::size];
      uint8_t blue[Batch::size];
      channel(base + 102 * e + ((carry + e) >> 2)).store_unaligned(red);
      channel(luma - 25 * d - 52 * e).store_unaligned(green);
      channel(xsimd::sadd(luma, 129 * d)).store_unaligned(blue);

      for (size_t j = 0; j < Batch::size; ++j) {
        dst[(i + j) * 3] = red[j];
        dst[(i + j) * 3 + 1] = green[j];
        dst[(i + j) * 3 + 2] = blue[j];
      }
    }
  }
#endif

  for (; i < count; i += 2) {
    const auto* p = src + i * 2;
    yuv_to_rgb(p[y], p[u], p[v], dst + i * 3);
    yuv_to_rgb(p[y + 2], p[u], p[v], dst + i * 3 + 3);
  }
}

static void yuv444_to_rgb(const uint8_t* src, uint8_t* dst, size_t count, size_t pixels) noexcept {
  static constexpr int kShift = 22;
  static constexpr int kScale = 1 << kShift;
  static constexpr int kRound = kScale / 2 + 64;
  static constexpr int kRedV = (1402LL * kScale + 500) / 1000;
  static constexpr int kGreenU = (344136LL * kScale + 500000) / 1000000;
  static constexpr int kGreenV = (714136LL * kScale + 500000) / 1000000;
  static constexpr int kBlueU = (1772LL * kScale + 500) / 1000;

  size_t i = 0;

#if defined(VLINK_ENABLE_SIMD) && XSIMD_WITH_AVX2 && !defined(__clang__)
  using Batch = xsimd::make_sized_batch_t<int32_t, 8>;
  using Pack = xsimd::batch_constant<uint8_t, Batch::arch_type, 0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14, 0, 0, 0, 0, 16,
                                     17, 18, 20, 21, 22, 24, 25, 26, 28, 29, 30, 16, 16, 16, 16>;
  const auto channel = [](const Batch& value) { return xsimd::clip(value >> kShift, Batch(0), Batch(255)); };

  for (; count - i >= Batch::size; i += Batch::size) {
    const auto y = Batch::load_unaligned(src + i) * kScale + kRound;
    const auto u = Batch::load_unaligned(src + pixels + i) - 128;
    const auto v = Batch::load_unaligned(src + 2 * pixels + i) - 128;
    const auto r = channel(y + kRedV * v);
    const auto g = channel(y - kGreenU * u - kGreenV * v);
    const auto b = channel(y + kBlueU * u);

    const auto rgb = xsimd::bitwise_cast<uint8_t>(r | (g << 8) | (b << 16));
    uint8_t bytes[32];
    xsimd::swizzle(rgb, Pack{}).store_unaligned(bytes);
    std::memcpy(dst + 3 * i, bytes, 12);
    std::memcpy(dst + 3 * i + 12, bytes + 16, 12);
  }
#endif

  for (; i < count; ++i) {
    const int y = src[i] * kScale + kRound;
    const int u = src[pixels + i] - 128;
    const int v = src[2 * pixels + i] - 128;

    dst[3 * i] = clamp_u8((y + kRedV * v) >> kShift);
    dst[3 * i + 1] = clamp_u8((y - kGreenU * u - kGreenV * v) >> kShift);
    dst[3 * i + 2] = clamp_u8((y + kBlueU * u) >> kShift);
  }
}

static void bgr_to_rgb(const uint8_t* src, uint8_t* dst, size_t count) noexcept {
  size_t i = 0;

#if defined(VLINK_ENABLE_SIMD) && XSIMD_WITH_SSSE3 && !(defined(__clang__) && XSIMD_WITH_AVX2)
  using Batch = xsimd::make_sized_batch_t<uint8_t, 16>;
  using Order = xsimd::batch_constant<uint8_t, Batch::arch_type, 2, 1, 0, 5, 4, 3, 8, 7, 6, 11, 10, 9, 14, 13, 12, 15>;

  for (; count - i > 5; i += 5) {
    xsimd::swizzle(Batch::load_unaligned(src + i * 3), Order()).store_unaligned(dst + i * 3);
  }
#endif

  for (; i < count; ++i) {
    dst[i * 3] = src[i * 3 + 2];
    dst[i * 3 + 1] = src[i * 3 + 1];
    dst[i * 3 + 2] = src[i * 3];
  }
}

#if defined(VLINK_ENABLE_SIMD) && defined(__ANDROID__) && XSIMD_WITH_SSE2 && !XSIMD_WITH_AVX2
template <typename T>
static constexpr bool kGraySimd = std::is_integral_v<T>;
#else
template <typename T>
static constexpr bool kGraySimd = true;
#endif

static double read_gray_sample(const uint8_t* ptr, CameraFrame::Format base_format) noexcept {
  switch (base_format) {
    case CameraFrame::kFormatUint8C1:
      return static_cast<double>(*ptr);
    case CameraFrame::kFormatInt8C1:
      return static_cast<double>(static_cast<int8_t>(*ptr));
    case CameraFrame::kFormatInt16C1: {
      int16_t sample = 0;
      std::memcpy(&sample, ptr, sizeof(sample));
      return static_cast<double>(sample);
    }
    case CameraFrame::kFormatInt32C1: {
      int32_t sample = 0;
      std::memcpy(&sample, ptr, sizeof(sample));
      return static_cast<double>(sample);
    }
    case CameraFrame::kFormatFloat64C1: {
      double sample = 0.0;
      std::memcpy(&sample, ptr, sizeof(sample));
      return sample;
    }
    default:
      return 0.0;
  }
}

static bool normalize_gray_generic(const CameraFrame& frame, uint8_t* output, size_t stride, size_t channels,
                                   CameraFrame::Format base_format, size_t elem_size) noexcept {
  const int width = static_cast<int>(frame.width());
  const int height = static_cast<int>(frame.height());
  const size_t pixels = static_cast<size_t>(width) * height;
  const size_t pixel_stride = channels * elem_size;

  if VUNLIKELY (pixels > frame.size() / pixel_stride) {
    return false;
  }

  const auto* data = frame.data();
  double min_value = std::numeric_limits<double>::infinity();
  double max_value = -std::numeric_limits<double>::infinity();

  for (size_t i = 0; i < pixels; ++i) {
    const double value = read_gray_sample(data + i * pixel_stride, base_format);

    if VUNLIKELY (!std::isfinite(value)) {
      continue;
    }

    min_value = std::min(min_value, value);
    max_value = std::max(max_value, value);
  }

  if VUNLIKELY (min_value > max_value) {
    return false;
  }

  const double range = max_value - min_value;
  const bool use_half_scale = !std::isfinite(range);
  const double half_range = use_half_scale ? (max_value * 0.5 - min_value * 0.5) : range;

  for (int y = 0; y < height; ++y) {
    auto* dst = output + static_cast<size_t>(y) * stride;

    for (int x = 0; x < width; ++x) {
      const size_t index = static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x);
      const double value = read_gray_sample(data + index * pixel_stride, base_format);

      if VUNLIKELY (!std::isfinite(value)) {
        dst[x] = 0;
      } else if (half_range <= 0.0 || !std::isfinite(half_range)) {
        dst[x] = 128;
      } else {
        const double delta = use_half_scale ? (value * 0.5 - min_value * 0.5) : (value - min_value);
        dst[x] = static_cast<uint8_t>(delta / half_range * 255.0);
      }
    }
  }

  return true;
}

template <typename T>
static bool normalize_gray(const CameraFrame& frame, uint8_t* output, size_t stride, size_t channels) noexcept {
  const int width = static_cast<int>(frame.width());
  const int height = static_cast<int>(frame.height());
  const size_t pixels = static_cast<size_t>(width) * height;
  const size_t pixel_stride = channels * sizeof(T);

  if VUNLIKELY (pixels > frame.size() / pixel_stride) {
    return false;
  }

  const auto* data = frame.data();
  double min_value = std::numeric_limits<double>::infinity();
  double max_value = -std::numeric_limits<double>::infinity();
  size_t i = 0;

#if defined(VLINK_ENABLE_SIMD) && (XSIMD_WITH_SSE2 || XSIMD_WITH_NEON64)
  if constexpr (kGraySimd<T>) {
    if (pixel_stride == sizeof(T) && pixels >= xsimd::batch<T>::size) {
      using Batch = xsimd::batch<T>;
      Batch low(std::numeric_limits<T>::max());
      Batch high(std::numeric_limits<T>::lowest());

      for (; pixels - i >= Batch::size; i += Batch::size) {
        T samples[Batch::size];
        std::memcpy(samples, data + i * sizeof(T), sizeof(samples));
        const auto values = Batch::load_unaligned(samples);

        if constexpr (std::is_floating_point_v<T>) {
          const auto finite = xsimd::abs(values) <= std::numeric_limits<T>::max();
          low = xsimd::min(low, xsimd::select(finite, values, Batch(std::numeric_limits<T>::max())));
          high = xsimd::max(high, xsimd::select(finite, values, Batch(std::numeric_limits<T>::lowest())));
        } else {
          low = xsimd::min(low, values);
          high = xsimd::max(high, values);
        }
      }

      min_value = xsimd::reduce_min(low);
      max_value = xsimd::reduce_max(high);
    }
  }
#endif

  for (; i < pixels; ++i) {
    T sample{};
    std::memcpy(&sample, data + i * pixel_stride, sizeof(T));
    const auto value = static_cast<double>(sample);

    if constexpr (std::is_floating_point_v<T>) {
      if VUNLIKELY (!std::isfinite(value)) {
        continue;
      }
    }

    min_value = std::min(min_value, value);
    max_value = std::max(max_value, value);
  }

  if VUNLIKELY (min_value > max_value) {
    return false;
  }

  const double range = max_value - min_value;
  const bool use_half_scale = std::is_floating_point_v<T> && !std::isfinite(range);
  const double half_range = use_half_scale ? (max_value * 0.5 - min_value * 0.5) : range;

  for (int y = 0; y < height; ++y) {
    auto* dst = output + static_cast<size_t>(y) * stride;
    int x = 0;

#if defined(VLINK_ENABLE_SIMD) && (XSIMD_WITH_SSE2 || XSIMD_WITH_NEON64)
    if constexpr (kGraySimd<T>) {
      if (pixel_stride == sizeof(T) && !use_half_scale && range > 0.0) {
        using Batch = xsimd::batch<double>;
        constexpr int kBlock = static_cast<int>(Batch::size);

        for (; x <= width - kBlock; x += kBlock) {
          T samples[Batch::size];
          std::memcpy(samples, data + (static_cast<size_t>(y) * width + x) * sizeof(T), sizeof(samples));
          const auto values = Batch::load_unaligned(samples);
          auto normalized = (values - min_value) / range;

          if constexpr (std::is_floating_point_v<T>) {
            normalized = xsimd::select(xsimd::isfinite(values), normalized, Batch(0.0));
          }

          (normalized * 255.0).store_unaligned(dst + x);
        }
      }
    }
#endif

    for (; x < width; ++x) {
      T sample{};
      const size_t index = static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x);

      std::memcpy(&sample, data + index * pixel_stride, sizeof(T));

      const auto value = static_cast<double>(sample);

      if constexpr (std::is_floating_point_v<T>) {
        if VUNLIKELY (!std::isfinite(value)) {
          dst[x] = 0;
          continue;
        }
      }

      if (half_range <= 0.0 || (std::is_floating_point_v<T> && !std::isfinite(half_range))) {
        dst[x] = 128;
      } else {
        const double delta = use_half_scale ? (value * 0.5 - min_value * 0.5) : (value - min_value);
        dst[x] = static_cast<uint8_t>(delta / half_range * 255.0);
      }
    }
  }

  return true;
}

static int bayer_color(CameraFrame::Format format, int x, int y) noexcept {
  const int odd_x = x & 1;
  const int odd_y = y & 1;

  switch (format) {
    case CameraFrame::kFormatBayerRggb8:
    case CameraFrame::kFormatBayerRggb16:
      return odd_x + odd_y;
    case CameraFrame::kFormatBayerBggr8:
    case CameraFrame::kFormatBayerBggr16:
      return 2 - odd_x - odd_y;
    case CameraFrame::kFormatBayerGbrg8:
    case CameraFrame::kFormatBayerGbrg16:
      return 1 + odd_x - odd_y;
    default:
      return 1 + odd_y - odd_x;
  }
}

static uint8_t bayer_sample(const uint8_t* data, size_t index, bool is_16bit) noexcept {
  if (!is_16bit) {
    return data[index];
  }

  uint16_t value = 0;
  std::memcpy(&value, data + index * sizeof(uint16_t), sizeof(uint16_t));
  return static_cast<uint8_t>(value >> 8U);
}

static void bayer_to_rgb(const uint8_t* data, uint8_t* dst, CameraFrame::Format format, bool is_16bit, int width,
                         int height, int y) noexcept {
  const auto pixel = [data, dst, format, is_16bit, width, height, y](int x) {
    int sum[3] = {0, 0, 0};
    int count[3] = {0, 0, 0};

    for (int dy = -1; dy <= 1; ++dy) {
      const int yy = y + dy;

      if (yy < 0 || yy >= height) {
        continue;
      }

      for (int dx = -1; dx <= 1; ++dx) {
        const int xx = x + dx;

        if (xx < 0 || xx >= width) {
          continue;
        }

        const int color = bayer_color(format, xx, yy);
        const size_t index = static_cast<size_t>(yy) * static_cast<size_t>(width) + static_cast<size_t>(xx);
        sum[color] += bayer_sample(data, index, is_16bit);
        ++count[color];
      }
    }

    const size_t out = static_cast<size_t>(x) * 3U;
    dst[out + 0U] = count[0] > 0 ? static_cast<uint8_t>(sum[0] / count[0]) : 0;
    dst[out + 1U] = count[1] > 0 ? static_cast<uint8_t>(sum[1] / count[1]) : 0;
    dst[out + 2U] = count[2] > 0 ? static_cast<uint8_t>(sum[2] / count[2]) : 0;
  };

  int x = 0;

#if defined(VLINK_ENABLE_SIMD) && (XSIMD_WITH_SSE2 || XSIMD_WITH_NEON)
  using Batch = xsimd::make_sized_batch_t<uint16_t, 8>;
  using ByteBatch = xsimd::make_sized_batch_t<uint8_t, 16>;
  constexpr int kBlock = static_cast<int>(Batch::size);

  if VLIKELY (y > 0 && y + 1 < height && width >= kBlock + 2) {
    pixel(x++);

    const int odd = bayer_color(format, 1, y);
    const int row = odd == 1 ? bayer_color(format, 2, y) : odd;
    const Batch lanes = xsimd::make_iota_batch_constant<uint16_t, Batch::arch_type>().as_batch();
    const auto green = (lanes & Batch(1)) == Batch(odd == 1 ? 0 : 1);
    const auto load = [data, is_16bit](size_t index) {
      if (!is_16bit) {
        uint8_t bytes[ByteBatch::size]{};
        std::memcpy(bytes, data + index, Batch::size);
        const auto samples = ByteBatch::load_unaligned(bytes);
        const auto packed =
            Bytes::is_little_endian() ? xsimd::zip_lo(samples, ByteBatch(0)) : xsimd::zip_lo(ByteBatch(0), samples);
        return xsimd::bitwise_cast<uint16_t>(packed);
      }

      uint16_t values[Batch::size];
      std::memcpy(values, data + index * sizeof(uint16_t), sizeof(values));
      return Batch::load_unaligned(values) >> 8;
    };

    for (; x <= width - kBlock - 1; x += kBlock) {
      const size_t i = static_cast<size_t>(y) * width + x;
      const auto center = load(i);
      const auto horizontal = load(i - 1) + load(i + 1);
      const auto vertical = load(i - width) + load(i + width);
      const auto diagonal = load(i - width - 1) + load(i - width + 1) + load(i + width - 1) + load(i + width + 1);
      const auto a = xsimd::select(green, horizontal >> 1, center);
      const auto b = xsimd::select(green, vertical >> 1, diagonal >> 2);
      const auto g = xsimd::select(green, xsimd::mul_hi(center + diagonal, Batch(13108)), (horizontal + vertical) >> 2);

      for (size_t j = 0; j < Batch::size; ++j) {
        const size_t out = (static_cast<size_t>(x) + j) * 3;
        dst[out + row] = static_cast<uint8_t>(a.get(j));
        dst[out + 1] = static_cast<uint8_t>(g.get(j));
        dst[out + 2 - row] = static_cast<uint8_t>(b.get(j));
      }
    }
  }
#endif

  for (; x < width; ++x) {
    pixel(x);
  }
}

static bool check_image_output(const CameraFrame& frame, const uint8_t* output, size_t stride,
                               size_t channels) noexcept {
  constexpr size_t kMaxDimension = std::numeric_limits<int>::max();
  const size_t width = frame.width();
  const size_t height = frame.height();

  return output != nullptr && frame.data() != nullptr && width != 0 && height != 0 && width <= kMaxDimension &&
         height <= kMaxDimension && width <= frame.size() / height && width <= stride / channels &&
         stride <= std::numeric_limits<size_t>::max() / height;
}

// CameraFrame
CameraFrame::CameraFrame() noexcept { static_assert(sizeof(CameraFrame) == 80, "Sizeof must be 80 bytes."); }

CameraFrame::~CameraFrame() noexcept {
  if (is_owner_ && data_ && size_ != 0) {
    Bytes::bytes_free(data_, size_);
  }
}

CameraFrame::CameraFrame(const CameraFrame& target) noexcept { deep_copy(target); }

CameraFrame::CameraFrame(CameraFrame&& target) noexcept { move_copy(target); }

CameraFrame& CameraFrame::operator=(const CameraFrame& target) noexcept {
  if VUNLIKELY (this == &target) {
    return *this;
  }

  deep_copy(target);

  return *this;
}

CameraFrame& CameraFrame::operator=(CameraFrame&& target) noexcept {
  if VUNLIKELY (this == &target) {
    return *this;
  }

  move_copy(target);

  return *this;
}

bool CameraFrame::operator<<(const Bytes& bytes) noexcept {
  static constexpr size_t kMagicNumberBeginSize = sizeof(kMagicNumberBegin);
  static constexpr size_t kVersionSize = sizeof(kWireVersion);
  static constexpr size_t kMagicNumberEndSize = sizeof(kMagicNumberEnd);
  static constexpr size_t kSerializedOverhead =
      kMagicNumberBeginSize + kVersionSize + sizeof(CameraFrame) + kMagicNumberEndSize;

  if VUNLIKELY (!check_valid(bytes)) {
    return false;
  }

  if (is_owner_ && data_ && size_ != 0) {
    const auto current = reinterpret_cast<uintptr_t>(data_);
    const auto source = reinterpret_cast<uintptr_t>(bytes.data());

    if VUNLIKELY (source >= current && source - current < size_) {
      return false;
    }
  }

  const auto size_offset = reinterpret_cast<const uint8_t*>(&size_) - reinterpret_cast<const uint8_t*>(this);
  size_t wire_size = 0;
  std::memcpy(&wire_size, bytes.data() + kMagicNumberBeginSize + kVersionSize + size_offset, sizeof(wire_size));

  if VUNLIKELY (bytes.size() - kSerializedOverhead != wire_size) {
    clear();
    return false;
  }

  if (is_owner_ && data_ && size_ != 0) {
    Bytes::bytes_free(data_, size_);
  }

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wclass-memaccess"
#if __GNUC__ >= 11
#pragma GCC diagnostic ignored "-Wstringop-overread"
#endif
#endif

  auto* target_ptr = reinterpret_cast<uint8_t*>(this);

  std::memcpy(target_ptr, bytes.data() + kMagicNumberBeginSize + kVersionSize, sizeof(CameraFrame));

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

  data_ = const_cast<uint8_t*>(bytes.data() + kMagicNumberBeginSize + kVersionSize + sizeof(CameraFrame));
  is_owner_ = false;

  return true;
}

bool CameraFrame::operator>>(Bytes& bytes) const noexcept {
  static constexpr size_t kMagicNumberBeginSize = sizeof(kMagicNumberBegin);
  static constexpr size_t kVersionSize = sizeof(kWireVersion);
  static constexpr size_t kMagicNumberEndSize = sizeof(kMagicNumberEnd);
  static constexpr size_t kPayloadOffset = kMagicNumberBeginSize + kVersionSize + sizeof(CameraFrame);

  const size_t serialized_size = get_serialized_size();

  if VUNLIKELY (serialized_size < size_) {
    return false;
  }

  if (bytes.size() != serialized_size) {
    if VUNLIKELY (bytes.is_loaned()) {
      return false;
    }

    if (bytes.is_owner() && data_ && size_ != 0) {
      const auto current = reinterpret_cast<uintptr_t>(bytes.real_data());
      const auto source = reinterpret_cast<uintptr_t>(data_);

      if VUNLIKELY (source >= current && source - current < bytes.capacity() + bytes.offset()) {
        return false;
      }
    }

    if (bytes.is_owner() && bytes.offset() == 0U && bytes.capacity() >= serialized_size) {
      if VUNLIKELY (!bytes.resize(serialized_size)) {
        return false;
      }
    } else {
      bytes = Bytes::create(serialized_size);

      if VUNLIKELY (bytes.empty()) {
        return false;
      }
    }
  }

  if (data_ && size_ != 0 && data_ != bytes.data() + kPayloadOffset) {
    std::memmove(bytes.data() + kPayloadOffset, data_, size_);
  }

  std::memcpy(bytes.data(), &kMagicNumberBegin, kMagicNumberBeginSize);

  std::memcpy(bytes.data() + kMagicNumberBeginSize, &kWireVersion, kVersionSize);

  uint8_t* struct_base = bytes.data() + kMagicNumberBeginSize + kVersionSize;

  // NOLINTNEXTLINE(bugprone-undefined-memory-manipulation)
  std::memcpy(struct_base, this, sizeof(CameraFrame));

  const auto data_offset = reinterpret_cast<const uint8_t*>(&data_) - reinterpret_cast<const uint8_t*>(this);
  const size_t data_pointer_size = sizeof(data_);
  std::memset(struct_base + data_offset, 0, data_pointer_size);

  const auto is_owner_end =
      static_cast<size_t>(reinterpret_cast<const uint8_t*>(&is_owner_) - reinterpret_cast<const uint8_t*>(this)) +
      sizeof(is_owner_);
  const auto reserved_offset =
      static_cast<size_t>(reinterpret_cast<const uint8_t*>(&reserved_buf_) - reinterpret_cast<const uint8_t*>(this));

  if (reserved_offset > is_owner_end) {
    std::memset(struct_base + is_owner_end, 0, reserved_offset - is_owner_end);
  }

  std::memcpy(bytes.data() + kPayloadOffset + size_, &kMagicNumberEnd, kMagicNumberEndSize);

  return true;
}

bool CameraFrame::check_valid(const Bytes& bytes) noexcept {
  static constexpr size_t kMagicNumberBeginSize = sizeof(kMagicNumberBegin);
  static constexpr size_t kVersionSize = sizeof(kWireVersion);
  static constexpr size_t kMagicNumberEndSize = sizeof(kMagicNumberEnd);

  if VUNLIKELY (bytes.size() < kMagicNumberBeginSize + kVersionSize + sizeof(CameraFrame) + kMagicNumberEndSize) {
    return false;
  }

  uint32_t check_magic = 0;

  std::memcpy(&check_magic, bytes.begin(), kMagicNumberBeginSize);

  if VUNLIKELY (check_magic != kMagicNumberBegin) {
    return false;
  }

  uint32_t wire_version = 0;
  std::memcpy(&wire_version, bytes.data() + kMagicNumberBeginSize, kVersionSize);

  if VUNLIKELY (version_major(wire_version) != version_major(kWireVersion)) {
    return false;
  }

  std::memcpy(&check_magic, bytes.end() - kMagicNumberEndSize, kMagicNumberEndSize);

  if VUNLIKELY (check_magic != kMagicNumberEnd) {
    return false;
  }

  return true;
}

CameraFrame::Format CameraFrame::format_from_encoding(std::string_view encoding) noexcept {
  char normalized[64];
  const auto key = normalize_camera_encoding(encoding, normalized);

  if (key.empty()) {
    return kFormatUnknown;
  }

  for (const auto& item : kCameraFrameEncodingAliases) {
    if (key == item.name) {
      return item.format;
    }
  }

  return kFormatUnknown;
}

std::string_view CameraFrame::encoding_from_format(Format format) noexcept {
  for (const auto& item : kCameraFrameCanonicalEncodings) {
    if (format == item.format) {
      return item.name;
    }
  }

  return "unknown";
}

size_t CameraFrame::get_serialized_size() const noexcept {
  static constexpr size_t kMagicNumberBeginSize = sizeof(kMagicNumberBegin);
  static constexpr size_t kVersionSize = sizeof(kWireVersion);
  static constexpr size_t kMagicNumberEndSize = sizeof(kMagicNumberEnd);

  return kMagicNumberBeginSize + kVersionSize + sizeof(CameraFrame) + size_ + kMagicNumberEndSize;
}

bool CameraFrame::is_valid() const noexcept { return data_ != nullptr && size_ != 0; }

bool CameraFrame::convert_to_rgb888(uint8_t* output, size_t stride) const noexcept {
  const size_t row_size = static_cast<size_t>(width_) * 3U;

  if (stride == 0) {
    stride = row_size;
  }

  if VUNLIKELY (!check_image_output(*this, output, stride, 3U)) {
    return false;
  }

  const size_t pixels = static_cast<size_t>(width_) * height_;
  const bool packed_yuv = format_ >= kFormatYuyv && format_ <= kFormatVyuy;
  const bool bayer = format_ >= kFormatBayerRggb8 && format_ <= kFormatBayerGrbg16;
  const bool wide = format_ >= kFormatBayerRggb16;
  const size_t bayer_size = wide ? 2U : 1U;
  const size_t pixel_size = packed_yuv ? 2U : 3U;

  if VUNLIKELY ((packed_yuv && width_ % 2U != 0) || pixels > size_ / (bayer ? bayer_size : pixel_size)) {
    return false;
  }

  for (uint32_t y = 0; y < height_; ++y) {
    const size_t offset = static_cast<size_t>(y) * width_;
    auto* dst = output + y * stride;

    if (packed_yuv) {
      yuv422_to_rgb(data_ + offset * 2U, dst, width_, format_);
    } else if (bayer) {
      bayer_to_rgb(data_, dst, format_, wide, static_cast<int>(width_), static_cast<int>(height_), static_cast<int>(y));
    } else if (format_ == kFormatBgr888Packed) {
      bgr_to_rgb(data_ + offset * 3U, dst, width_);
    } else if (format_ == kFormatRgb888Packed) {
      std::memcpy(dst, data_ + offset * 3U, row_size);
    } else if (format_ == kFormatRgb888Planar) {
      const auto* r = data_ + offset;
      const auto* g = r + pixels;
      const auto* b = g + pixels;
      const size_t width = width_;

      for (size_t x = 0; x < width; ++x) {
        dst[x * 3] = r[x];
        dst[x * 3 + 1] = g[x];
        dst[x * 3 + 2] = b[x];
      }
    } else if (format_ == kFormatYuv444) {
      yuv444_to_rgb(data_ + offset, dst, width_, pixels);
    } else {
      return false;
    }
  }

  return true;
}

bool CameraFrame::convert_to_gray8(uint8_t* output, size_t stride) const noexcept {
  if (stride == 0) {
    stride = width_;
  }

  if VUNLIKELY (!check_image_output(*this, output, stride, 1U)) {
    return false;
  }

  if (format_ == kFormatMono8 || format_ == kFormatUint8C1) {
    for (size_t y = 0; y < height_; ++y) {
      std::memcpy(output + y * stride, data_ + y * width_, width_);
    }

    return true;
  }

  const auto format = format_ == kFormatMono16 ? kFormatUint16C1 : format_;

  if VUNLIKELY (format < kFormatUint8C1 || format > kFormatFloat64C4) {
    return false;
  }

  const size_t channels = (format - kFormatUint8C1) % 4U + 1U;

  switch (format - channels + 1U) {
    case kFormatUint8C1:
      return normalize_gray_generic(*this, output, stride, channels, kFormatUint8C1, sizeof(uint8_t));
    case kFormatInt8C1:
      return normalize_gray_generic(*this, output, stride, channels, kFormatInt8C1, sizeof(int8_t));
    case kFormatUint16C1:
      return normalize_gray<uint16_t>(*this, output, stride, channels);
    case kFormatInt16C1:
      return normalize_gray_generic(*this, output, stride, channels, kFormatInt16C1, sizeof(int16_t));
    case kFormatInt32C1:
      return normalize_gray_generic(*this, output, stride, channels, kFormatInt32C1, sizeof(int32_t));
    case kFormatFloat32C1:
      return normalize_gray<float>(*this, output, stride, channels);
    case kFormatFloat64C1:
      return normalize_gray_generic(*this, output, stride, channels, kFormatFloat64C1, sizeof(double));
    default:
      return false;
  }
}

bool CameraFrame::shallow_copy(const CameraFrame& target) noexcept {
  if VUNLIKELY (this == &target) {
    return false;
  }

  if (is_owner_ && data_ && size_ != 0) {
    const auto current = reinterpret_cast<uintptr_t>(data_);
    const auto source = reinterpret_cast<uintptr_t>(target.data_);

    if VUNLIKELY (source >= current && source - current < size_) {
      return false;
    }

    Bytes::bytes_free(data_, size_);
  }

  header = target.header;

  channel_ = target.channel_;
  height_ = target.height_;
  width_ = target.width_;
  freq_ = target.freq_;
  format_ = target.format_;
  stream_ = target.stream_;
  reserved_buf_ = target.reserved_buf_;
  is_owner_ = false;
  data_ = target.data_;
  size_ = target.size_;

  return true;
}

bool CameraFrame::deep_copy(const CameraFrame& target) noexcept {
  if VLIKELY (data_ && is_owner_ && target.data_ && size_ != 0 && size_ == target.size_) {
    const auto current = reinterpret_cast<uintptr_t>(data_);
    const auto source = reinterpret_cast<uintptr_t>(target.data_);

    if VUNLIKELY (source >= current && source - current < size_) {
      return false;
    }

    header = target.header;

    channel_ = target.channel_;
    height_ = target.height_;
    width_ = target.width_;
    freq_ = target.freq_;
    format_ = target.format_;
    stream_ = target.stream_;
    reserved_buf_ = target.reserved_buf_;

    std::memcpy(data_, target.data_, size_);

    return true;
  }

  if VUNLIKELY (!shallow_copy(target)) {
    return false;
  }

  if (data_ && size_ != 0) {
    auto* target_data = data_;
    data_ = Bytes::bytes_malloc(size_);

    if VUNLIKELY (!data_) {
      size_ = 0;
      return false;
    }

    std::memcpy(data_, target_data, size_);
    is_owner_ = true;
  } else {
    data_ = nullptr;
  }

  return true;
}

bool CameraFrame::move_copy(CameraFrame& target) noexcept {
  if VUNLIKELY (!shallow_copy(target)) {
    return false;
  }

  is_owner_ = target.is_owner_;

  target.channel_ = 0;
  target.height_ = 0;
  target.width_ = 0;
  target.freq_ = 0;
  target.format_ = kFormatUnknown;
  target.stream_ = kStreamUnknown;
  target.reserved_buf_ = 0;
  target.is_owner_ = false;
  target.data_ = nullptr;
  target.size_ = 0;

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wclass-memaccess"
#if __GNUC__ >= 11
#pragma GCC diagnostic ignored "-Wstringop-overread"
#endif
#endif

  std::memset(&target.header, 0, sizeof(header));

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

  return true;
}

bool CameraFrame::create(size_t _size) noexcept {
  if VUNLIKELY (_size == 0) {
    return false;
  }

  if (is_owner_ && data_ && size_ != 0) {
    if VLIKELY (size_ == _size) {
      return true;
    }

    Bytes::bytes_free(data_, size_);
  }

  data_ = Bytes::bytes_malloc(_size);

  if VUNLIKELY (!data_) {
    size_ = 0;
    is_owner_ = false;
    return false;
  }

  size_ = _size;
  is_owner_ = true;

  return true;
}

void CameraFrame::clear() noexcept {
  if (is_owner_ && data_ && size_ != 0) {
    Bytes::bytes_free(data_, size_);
  }

  channel_ = 0;
  height_ = 0;
  width_ = 0;
  freq_ = 0;
  format_ = kFormatUnknown;
  stream_ = kStreamUnknown;
  is_owner_ = false;
  data_ = nullptr;
  size_ = 0;

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wclass-memaccess"
#if __GNUC__ >= 11
#pragma GCC diagnostic ignored "-Wstringop-overread"
#endif
#endif

  std::memset(&header, 0, sizeof(header));

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
}

bool CameraFrame::shallow_copy(uint8_t* data, size_t size) noexcept {
  if VUNLIKELY (!data || size == 0) {
    return false;
  }

  if VUNLIKELY (data_ == data) {
    return false;
  }

  if (is_owner_ && data_ && size_ != 0) {
    const auto current = reinterpret_cast<uintptr_t>(data_);
    const auto source = reinterpret_cast<uintptr_t>(data);

    if VUNLIKELY (source >= current && source - current < size_) {
      return false;
    }

    Bytes::bytes_free(data_, size_);
  }

  is_owner_ = false;

  data_ = data;
  size_ = size;

  return true;
}

bool CameraFrame::deep_copy(uint8_t* data, size_t size) noexcept {
  if VUNLIKELY (!data || size == 0) {
    return false;
  }

  if (is_owner_) {
    if VUNLIKELY (!data_) {
      return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    const auto current = reinterpret_cast<uintptr_t>(data_);
    const auto source = reinterpret_cast<uintptr_t>(data);

    if VUNLIKELY (source >= current && source - current < size_) {
      return false;
    }

    if VUNLIKELY (size_ != size && !create(size)) {
      return false;
    }
  } else if VUNLIKELY (!create(size)) {
    return false;
  }

  std::memcpy(data_, data, size);

  return true;
}

bool CameraFrame::fill_data(uint8_t* data, size_t size) noexcept { return deep_copy(data, size); }

uint32_t CameraFrame::channel() const noexcept { return channel_; }

uint32_t CameraFrame::width() const noexcept { return width_; }

uint32_t CameraFrame::height() const noexcept { return height_; }

uint32_t CameraFrame::freq() const noexcept { return freq_; }

CameraFrame::Format CameraFrame::format() const noexcept { return format_; }

CameraFrame::Stream CameraFrame::stream() const noexcept { return stream_; }

const uint8_t* CameraFrame::data() const noexcept { return data_; }

size_t CameraFrame::size() const noexcept { return size_; }

bool CameraFrame::is_owner() const noexcept { return is_owner_; }

void CameraFrame::set_channel(uint32_t channel) noexcept { channel_ = channel; }

void CameraFrame::set_width(uint32_t width) noexcept { width_ = width; }

void CameraFrame::set_height(uint32_t height) noexcept { height_ = height; }

void CameraFrame::set_freq(uint32_t freq) noexcept { freq_ = freq; }

void CameraFrame::set_format(Format format) noexcept { format_ = format; }

void CameraFrame::set_stream(Stream stream) noexcept { stream_ = stream; }

}  // namespace zerocopy

}  // namespace vlink
