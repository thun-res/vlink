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

#include "./ffmpeg_decoder.h"

#include <vlink/base/condition_variable.h>
#include <vlink/base/elapsed_timer.h>
#include <vlink/base/logger.h>

#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <utility>
#include <vector>

#ifdef VLINK_ENABLE_VIEWER_FFMPEG

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/mem.h>
#include <libswscale/swscale.h>
}
#endif

[[maybe_unused]] static constexpr size_t kMaxTaskSize = 500U;

#ifdef VLINK_ENABLE_VIEWER_FFMPEG
static void free_frame_image_buffer(AVFrame* frame) {
  if (!frame || !frame->data[0]) {
    return;
  }

  av_freep(reinterpret_cast<void*>(&frame->data[0]));

  for (auto& data : frame->data) {
    data = nullptr;
  }

  for (auto& linesize : frame->linesize) {
    linesize = 0;
  }
}

static bool scale_size(int src, double scale, int& dst) {
  if VUNLIKELY (src <= 0 || scale <= 0.0 || !std::isfinite(scale)) {
    return false;
  }

  const double value = static_cast<double>(src) * scale;

  if VUNLIKELY (value > static_cast<double>(std::numeric_limits<int>::max())) {
    return false;
  }

  dst = static_cast<int>(value);

  if (dst < 1) {
    dst = 1;
  }

  return true;
}
#endif

struct FFmpegDecoder::Impl {
#ifdef VLINK_ENABLE_VIEWER_FFMPEG
  const AVCodec* codec{nullptr};
  AVCodecParserContext* parser_ctx{nullptr};
  AVCodecContext* codec_ctx{nullptr};
  SwsContext* sws_ctx{nullptr};
  AVFrame* in_frame{nullptr};
  AVFrame* out_frame{nullptr};
  AVFrame* hw_frame{nullptr};
  AVPacket* packet{nullptr};
  AVPixelFormat in_format{AV_PIX_FMT_NONE};
  AVPixelFormat out_format{AV_PIX_FMT_NONE};
#endif
  FFmpegDecoder::Config config;
  int src_width{0};
  int src_height{0};
  int out_width{0};
  int out_height{0};
  int64_t frame_num{0};
  size_t buffer_size{0};
  int64_t cost_cnt{0};
  int64_t cost_total{0};
  std::mutex cost_mtx;

  vlink::ElapsedTimer elapsed_timer;
  vlink::ElapsedTimer freq_timer;
  FFmpegDecoder::DataCallback image_callback;
  FFmpegDecoder::ErrorCallback error_callback;
  vlink::ConditionVariable cv;
  std::mutex mtx;
};

// FFmpegDecoder
FFmpegDecoder::FFmpegDecoder(const Config& config) : impl_(std::make_unique<Impl>()) {
  impl_->config = config;

  if (impl_->config.in_type == InType::kUnknown) {
    VLOG_W("FfmpegDecoder: Input type is unknown.");
  }

  if (impl_->config.out_type == OutType::kUnknown) {
    VLOG_W("FfmpegDecoder: Output type is unknown.");
  }

  if (impl_->config.width > 0 && impl_->config.height > 0) {
    impl_->out_width = impl_->config.width * impl_->config.scale;
    impl_->out_height = impl_->config.height * impl_->config.scale;
  }

  set_name("FFmpegDecoder");

  async_run();
}

FFmpegDecoder::~FFmpegDecoder() {
  quit(true);

  {
    std::lock_guard lock(impl_->mtx);
    impl_->cv.notify_all();
  }

  wait_for_quit();
}

bool FFmpegDecoder::is_valid() {
#ifdef VLINK_ENABLE_VIEWER_FFMPEG
  return true;
#else
  return false;
#endif
}

void FFmpegDecoder::register_handler(DataCallback&& callback) { impl_->image_callback = std::move(callback); }

void FFmpegDecoder::register_error_handler(ErrorCallback&& error_callback) {
  impl_->error_callback = std::move(error_callback);
}

void FFmpegDecoder::post_data(int channel, int64_t pts, const vlink::Bytes& raw_data) {
  if VUNLIKELY (raw_data.empty() || !raw_data.data() || !impl_->image_callback) {
    return;
  }

#ifdef VLINK_ENABLE_VIEWER_FFMPEG

  if VUNLIKELY (raw_data.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
    if (impl_->error_callback) {
      impl_->error_callback(channel, pts);
    }

    return;
  }

  const size_t input_size = raw_data.size();
  std::vector<uint8_t> input;
  input.reserve(input_size + AV_INPUT_BUFFER_PADDING_SIZE);
  input.insert(input.end(), raw_data.data(), raw_data.data() + input_size);
  input.resize(input_size + AV_INPUT_BUFFER_PADDING_SIZE, 0U);

  post_task([this, channel, pts, input = std::move(input), input_size]() mutable {
    if VUNLIKELY (!impl_->codec_ctx || !impl_->packet || !impl_->in_frame || !impl_->out_frame || !impl_->hw_frame) {
      if (impl_->error_callback) {
        impl_->error_callback(channel, pts);
      }

      return;
    }

    impl_->elapsed_timer.restart();

    size_t pos = 0;
    int ret = 0;

    while (pos < input_size) {
      const int chunk_size = static_cast<int>(input_size - pos);

      if (impl_->config.cache_frame && impl_->parser_ctx) {
        ret = av_parser_parse2(impl_->parser_ctx, impl_->codec_ctx, &impl_->packet->data, &impl_->packet->size,
                               input.data() + pos, chunk_size, pts, AV_NOPTS_VALUE, impl_->parser_ctx->cur_offset);

        if VUNLIKELY (ret < 0) {
          if (impl_->error_callback) {
            impl_->error_callback(channel, pts);
          }

          break;
        }

        pos += ret;

        if (impl_->packet->size == 0) {
          if (ret == 0) {
            break;
          }

          continue;
        }

        impl_->packet->pts = impl_->parser_ctx->pts;
      } else {
        av_packet_unref(impl_->packet);
        impl_->packet->pts = pts;
        impl_->packet->data = input.data() + pos;
        impl_->packet->size = chunk_size;

        if (impl_->config.in_type == InType::kPNG) {
          impl_->packet->flags |= AV_PKT_FLAG_KEY;
        }

        pos += impl_->packet->size;
      }

      ret = avcodec_send_packet(impl_->codec_ctx, impl_->packet);

      if VUNLIKELY (ret < 0) {
        if (impl_->error_callback) {
          impl_->error_callback(channel, pts);
        }

        continue;
      }

      AVFrame* src_frame = nullptr;

      while (avcodec_receive_frame(impl_->codec_ctx, impl_->in_frame) == 0) {
        src_frame = impl_->in_frame;

        if (impl_->in_frame->hw_frames_ctx) {
          av_frame_unref(impl_->hw_frame);
          ret = av_hwframe_transfer_data(impl_->hw_frame, impl_->in_frame, 0);

          if VUNLIKELY (ret != 0) {
            if (impl_->error_callback) {
              impl_->error_callback(channel, impl_->in_frame->pts);
            }

            continue;
          }

          src_frame = impl_->hw_frame;
        }

        const auto src_format = static_cast<AVPixelFormat>(src_frame->format);

        if (impl_->src_width != impl_->in_frame->width || impl_->src_height != impl_->in_frame->height ||
            impl_->in_format != src_format || !impl_->sws_ctx || !impl_->out_frame->data[0] ||
            impl_->buffer_size == 0) {
          const int src_width = impl_->in_frame->width;
          const int src_height = impl_->in_frame->height;

          int out_width = 0;
          int out_height = 0;

          if VUNLIKELY (!scale_size(src_width, impl_->config.scale, out_width) ||
                        !scale_size(src_height, impl_->config.scale, out_height)) {
            if (impl_->error_callback) {
              impl_->error_callback(channel, impl_->in_frame->pts);
            }

            continue;
          }

          const int buffer_size = av_image_get_buffer_size(impl_->out_format, out_width, out_height, 1);

          if VUNLIKELY (buffer_size <= 0) {
            if (impl_->error_callback) {
              impl_->error_callback(channel, impl_->in_frame->pts);
            }

            continue;
          }

          free_frame_image_buffer(impl_->out_frame);

          if VUNLIKELY (av_image_alloc(impl_->out_frame->data, impl_->out_frame->linesize, out_width, out_height,
                                       impl_->out_format, 1) < 0) {
            free_frame_image_buffer(impl_->out_frame);
            impl_->buffer_size = 0;

            if (impl_->error_callback) {
              impl_->error_callback(channel, impl_->in_frame->pts);
            }

            continue;
          }

          if (impl_->sws_ctx) {
            sws_freeContext(impl_->sws_ctx);
            impl_->sws_ctx = nullptr;
          }

          auto* sws_ctx = sws_getContext(src_width, src_height, src_format, out_width, out_height, impl_->out_format,
                                         SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);

          if VUNLIKELY (!sws_ctx) {
            free_frame_image_buffer(impl_->out_frame);
            impl_->buffer_size = 0;

            if (impl_->error_callback) {
              impl_->error_callback(channel, impl_->in_frame->pts);
            }

            continue;
          }

          impl_->src_width = src_width;
          impl_->src_height = src_height;
          impl_->in_format = src_format;
          impl_->out_width = out_width;
          impl_->out_height = out_height;
          impl_->buffer_size = static_cast<size_t>(buffer_size);
          impl_->sws_ctx = sws_ctx;
        }

        sws_scale(impl_->sws_ctx, src_frame->data, src_frame->linesize, 0, impl_->src_height, impl_->out_frame->data,
                  impl_->out_frame->linesize);

        impl_->freq_timer.start();

        double freq = av_q2d(impl_->codec_ctx->framerate);

        if (!std::isfinite(freq) || freq <= 0.0) {
          freq = 30.0;
        }

        const int64_t interval =
            static_cast<int64_t>(static_cast<double>(impl_->frame_num++) * 1000.0 / freq) - impl_->freq_timer.get();

        if (std::abs(interval) >= 200) {  // fps <= 5, reset
          impl_->frame_num = 0;
          impl_->freq_timer.restart();
        } else if (interval > 0) {
          std::unique_lock lock(impl_->mtx);
          impl_->cv.wait_for(lock, std::chrono::milliseconds(interval), [this]() { return is_ready_to_quit(); });
        }

        if VUNLIKELY (is_ready_to_quit()) {
          return;
        }

        auto cost = impl_->elapsed_timer.get();

        if VUNLIKELY (impl_->config.max_codec_time > 0 && cost > impl_->config.max_codec_time) {
          return;
        }

        {
          std::lock_guard cost_lock(impl_->cost_mtx);
          impl_->cost_total += cost;
          ++impl_->cost_cnt;
        }

        impl_->image_callback(channel, impl_->in_frame->pts, impl_->out_width, impl_->out_height,
                              impl_->out_frame->linesize[0],
                              vlink::Bytes::shallow_copy(impl_->out_frame->data[0], impl_->buffer_size));
      }
    }
  });
#else
  impl_->image_callback(channel, pts, 0, 0, 0, vlink::Bytes());
#endif
}

bool FFmpegDecoder::wait_for_idle(int ms, bool check) { return vlink::MessageLoop::wait_for_idle(ms, check); }

float FFmpegDecoder::get_average_decode_cost() {
  int64_t cost_cnt = 0;
  int64_t cost_total = 0;

  {
    std::lock_guard cost_lock(impl_->cost_mtx);
    cost_cnt = impl_->cost_cnt;
    cost_total = impl_->cost_total;
    impl_->cost_cnt = 0;
    impl_->cost_total = 0;
  }

  if (cost_cnt > 0) {
    return static_cast<float>(cost_total) / static_cast<float>(cost_cnt);
  }

  return -1.0F;
}

size_t FFmpegDecoder::get_max_task_count() const { return kMaxTaskSize; }

uint32_t FFmpegDecoder::get_max_elapsed_time() const { return impl_->config.max_elapsed_time; }

void FFmpegDecoder::on_begin() {
#ifdef VLINK_ENABLE_VIEWER_FFMPEG

  if VUNLIKELY (impl_->codec) {
    return;
  }

  static std::once_flag av_log_once;
  std::call_once(av_log_once, []() { av_log_set_level(AV_LOG_FATAL); });

  switch (impl_->config.in_type) {
    case InType::kJPG:
      impl_->in_format = AV_PIX_FMT_NONE;
      impl_->codec = avcodec_find_decoder(AV_CODEC_ID_MJPEG);
      break;
    case InType::kH264:
      impl_->in_format = AV_PIX_FMT_NONE;
      impl_->codec = avcodec_find_decoder(AV_CODEC_ID_H264);
      break;
    case InType::kH265:
      impl_->in_format = AV_PIX_FMT_NONE;
      impl_->codec = avcodec_find_decoder(AV_CODEC_ID_HEVC);
      break;
    case InType::kMPEG4:
      impl_->in_format = AV_PIX_FMT_NONE;
      impl_->codec = avcodec_find_decoder(AV_CODEC_ID_MPEG4);
      break;
    case InType::kAV1:
      impl_->in_format = AV_PIX_FMT_NONE;
      impl_->codec = avcodec_find_decoder(AV_CODEC_ID_AV1);
      break;
    case InType::kH266:
      impl_->in_format = AV_PIX_FMT_NONE;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(58, 100, 100)
      impl_->codec = avcodec_find_decoder(AV_CODEC_ID_VVC);
#else
      impl_->codec = nullptr;
#endif
      break;
    case InType::kPNG:
      impl_->in_format = AV_PIX_FMT_NONE;
      impl_->codec = avcodec_find_decoder(AV_CODEC_ID_PNG);
      break;
    case InType::kWEBP:
      impl_->in_format = AV_PIX_FMT_NONE;
      impl_->codec = avcodec_find_decoder(AV_CODEC_ID_WEBP);
      break;
    case InType::kYUV420:
      impl_->in_format = AV_PIX_FMT_YUV420P;
      impl_->codec = avcodec_find_decoder(AV_CODEC_ID_RAWVIDEO);
      break;
    case InType::kYUV422:
      impl_->in_format = AV_PIX_FMT_YUV422P;
      impl_->codec = avcodec_find_decoder(AV_CODEC_ID_RAWVIDEO);
      break;
    case InType::kYUV444:
      impl_->in_format = AV_PIX_FMT_YUV444P;
      impl_->codec = avcodec_find_decoder(AV_CODEC_ID_RAWVIDEO);
      break;
    case InType::kNV12:
      impl_->in_format = AV_PIX_FMT_NV12;
      impl_->codec = avcodec_find_decoder(AV_CODEC_ID_RAWVIDEO);
      break;
    case InType::kNV21:
      impl_->in_format = AV_PIX_FMT_NV21;
      impl_->codec = avcodec_find_decoder(AV_CODEC_ID_RAWVIDEO);
      break;
    case InType::kYUYV:
      impl_->in_format = AV_PIX_FMT_YUYV422;
      impl_->codec = avcodec_find_decoder(AV_CODEC_ID_RAWVIDEO);
      break;
    case InType::kYVYU:
      impl_->in_format = AV_PIX_FMT_YVYU422;
      impl_->codec = avcodec_find_decoder(AV_CODEC_ID_RAWVIDEO);
      break;
    case InType::kUYVY:
      impl_->in_format = AV_PIX_FMT_UYVY422;
      impl_->codec = avcodec_find_decoder(AV_CODEC_ID_RAWVIDEO);
      break;
    case InType::kBGR888:
      impl_->in_format = AV_PIX_FMT_BGR24;
      impl_->codec = avcodec_find_decoder(AV_CODEC_ID_RAWVIDEO);
      break;
    case InType::kRGB888:
      impl_->in_format = AV_PIX_FMT_RGB24;
      impl_->codec = avcodec_find_decoder(AV_CODEC_ID_RAWVIDEO);
      break;
    default:
      impl_->codec = avcodec_find_decoder(AV_CODEC_ID_MJPEG);
      return;
  }

  if (impl_->config.out_type == OutType::kBGR888) {
    impl_->out_format = AV_PIX_FMT_BGR24;
  } else if (impl_->config.out_type == OutType::kRGB888) {
    impl_->out_format = AV_PIX_FMT_RGB24;
  }

  if VUNLIKELY (!impl_->codec) {
    VLOG_W("FfmpegDecoder: avcodec_find_decoder error.");
    return;
  }

  if (impl_->codec->id == AV_CODEC_ID_RAWVIDEO) {
    if VUNLIKELY (impl_->config.width <= 0 || impl_->config.height <= 0) {
      VLOG_W("FfmpegDecoder: Raw video must set width and height.");
      return;
    }
  } else {
    impl_->parser_ctx = av_parser_init(impl_->codec->id);

    const bool parser_required =
        impl_->config.cache_frame && impl_->config.in_type != InType::kPNG && impl_->config.in_type != InType::kWEBP;

    if VUNLIKELY (!impl_->parser_ctx && parser_required) {
      VLOG_W("FfmpegDecoder: av_parser_init error.");
      return;
    }
  }

  impl_->codec_ctx = avcodec_alloc_context3(impl_->codec);

  if VUNLIKELY (!impl_->codec_ctx) {
    VLOG_W("FfmpegDecoder: avcodec_alloc_context3 error.");
    return;
  }

  impl_->codec_ctx->strict_std_compliance = FF_COMPLIANCE_UNOFFICIAL;
  impl_->codec_ctx->pix_fmt = impl_->in_format;
  impl_->codec_ctx->width = impl_->config.width;
  impl_->codec_ctx->height = impl_->config.height;
  impl_->codec_ctx->pkt_timebase = {1, AV_TIME_BASE};

  if (impl_->config.use_hard_codec) {
    AVHWDeviceType type = AV_HWDEVICE_TYPE_NONE;
    AVBufferRef* hw_device_ctx = nullptr;
    for (;;) {
      type = av_hwdevice_iterate_types(type);

      if (type == AV_HWDEVICE_TYPE_NONE) {
        break;
      }

      if (type == AV_HWDEVICE_TYPE_VDPAU) {
        continue;
      }

      if (av_hwdevice_ctx_create(&hw_device_ctx, type, nullptr, nullptr, 0) == 0) {
        break;
      } else {
        hw_device_ctx = nullptr;
      }
    }

    if VLIKELY (hw_device_ctx) {
      // VLOG_I("FFmpeg hw codec: ", av_hwdevice_get_type_name(type));
      impl_->codec_ctx->hw_device_ctx = av_buffer_ref(hw_device_ctx);
      av_buffer_unref(&hw_device_ctx);
    }
  }

  if VUNLIKELY (avcodec_open2(impl_->codec_ctx, impl_->codec, nullptr) < 0) {
    VLOG_W("FfmpegDecoder: avcodec_open2 error.");
    return;
  }

  impl_->in_frame = av_frame_alloc();

  impl_->out_frame = av_frame_alloc();

  impl_->hw_frame = av_frame_alloc();

  impl_->packet = av_packet_alloc();

  if VUNLIKELY (!impl_->in_frame || !impl_->out_frame || !impl_->hw_frame || !impl_->packet) {
    VLOG_W("FfmpegDecoder: av_frame_alloc or av_packet_alloc error.");
    return;
  }
#endif

  vlink::MessageLoop::on_begin();
}

void FFmpegDecoder::on_end() {
#ifdef VLINK_ENABLE_VIEWER_FFMPEG

  if VLIKELY (impl_->packet) {
    av_packet_free(&impl_->packet);
  }

  if VLIKELY (impl_->in_frame) {
    av_frame_free(&impl_->in_frame);
  }

  if VLIKELY (impl_->out_frame) {
    free_frame_image_buffer(impl_->out_frame);

    av_frame_free(&impl_->out_frame);
  }

  if VLIKELY (impl_->hw_frame) {
    av_frame_free(&impl_->hw_frame);
  }

  if VLIKELY (impl_->sws_ctx) {
    sws_freeContext(impl_->sws_ctx);
  }

  if VLIKELY (impl_->codec_ctx) {
    avcodec_free_context(&impl_->codec_ctx);
  }

  if VLIKELY (impl_->parser_ctx) {
    av_parser_close(impl_->parser_ctx);
  }

  impl_->codec = nullptr;
  impl_->parser_ctx = nullptr;
  impl_->codec_ctx = nullptr;
  impl_->sws_ctx = nullptr;
  impl_->in_frame = nullptr;
  impl_->out_frame = nullptr;
  impl_->hw_frame = nullptr;
  impl_->packet = nullptr;
#endif

  vlink::MessageLoop::on_end();
}

#ifdef VLINK_VERSION_CHECK
void FFmpegDecoder::on_task_timeout(Callback&& callback, uint32_t elapsed_time) {
#else
void FFmpegDecoder::on_task_timeout(const Callback& callback, uint32_t elapsed_time) {
#endif
  (void)callback;
  (void)elapsed_time;
}
