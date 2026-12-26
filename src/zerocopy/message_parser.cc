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

#include <vlink/base/helpers.h>
#include <vlink/base/name_detector.h>
#include <vlink/serializer.h>
#include <vlink/zerocopy/message_parser.h>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <limits>
#include <string_view>
#include <type_traits>
#include <utility>

namespace vlink {

namespace zerocopy {

template <typename T>
static T read_unaligned(const uint8_t* data) noexcept {
  T value{};
  std::memcpy(&value, data, sizeof(value));

  return value;
}

static float bits_to_float(uint32_t bits) noexcept {
  float value = 0.0F;
  std::memcpy(&value, &bits, sizeof(value));

  return value;
}

static bool parse_index(std::string_view path, std::string_view prefix, size_t& index,
                        std::string_view& remainder) noexcept {
  if VUNLIKELY (!Helpers::has_startwith(path, prefix) || path.size() <= prefix.size() || path[prefix.size()] != '[') {
    return false;
  }

  const size_t close = path.find(']', prefix.size() + 1);

  if VUNLIKELY (close == std::string_view::npos) {
    return false;
  }

  const char* first = path.data() + prefix.size() + 1;
  const char* last = path.data() + close;
  const auto result = std::from_chars(first, last, index);

  if VUNLIKELY (result.ec != std::errc() || result.ptr != last) {
    return false;
  }

  remainder = path.substr(close + 1);

  if (remainder.empty()) {
    return true;
  }

  if VUNLIKELY (!Helpers::has_startwith(remainder, ".") || remainder.size() == 1U) {
    return false;
  }

  remainder.remove_prefix(1);

  return true;
}

template <typename T>
static bool store_number(T value, MessageParser::Value& out) {
  if constexpr (std::is_floating_point_v<T>) {
    out = static_cast<double>(value);
  } else if constexpr (std::is_signed_v<T>) {
    out = static_cast<int64_t>(value);
  } else {
    out = static_cast<uint64_t>(value);
  }

  return true;
}

template <typename T>
static bool read_number(std::string_view path, std::string_view field, T value, MessageParser::Value& out) {
  if (path != field) {
    return false;
  }

  return store_number(value, out);
}

static bool read_string(std::string_view path, std::string_view field, std::string_view value,
                        MessageParser::Value& out) {
  if (path != field) {
    return false;
  }

  out = std::string(value);

  return true;
}

static double half_to_double(uint16_t value) noexcept {
  const uint32_t sign = static_cast<uint32_t>(value & 0x8000U) << 16U;

  uint32_t exponent = (value >> 10U) & 0x1FU;
  uint32_t mantissa = value & 0x03FFU;
  uint32_t bits = 0;

  if (exponent == 0) {
    if (mantissa == 0) {
      bits = sign;
    } else {
      exponent = 113U;

      while ((mantissa & 0x0400U) == 0) {
        mantissa <<= 1U;
        --exponent;
      }

      bits = sign | (exponent << 23U) | ((mantissa & 0x03FFU) << 13U);
    }
  } else if (exponent == 0x1FU) {
    bits = sign | 0x7F800000U | (mantissa << 13U);
  } else {
    bits = sign | ((exponent + 112U) << 23U) | (mantissa << 13U);
  }

  return static_cast<double>(bits_to_float(bits));
}

static bool header_value(const Header& header, std::string_view path, MessageParser::Value& out) {
  if (path == "header.frame_id") {
    out = std::string(header.frame_id_view());
    return true;
  }

  if (read_number(path, "header.seq", header.seq, out)) {
    return true;
  }

  if (read_number(path, "header.reserved", header.reserved, out)) {
    return true;
  }

  if (read_number(path, "header.time_meas", header.time_meas, out)) {
    return true;
  }

  if (read_number(path, "header.time_pub", header.time_pub, out)) {
    return true;
  }

  return false;
}

static bool object_value(const ObjectArray::Object& object, std::string_view field, MessageParser::Value& out) {
  if (field == "label") {
    out = std::string(object.label, strnlen(object.label, sizeof(object.label)));
    return true;
  }

  if (read_number(field, "yaw", object.yaw, out)) {
    return true;
  }

  if (read_number(field, "yaw_rate", object.yaw_rate, out)) {
    return true;
  }

  if (read_number(field, "score", object.score, out)) {
    return true;
  }

  if (read_number(field, "existence_probability", object.existence_probability, out)) {
    return true;
  }

  if (read_number(field, "class_id", object.class_id, out)) {
    return true;
  }

  if (read_number(field, "track_id", object.track_id, out)) {
    return true;
  }

  if (read_number(field, "age", object.age, out)) {
    return true;
  }

  if (read_number(field, "num_observations", object.num_observations, out)) {
    return true;
  }

  if (read_number(field, "motion_state", object.motion_state, out)) {
    return true;
  }

  if (read_number(field, "source_type", object.source_type, out)) {
    return true;
  }

  if (read_number(field, "subtype_id", object.subtype_id, out)) {
    return true;
  }

  if (read_number(field, "reserved_buf", object.reserved_buf, out)) {
    return true;
  }

  if (field == "reserved") {
    return store_number(object.reserved_buf, out);
  }

  static constexpr std::pair<std::string_view, uint8_t> kVectorFields[] = {
      {"position", 3}, {"size", 3}, {"velocity", 3}, {"acceleration", 3}, {"position_covariance", 6}};

  for (const auto& [name, count] : kVectorFields) {
    size_t component = 0;
    std::string_view tail;

    if (!parse_index(field, name, component, tail) || !tail.empty() || component >= count) {
      continue;
    }

    if (name == "position") {
      return store_number(object.position[component], out);
    }

    if (name == "size") {
      return store_number(object.size[component], out);
    }

    if (name == "velocity") {
      return store_number(object.velocity[component], out);
    }

    if (name == "acceleration") {
      return store_number(object.acceleration[component], out);
    }

    return store_number(object.position_covariance[component], out);
  }

  static constexpr std::pair<std::string_view, std::pair<std::string_view, size_t>> kAliases[] = {
      {"position_x", {"position", 0}},
      {"position_y", {"position", 1}},
      {"position_z", {"position", 2}},
      {"size_x", {"size", 0}},
      {"size_y", {"size", 1}},
      {"size_z", {"size", 2}},
      {"velocity_x", {"velocity", 0}},
      {"velocity_y", {"velocity", 1}},
      {"velocity_z", {"velocity", 2}},
      {"acceleration_x", {"acceleration", 0}},
      {"acceleration_y", {"acceleration", 1}},
      {"acceleration_z", {"acceleration", 2}}};

  for (const auto& [alias, target] : kAliases) {
    if (field != alias) {
      continue;
    }

    if (target.first == "position") {
      return store_number(object.position[target.second], out);
    }

    if (target.first == "size") {
      return store_number(object.size[target.second], out);
    }

    if (target.first == "velocity") {
      return store_number(object.velocity[target.second], out);
    }

    return store_number(object.acceleration[target.second], out);
  }

  return false;
}

static bool convert_numeric(const MessageParser::Value& value, double& out, bool* precision_loss) noexcept {
  bool loss = false;

  const auto* signed_number = std::get_if<int64_t>(&value);

  if (signed_number != nullptr) {
    constexpr int64_t kMaxExactInteger = INT64_C(1) << std::numeric_limits<double>::digits;
    loss = *signed_number > kMaxExactInteger || *signed_number < -kMaxExactInteger;
    out = static_cast<double>(*signed_number);
  } else {
    const auto* unsigned_number = std::get_if<uint64_t>(&value);

    if (unsigned_number != nullptr) {
      constexpr uint64_t kMaxExactInteger = UINT64_C(1) << std::numeric_limits<double>::digits;
      loss = *unsigned_number > kMaxExactInteger;
      out = static_cast<double>(*unsigned_number);
    } else {
      const auto* double_number = std::get_if<double>(&value);

      if (double_number != nullptr) {
        out = *double_number;
      } else {
        return false;
      }
    }
  }

  if (precision_loss != nullptr) {
    *precision_loss = loss;
  }

  return true;
}

static std::string_view normalize_collection(std::string_view collection) noexcept {
  if VLIKELY (collection == "data") {
    return collection;
  }

  if (collection == "objects" || collection == "points" || collection == "cells" || collection == "elements") {
    return "data";
  }

  return collection;
}

static MessageParser::ValueType point_value_type(uint8_t type, uint8_t size) noexcept {
  switch (type) {
    case PointCloud::kInt8Type:
    case PointCloud::kInt16Type:
    case PointCloud::kInt32Type:
    case PointCloud::kInt64Type:
      return MessageParser::ValueType::kInt64;
    case PointCloud::kBoolType:
    case PointCloud::kUint8Type:
    case PointCloud::kUint16Type:
    case PointCloud::kUint32Type:
    case PointCloud::kUint64Type:
      return MessageParser::ValueType::kUInt64;
    case PointCloud::kUnknownType:
      if (size == sizeof(uint8_t)) {
        return MessageParser::ValueType::kUInt64;
      }

      if (size == sizeof(int16_t)) {
        return MessageParser::ValueType::kInt64;
      }

      if (size == sizeof(float) || size == sizeof(double)) {
        return MessageParser::ValueType::kDouble;
      }

      return MessageParser::ValueType::kValueUnknown;
    default:
      return MessageParser::ValueType::kDouble;
  }
}

static size_t hash_point_field(std::string_view name) noexcept {
  size_t hash = sizeof(size_t) == sizeof(uint64_t) ? static_cast<size_t>(UINT64_C(14695981039346656037))
                                                   : static_cast<size_t>(UINT32_C(2166136261));
  const size_t prime = sizeof(size_t) == sizeof(uint64_t) ? static_cast<size_t>(UINT64_C(1099511628211))
                                                          : static_cast<size_t>(UINT32_C(16777619));
  for (const char character : name) {
    hash ^= static_cast<uint8_t>(character);
    hash *= prime;
  }

  return hash;
}

static MessageParser::ValueType tensor_value_type(uint8_t type) noexcept {
  switch (type) {
    case Tensor::kInt8:
    case Tensor::kInt16:
    case Tensor::kInt32:
    case Tensor::kInt64:
      return MessageParser::ValueType::kInt64;
    case Tensor::kBool:
    case Tensor::kUint8:
    case Tensor::kUint16:
    case Tensor::kUint32:
    case Tensor::kUint64:
      return MessageParser::ValueType::kUInt64;
    case Tensor::kFloat16:
    case Tensor::kBfloat16:
    case Tensor::kFloat32:
    case Tensor::kFloat64:
      return MessageParser::ValueType::kDouble;
    default:
      return MessageParser::ValueType::kValueUnknown;
  }
}

static size_t audio_element_size(uint8_t format) noexcept {
  switch (format) {
    case AudioFrame::kFormatPcmU8:
      return sizeof(uint8_t);
    case AudioFrame::kFormatPcmS16:
      return sizeof(int16_t);
    case AudioFrame::kFormatPcmS24:
      return 3;
    case AudioFrame::kFormatPcmS32:
      return sizeof(int32_t);
    case AudioFrame::kFormatPcmF32:
      return sizeof(float);
    default:
      return 0;
  }
}

// MessageParser
MessageParser::MessageParser(MessageParser&& target) noexcept
    : type_(target.type_),
      message_(std::move(target.message_)),
      reserved_(target.reserved_),
      point_fields_(std::move(target.point_fields_)),
      point_field_buckets_(std::move(target.point_field_buckets_)),
      point_field_next_(std::move(target.point_field_next_)) {
  target.clear();
}

MessageParser& MessageParser::operator=(MessageParser&& target) noexcept {
  if VUNLIKELY (this == &target) {
    return *this;
  }

  type_ = target.type_;
  message_ = std::move(target.message_);
  reserved_ = target.reserved_;
  point_fields_ = std::move(target.point_fields_);
  point_field_buckets_ = std::move(target.point_field_buckets_);
  point_field_next_ = std::move(target.point_field_next_);
  target.clear();

  return *this;
}

bool MessageParser::parse(std::string_view serialized_type, const Bytes& bytes) {
  return parse(detect_type(serialized_type), bytes);
}

bool MessageParser::parse(Type type, const Bytes& bytes) {
  if (type == Type::kPointCloud && type_ == Type::kPointCloud) {
    auto& cloud = std::get<PointCloud>(message_);
    const PointCloud::Protocol prev_protocol = cloud.protocol_;
    const bool prev_quantized = cloud.get_extent() != 0U;

    if VUNLIKELY (!Serializer::convert(bytes, cloud)) {
      clear();
      return false;
    }

    if VLIKELY (prev_quantized == (cloud.get_extent() != 0U) && prev_protocol.size_num == cloud.protocol_.size_num &&
                prev_protocol.type_num == cloud.protocol_.type_num &&
                std::memcmp(prev_protocol.names, cloud.protocol_.names, sizeof(prev_protocol.names)) == 0) {
      reserved_[0] = cloud.get_reserved();
      reserved_[1] = cloud.get_reserved2();
      reserved_[2] = cloud.get_reserved3();
      reserved_[3] = 0U;
      reserved_[4] = 0U;
      return true;
    }

    type_ = Type::kUnknown;
    reserved_.fill(0);
    point_fields_.clear();
    point_field_buckets_.clear();
    point_field_next_.clear();
  } else {
    clear();

    bool parsed = false;

    switch (type) {
      case Type::kRawData:
        parsed = Serializer::convert(bytes, message_.emplace<RawData>());
        break;

      case Type::kCameraFrame:
        parsed = Serializer::convert(bytes, message_.emplace<CameraFrame>());
        break;

      case Type::kPointCloud:
        parsed = Serializer::convert(bytes, message_.emplace<PointCloud>());
        break;

      case Type::kProxyData:
        parsed = Serializer::convert(bytes, message_.emplace<ProxyData>());
        break;

      case Type::kOccupancyGrid:
        parsed = Serializer::convert(bytes, message_.emplace<OccupancyGrid>());
        break;

      case Type::kTensor:
        parsed = Serializer::convert(bytes, message_.emplace<Tensor>());
        break;

      case Type::kObjectArray:
        parsed = Serializer::convert(bytes, message_.emplace<ObjectArray>());
        break;

      case Type::kAudioFrame:
        parsed = Serializer::convert(bytes, message_.emplace<AudioFrame>());
        break;
      case Type::kFastBuffer:
        parsed = FastBuffer::read_metadata(bytes, message_.emplace<FastBuffer::Metadata>());
        break;
      default:
        return false;
    }

    if VUNLIKELY (!parsed) {
      clear();
      return false;
    }
  }

  if (type == Type::kPointCloud) {
    const auto& message = std::get<PointCloud>(message_);
    PointCloud::KeyList keys = message.get_key_list();
    point_fields_.reserve(keys.size());

    size_t byte_offset = 0;

    for (size_t element_index = 0; element_index < keys.size(); ++element_index) {
      const auto& key = keys[element_index];
      Field field{key.name, point_value_type(key.type, key.size), key.type, key.size};
      field.is_bool = key.type == PointCloud::kBoolType;
      field.byte_offset = byte_offset;
      field.element_index = element_index;
      point_fields_.push_back(std::move(field));
      byte_offset += key.size;
    }

    size_t bucket_count = 1;

    while (bucket_count < point_fields_.size() * 2) {
      bucket_count <<= 1U;
    }

    constexpr auto kNoField = static_cast<size_t>(-1);

    point_field_buckets_.assign(bucket_count, kNoField);
    point_field_next_.assign(point_fields_.size(), kNoField);

    for (size_t i = point_fields_.size(); i-- > 0;) {
      const size_t bucket = hash_point_field(point_fields_[i].name) & (bucket_count - 1);
      point_field_next_[i] = point_field_buckets_[bucket];
      point_field_buckets_[bucket] = i;
    }
  }

  type_ = type;

  switch (type_) {
    case Type::kRawData:
      reserved_[0] = std::get<RawData>(message_).get_reserved();
      break;
    case Type::kCameraFrame:
      reserved_[0] = std::get<CameraFrame>(message_).get_reserved();
      break;
    case Type::kPointCloud:
      reserved_[0] = std::get<PointCloud>(message_).get_reserved();
      reserved_[1] = std::get<PointCloud>(message_).get_reserved2();
      reserved_[2] = std::get<PointCloud>(message_).get_reserved3();
      break;
    case Type::kProxyData:
      reserved_[0] = std::get<ProxyData>(message_).get_reserved();
      reserved_[1] = std::get<ProxyData>(message_).get_reserved2();
      break;
    case Type::kOccupancyGrid:
      reserved_[0] = std::get<OccupancyGrid>(message_).get_reserved();
      reserved_[1] = std::get<OccupancyGrid>(message_).get_reserved2();
      reserved_[2] = std::get<OccupancyGrid>(message_).get_reserved3();
      break;
    case Type::kTensor: {
      auto& tensor = std::get<Tensor>(message_);
      reserved_[0] = tensor.get_reserved();
      reserved_[1] = tensor.get_reserved2();
      reserved_[2] = tensor.get_reserved3();

      const auto rank = tensor.rank();

      if (rank != 0U && tensor.element_size() != 0U) {
        size_t count = 1U;
        size_t available = tensor.size() / tensor.element_size();
        const auto* shape = tensor.shape();
        const auto* strides = tensor.strides();
        bool valid_shape = true;

        for (uint8_t dim = 0U; dim < rank; ++dim) {
          if VUNLIKELY (shape[dim] == 0U || count > std::numeric_limits<size_t>::max() / shape[dim]) {
            valid_shape = false;
            break;
          }

          const uint64_t span = static_cast<uint64_t>(shape[dim] - 1U) * strides[dim];

          if VUNLIKELY (span >= available) {
            valid_shape = false;
            break;
          }

          count *= shape[dim];
          available -= static_cast<size_t>(span);
        }

        if VLIKELY (valid_shape) {
          bool row_major_contiguous = true;
          size_t expected_stride = 1U;

          for (uint8_t dim = rank; dim > 0U; --dim) {
            const size_t extent = shape[dim - 1U];

            if (extent > 1U) {
              if (strides[dim - 1U] != expected_stride) {
                row_major_contiguous = false;
                break;
              }

              expected_stride *= extent;
            }
          }

          reserved_[3] = count;
          reserved_[4] = row_major_contiguous ? 1U : 0U;
        }
      }

      break;
    }
    case Type::kObjectArray:
      reserved_[0] = std::get<ObjectArray>(message_).get_reserved();
      reserved_[1] = std::get<ObjectArray>(message_).get_reserved2();
      reserved_[2] = std::get<ObjectArray>(message_).get_reserved3();
      reserved_[3] = std::get<ObjectArray>(message_).get_reserved4();
      reserved_[4] = std::get<ObjectArray>(message_).get_reserved5();
      break;
    case Type::kAudioFrame:
      reserved_[0] = std::get<AudioFrame>(message_).get_reserved();
      reserved_[1] = std::get<AudioFrame>(message_).get_reserved2();
      break;
    default:
      break;
  }

  return true;
}

static MessageParser::ValueType value_type_of(const MessageParser::Value& value) noexcept {
  if (std::holds_alternative<int64_t>(value)) {
    return MessageParser::ValueType::kInt64;
  }

  if (std::holds_alternative<uint64_t>(value)) {
    return MessageParser::ValueType::kUInt64;
  }

  if (std::holds_alternative<double>(value)) {
    return MessageParser::ValueType::kDouble;
  }

  if (std::holds_alternative<std::string>(value)) {
    return MessageParser::ValueType::kString;
  }

  return MessageParser::ValueType::kBytes;
}

void MessageParser::clear() noexcept {
  type_ = Type::kUnknown;
  message_.emplace<std::monostate>();
  reserved_.fill(0);
  point_fields_.clear();
  point_field_buckets_.clear();
  point_field_next_.clear();
}

bool MessageParser::value(std::string_view path, Value& out) const {
  if (path.find('[') == std::string_view::npos) {
    return root_value(path, out);
  }

  size_t index = 0;
  std::string_view field;
  for (const std::string_view collection : {"data", "objects", "points", "cells", "elements", "shape", "strides"}) {
    if (parse_index(path, collection, index, field)) {
      return element_value(normalize_collection(collection), index, field, out);
    }
  }

  return root_value(path, out);
}

bool MessageParser::value(std::string_view collection, size_t index, std::string_view field, Value& out) const {
  return element_value(normalize_collection(collection), index, field, out);
}

bool MessageParser::value(std::string_view collection, size_t index, const Field& field, Value& out) const {
  collection = normalize_collection(collection);

  if (type_ == Type::kPointCloud) {
    if VUNLIKELY (collection != "data" || index >= get<PointCloud>()->size() ||
                  field.element_index >= point_fields_.size()) {
      return false;
    }

    const auto& cached = point_fields_[field.element_index];

    if VUNLIKELY (cached.name != field.name || cached.type != field.type || cached.native_type != field.native_type ||
                  cached.storage_size != field.storage_size || cached.byte_offset != field.byte_offset) {
      return false;
    }

    return point_value(index, cached, out);
  }

  if (type_ == Type::kTensor) {
    const auto& message = *get<Tensor>();

    if (collection == "data") {
      const ValueType expected_type = tensor_value_type(message.dtype());

      if VUNLIKELY (expected_type == ValueType::kValueUnknown || field.name != "value" || field.type != expected_type ||
                    field.native_type != message.dtype() || field.storage_size != message.element_size()) {
        return false;
      }

      return element_value(collection, index, field.name, out);
    }

    if (collection == "shape" || collection == "strides") {
      if VUNLIKELY (field.name != "value" || field.type != ValueType::kUInt64 || field.native_type != 0 ||
                    field.storage_size != 0) {
        return false;
      }

      return element_value(collection, index, field.name, out);
    }

    return false;
  }

  if (type_ == Type::kOccupancyGrid && collection == "data") {
    const auto& message = *get<OccupancyGrid>();
    ValueType expected_type = ValueType::kUInt64;

    switch (message.cell_type()) {
      case OccupancyGrid::kCellInt8:
        expected_type = ValueType::kInt64;
        break;
      case OccupancyGrid::kCellUint8:
      case OccupancyGrid::kCellUint16:
        expected_type = ValueType::kUInt64;
        break;
      case OccupancyGrid::kCellFloat32:
        expected_type = ValueType::kDouble;
        break;
      default:
        return false;
    }

    if VUNLIKELY (field.name != "value" || field.type != expected_type || field.native_type != message.cell_type() ||
                  field.storage_size != message.cell_size()) {
      return false;
    }

    return element_value(collection, index, field.name, out);
  }

  if (type_ == Type::kAudioFrame && collection == "data") {
    const auto& message = *get<AudioFrame>();
    ValueType expected_type = ValueType::kUInt64;
    uint16_t expected_size = 0;

    switch (message.format()) {
      case AudioFrame::kFormatPcmU8:
        expected_type = ValueType::kUInt64;
        expected_size = static_cast<uint16_t>(sizeof(uint8_t));
        break;
      case AudioFrame::kFormatPcmS16:
        expected_type = ValueType::kInt64;
        expected_size = static_cast<uint16_t>(sizeof(int16_t));
        break;
      case AudioFrame::kFormatPcmS24:
        expected_type = ValueType::kInt64;
        expected_size = 3;
        break;
      case AudioFrame::kFormatPcmS32:
        expected_type = ValueType::kInt64;
        expected_size = static_cast<uint16_t>(sizeof(int32_t));
        break;
      case AudioFrame::kFormatPcmF32:
        expected_type = ValueType::kDouble;
        expected_size = static_cast<uint16_t>(sizeof(float));
        break;
      default:
        return false;
    }

    if VUNLIKELY (field.name != "value" || field.type != expected_type || field.native_type != message.format() ||
                  field.storage_size != expected_size) {
      return false;
    }

    return element_value(collection, index, field.name, out);
  }

  if (type_ == Type::kObjectArray && collection == "data") {
    if VUNLIKELY (field.native_type != 0 || field.storage_size != 0) {
      return false;
    }

    Value parsed;

    if VUNLIKELY (!element_value(collection, index, field.name, parsed) || value_type_of(parsed) != field.type) {
      return false;
    }

    out = std::move(parsed);
    return true;
  }

  return false;
}

bool MessageParser::numeric(std::string_view path, double& out, bool* precision_loss) const {
  Value parsed;
  return value(path, parsed) && convert_numeric(parsed, out, precision_loss);
}

bool MessageParser::numeric(std::string_view collection, size_t index, std::string_view field, double& out,
                            bool* precision_loss) const {
  Value parsed;
  return value(collection, index, field, parsed) && convert_numeric(parsed, out, precision_loss);
}

bool MessageParser::numeric(std::string_view collection, size_t index, const Field& field, double& out,
                            bool* precision_loss) const {
  Value parsed;
  return value(collection, index, field, parsed) && convert_numeric(parsed, out, precision_loss);
}

bool MessageParser::text(std::string_view path, std::string& out) const {
  Value parsed;

  if VUNLIKELY (!value(path, parsed)) {
    return false;
  }

  auto* string = std::get_if<std::string>(&parsed);

  if VUNLIKELY (string == nullptr) {
    return false;
  }

  out = std::move(*string);

  return true;
}

bool MessageParser::text(std::string_view collection, size_t index, std::string_view field, std::string& out) const {
  Value parsed;

  if VUNLIKELY (!value(collection, index, field, parsed)) {
    return false;
  }

  auto* string = std::get_if<std::string>(&parsed);

  if VUNLIKELY (string == nullptr) {
    return false;
  }

  out = std::move(*string);

  return true;
}

size_t MessageParser::collection_size(std::string_view collection) const noexcept {
  collection = normalize_collection(collection);

  if (type_ == Type::kPointCloud && collection == "data") {
    return get<PointCloud>()->size();
  }

  if (type_ == Type::kObjectArray && collection == "data") {
    return get<ObjectArray>()->count();
  }

  if (type_ == Type::kOccupancyGrid && collection == "data") {
    const auto& message = *get<OccupancyGrid>();

    if VUNLIKELY (message.cell_size() == 0) {
      return 0;
    }

    const uint64_t payload_count = message.size() / message.cell_size();
    const uint64_t declared_count = static_cast<uint64_t>(message.width()) * message.height();
    return static_cast<size_t>(std::min(payload_count, declared_count));
  }

  if (type_ == Type::kTensor) {
    if (collection == "shape" || collection == "strides") {
      return get<Tensor>()->rank();
    }

    if (collection == "data") {
      return static_cast<size_t>(reserved_[3]);
    }
  }

  if (type_ == Type::kAudioFrame && collection == "data") {
    const auto& message = *get<AudioFrame>();
    const size_t element_size = audio_element_size(message.format());

    if VUNLIKELY (element_size == 0 || message.bit_depth() != element_size * 8U) {
      return 0;
    }

    return message.size() / element_size;
  }

  return 0;
}

std::vector<MessageParser::Field> MessageParser::fields() const {
  std::vector<Field> result;

  if VUNLIKELY (!valid()) {
    return result;
  }

  struct FieldDesc final {
    const char* name{nullptr};
    ValueType type{ValueType::kUInt64};
    uint16_t storage_size{0};
    EnumKind enum_kind{EnumKind::kEnumNone};
    uint8_t flags{0};
  };

  static constexpr uint8_t kFlagTime = 1U;
  static constexpr uint8_t kFlagBool = 2U;
  static constexpr uint8_t kFlagReserved = 4U;

  const auto append_descs = [&result](const FieldDesc* descs, size_t count) {
    for (size_t i = 0; i < count; ++i) {
      Field field{std::string(descs[i].name), descs[i].type};
      field.storage_size = descs[i].storage_size;
      field.enum_kind = descs[i].enum_kind;
      field.is_time = (descs[i].flags & kFlagTime) != 0U;
      field.is_bool = (descs[i].flags & kFlagBool) != 0U;
      field.is_reserved = (descs[i].flags & kFlagReserved) != 0U;
      result.push_back(std::move(field));
    }
  };

  static constexpr FieldDesc kHeaderFields[] = {
      {"header.frame_id", ValueType::kString, 0, EnumKind::kEnumNone, 0},
      {"header.seq", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"header.reserved", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"header.time_meas", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagTime},
      {"header.time_pub", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagTime},
  };
  static constexpr FieldDesc kRawDataFields[] = {
      {"size", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"reserved", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"data", ValueType::kBytes, 0, EnumKind::kEnumNone, 0},
  };
  static constexpr FieldDesc kFastBufferFields[] = {
      {"size", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"protocol", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"storage", ValueType::kUInt64, 0, EnumKind::kEnumFastBufferStorage, 0},
      {"memory_type", ValueType::kUInt64, 0, EnumKind::kEnumFastBufferMemory, 0},
      {"metadata_size", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"metadata", ValueType::kBytes, 0, EnumKind::kEnumNone, 0},
      {"reserved", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"reserved2", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
  };
  static constexpr FieldDesc kCameraFrameFields[] = {
      {"channel", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"height", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"width", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"freq", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"format", ValueType::kUInt64, 0, EnumKind::kEnumCameraFormat, 0},
      {"stream", ValueType::kUInt64, 0, EnumKind::kEnumCameraStream, 0},
      {"size", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"reserved", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"data", ValueType::kBytes, 0, EnumKind::kEnumNone, 0},
  };
  static constexpr FieldDesc kPointCloudFields[] = {
      {"size", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"pack_size", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"extent", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"downsample", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"vertical", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagBool},
      {"reserved_size", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"reserved", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"reserved2", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"reserved3", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"data", ValueType::kBytes, 0, EnumKind::kEnumNone, 0},
  };
  static constexpr FieldDesc kProxyDataFields[] = {
      {"control_id", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"mode", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"timestamp", ValueType::kInt64, 0, EnumKind::kEnumNone, 0},
      {"seq", ValueType::kInt64, 0, EnumKind::kEnumNone, 0},
      {"schema", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"url", ValueType::kString, 0, EnumKind::kEnumNone, 0},
      {"ser", ValueType::kString, 0, EnumKind::kEnumNone, 0},
      {"hostname", ValueType::kString, 0, EnumKind::kEnumNone, 0},
      {"size", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"reserved", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"reserved2", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"raw", ValueType::kBytes, 0, EnumKind::kEnumNone, 0},
  };
  static constexpr FieldDesc kOccupancyGridFields[] = {
      {"map_id", ValueType::kString, 0, EnumKind::kEnumNone, 0},
      {"width", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"height", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"channel", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"freq", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"valid_cell_count", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"default_value", ValueType::kInt64, static_cast<uint16_t>(sizeof(int32_t)), EnumKind::kEnumNone, 0},
      {"resolution", ValueType::kDouble, 0, EnumKind::kEnumNone, 0},
      {"origin_x", ValueType::kDouble, 0, EnumKind::kEnumNone, 0},
      {"origin_y", ValueType::kDouble, 0, EnumKind::kEnumNone, 0},
      {"origin_z", ValueType::kDouble, 0, EnumKind::kEnumNone, 0},
      {"origin_yaw", ValueType::kDouble, 0, EnumKind::kEnumNone, 0},
      {"value_min", ValueType::kDouble, 0, EnumKind::kEnumNone, 0},
      {"value_max", ValueType::kDouble, 0, EnumKind::kEnumNone, 0},
      {"occupied_threshold", ValueType::kDouble, 0, EnumKind::kEnumNone, 0},
      {"free_threshold", ValueType::kDouble, 0, EnumKind::kEnumNone, 0},
      {"cell_type", ValueType::kUInt64, 0, EnumKind::kEnumGridCellType, 0},
      {"cell_size", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"update_time_ns", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagTime},
      {"size", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"reserved", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"reserved2", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"reserved3", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"data", ValueType::kBytes, 0, EnumKind::kEnumNone, 0},
  };
  static constexpr FieldDesc kTensorFields[] = {
      {"name", ValueType::kString, 0, EnumKind::kEnumNone, 0},
      {"model_id", ValueType::kString, 0, EnumKind::kEnumNone, 0},
      {"layout", ValueType::kString, 0, EnumKind::kEnumNone, 0},
      {"dtype", ValueType::kUInt64, 0, EnumKind::kEnumTensorDataType, 0},
      {"device", ValueType::kUInt64, 0, EnumKind::kEnumTensorDevice, 0},
      {"rank", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"num_elements", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"element_size", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"batch_size", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"channel", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"freq", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"quant_zero_point", ValueType::kInt64, static_cast<uint16_t>(sizeof(int32_t)), EnumKind::kEnumNone, 0},
      {"quant_scale", ValueType::kDouble, 0, EnumKind::kEnumNone, 0},
      {"update_time_ns", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagTime},
      {"size", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"reserved", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"reserved2", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"reserved3", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"data", ValueType::kBytes, 0, EnumKind::kEnumNone, 0},
  };
  static constexpr FieldDesc kObjectArrayFields[] = {
      {"source_id", ValueType::kString, 0, EnumKind::kEnumNone, 0},
      {"channel", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"freq", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"count", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"pack_size", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"update_time_ns", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagTime},
      {"size", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"reserved", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"reserved2", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"reserved3", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"reserved4", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"reserved5", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"data", ValueType::kBytes, 0, EnumKind::kEnumNone, 0},
  };
  static constexpr FieldDesc kAudioFrameFields[] = {
      {"codec", ValueType::kString, 0, EnumKind::kEnumNone, 0},
      {"language", ValueType::kString, 0, EnumKind::kEnumNone, 0},
      {"channel", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"freq", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"sample_rate", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"num_samples", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"num_channels", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"bit_depth", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"bitrate", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"format", ValueType::kUInt64, 0, EnumKind::kEnumAudioFormat, 0},
      {"layout", ValueType::kUInt64, 0, EnumKind::kEnumAudioLayout, 0},
      {"duration_ns", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"update_time_ns", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagTime},
      {"size", ValueType::kUInt64, 0, EnumKind::kEnumNone, 0},
      {"reserved", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"reserved2", ValueType::kUInt64, 0, EnumKind::kEnumNone, kFlagReserved},
      {"data", ValueType::kBytes, 0, EnumKind::kEnumNone, 0},
  };

  const FieldDesc* body = nullptr;
  size_t body_count = 0;

  switch (type_) {
    case Type::kRawData:
      body = kRawDataFields;
      body_count = sizeof(kRawDataFields) / sizeof(FieldDesc);
      break;
    case Type::kFastBuffer:
      body = kFastBufferFields;
      body_count = sizeof(kFastBufferFields) / sizeof(FieldDesc);
      break;
    case Type::kCameraFrame:
      body = kCameraFrameFields;
      body_count = sizeof(kCameraFrameFields) / sizeof(FieldDesc);
      break;
    case Type::kPointCloud:
      body = kPointCloudFields;
      body_count = sizeof(kPointCloudFields) / sizeof(FieldDesc);
      break;
    case Type::kProxyData:
      body = kProxyDataFields;
      body_count = sizeof(kProxyDataFields) / sizeof(FieldDesc);
      break;
    case Type::kOccupancyGrid:
      body = kOccupancyGridFields;
      body_count = sizeof(kOccupancyGridFields) / sizeof(FieldDesc);
      break;
    case Type::kTensor:
      body = kTensorFields;
      body_count = sizeof(kTensorFields) / sizeof(FieldDesc);
      break;
    case Type::kObjectArray:
      body = kObjectArrayFields;
      body_count = sizeof(kObjectArrayFields) / sizeof(FieldDesc);
      break;
    case Type::kAudioFrame:
      body = kAudioFrameFields;
      body_count = sizeof(kAudioFrameFields) / sizeof(FieldDesc);
      break;
    default:
      break;
  }

  const size_t header_count = (type_ != Type::kProxyData) ? (sizeof(kHeaderFields) / sizeof(FieldDesc)) : 0U;
  result.reserve(header_count + body_count);

  if (header_count > 0U) {
    append_descs(kHeaderFields, header_count);
  }

  if (body_count > 0U) {
    append_descs(body, body_count);
  }

  return result;
}

std::vector<MessageParser::Field> MessageParser::element_fields(std::string_view collection) const {
  collection = normalize_collection(collection);

  if (type_ == Type::kPointCloud && collection == "data") {
    return point_fields_;
  }

  if (type_ == Type::kTensor && collection == "data") {
    const auto& message = *get<Tensor>();
    const ValueType value_type = tensor_value_type(message.dtype());

    if VUNLIKELY (value_type == ValueType::kValueUnknown) {
      return {};
    }

    Field field{"value", value_type, message.dtype(), message.element_size()};
    field.is_bool = message.dtype() == Tensor::kBool;
    return {std::move(field)};
  }

  if (type_ == Type::kTensor && (collection == "shape" || collection == "strides")) {
    return {{"value", ValueType::kUInt64}};
  }

  if (type_ == Type::kOccupancyGrid && collection == "data") {
    const auto& message = *get<OccupancyGrid>();

    switch (message.cell_type()) {
      case OccupancyGrid::kCellInt8:
        return {{"value", ValueType::kInt64, message.cell_type(), message.cell_size()}};
      case OccupancyGrid::kCellUint8:
      case OccupancyGrid::kCellUint16:
        return {{"value", ValueType::kUInt64, message.cell_type(), message.cell_size()}};
      case OccupancyGrid::kCellFloat32:
        return {{"value", ValueType::kDouble, message.cell_type(), message.cell_size()}};
      default:
        return {};
    }
  }

  if (type_ == Type::kAudioFrame && collection == "data") {
    const auto& message = *get<AudioFrame>();

    switch (message.format()) {
      case AudioFrame::kFormatPcmU8:
        return {{"value", ValueType::kUInt64, message.format(), static_cast<uint16_t>(sizeof(uint8_t))}};
      case AudioFrame::kFormatPcmS16:
        return {{"value", ValueType::kInt64, message.format(), static_cast<uint16_t>(sizeof(int16_t))}};
      case AudioFrame::kFormatPcmS24:
        return {{"value", ValueType::kInt64, message.format(), 3}};
      case AudioFrame::kFormatPcmS32:
        return {{"value", ValueType::kInt64, message.format(), static_cast<uint16_t>(sizeof(int32_t))}};
      case AudioFrame::kFormatPcmF32:
        return {{"value", ValueType::kDouble, message.format(), static_cast<uint16_t>(sizeof(float))}};
      default:
        return {};
    }
  }

  if (type_ == Type::kObjectArray && collection == "data") {
    return {{"label", ValueType::kString},
            {"position[0]", ValueType::kDouble},
            {"position[1]", ValueType::kDouble},
            {"position[2]", ValueType::kDouble},
            {"yaw", ValueType::kDouble},
            {"size[0]", ValueType::kDouble},
            {"size[1]", ValueType::kDouble},
            {"size[2]", ValueType::kDouble},
            {"yaw_rate", ValueType::kDouble},
            {"velocity[0]", ValueType::kDouble},
            {"velocity[1]", ValueType::kDouble},
            {"velocity[2]", ValueType::kDouble},
            {"score", ValueType::kDouble},
            {"acceleration[0]", ValueType::kDouble},
            {"acceleration[1]", ValueType::kDouble},
            {"acceleration[2]", ValueType::kDouble},
            {"existence_probability", ValueType::kDouble},
            {"position_covariance[0]", ValueType::kDouble},
            {"position_covariance[1]", ValueType::kDouble},
            {"position_covariance[2]", ValueType::kDouble},
            {"position_covariance[3]", ValueType::kDouble},
            {"position_covariance[4]", ValueType::kDouble},
            {"position_covariance[5]", ValueType::kDouble},
            {"class_id", ValueType::kUInt64},
            {"track_id", ValueType::kUInt64},
            {"age", ValueType::kUInt64},
            {"num_observations", ValueType::kUInt64},
            {"motion_state", ValueType::kUInt64},
            {"source_type", ValueType::kUInt64},
            {"subtype_id", ValueType::kUInt64},
            {"reserved", ValueType::kUInt64}};
  }

  return {};
}

static std::string format_integer(const MessageParser::Value& value, bool hex, uint16_t storage_size) {
  const auto* signed_value = std::get_if<int64_t>(&value);

  if (signed_value != nullptr) {
    if (!hex) {
      return std::to_string(*signed_value);
    }

    auto bits = static_cast<uint64_t>(*signed_value);

    if (storage_size > 0U && storage_size < sizeof(uint64_t)) {
      bits &= (uint64_t{1} << (storage_size * 8U)) - 1U;
    }

    return Helpers::format_hex_number(bits);
  }

  const auto* unsigned_value = std::get_if<uint64_t>(&value);

  if (unsigned_value != nullptr) {
    return hex ? Helpers::format_hex_number(*unsigned_value) : std::to_string(*unsigned_value);
  }

  const auto* double_value = std::get_if<double>(&value);

  if (double_value != nullptr) {
    return std::to_string(*double_value);
  }

  return {};
}

static std::string_view enum_label(MessageParser::EnumKind kind, uint64_t value) {
  switch (kind) {
    case MessageParser::EnumKind::kEnumCameraFormat:
      return NameDetector::get_enum(static_cast<CameraFrame::Format>(value));
    case MessageParser::EnumKind::kEnumCameraStream:
      return NameDetector::get_enum(static_cast<CameraFrame::Stream>(value));
    case MessageParser::EnumKind::kEnumGridCellType:
      return NameDetector::get_enum(static_cast<OccupancyGrid::CellType>(value));
    case MessageParser::EnumKind::kEnumTensorDataType:
      return NameDetector::get_enum(static_cast<Tensor::DataType>(value));
    case MessageParser::EnumKind::kEnumTensorDevice:
      return NameDetector::get_enum(static_cast<Tensor::Device>(value));
    case MessageParser::EnumKind::kEnumAudioFormat:
      return NameDetector::get_enum(static_cast<AudioFrame::Format>(value));
    case MessageParser::EnumKind::kEnumAudioLayout:
      return NameDetector::get_enum(static_cast<AudioFrame::Layout>(value));
    case MessageParser::EnumKind::kEnumFastBufferStorage:
      return NameDetector::get_enum(static_cast<FastBuffer::Storage>(value));
    case MessageParser::EnumKind::kEnumFastBufferMemory:
      return NameDetector::get_enum(static_cast<zerocopy::FastBuffer::MemoryType>(value));
    default:
      return {};
  }
}

static std::string format_scalar(const MessageParser& parser, const MessageParser::Field& field,
                                 const MessageFormatOptions& options) {
  MessageParser::Value value;

  if VUNLIKELY (!parser.value(field.name, value)) {
    return {};
  }

  const auto* text = std::get_if<std::string>(&value);

  if (text != nullptr) {
    return *text;
  }

  if (field.is_bool) {
    const auto* number = std::get_if<uint64_t>(&value);
    return number != nullptr && *number != 0 ? "true" : "false";
  }

  if (field.enum_kind != MessageParser::EnumKind::kEnumNone) {
    const auto* number = std::get_if<uint64_t>(&value);
    const uint64_t raw = number != nullptr ? *number : 0;

    if (options.enum_name) {
      const std::string_view label = enum_label(field.enum_kind, raw);

      if VLIKELY (!label.empty()) {
        return std::string(label);
      }
    }

    return format_integer(value, options.hex, field.storage_size);
  }

  if (field.is_time) {
    const auto* number = std::get_if<uint64_t>(&value);
    const uint64_t raw = number != nullptr ? *number : 0;

    if (options.date) {
      return Helpers::format_date(static_cast<int64_t>(raw));
    }

    return options.hex ? Helpers::format_hex_number(raw) : std::to_string(raw);
  }

  return format_integer(value, options.hex, field.storage_size);
}

static std::string format_pointcloud_protocol(const MessageParser& parser,
                                              const std::vector<MessageParser::Field>& fields) {
  uint64_t extent = 0;
  MessageParser::Value extent_value;

  if (parser.value("extent", extent_value)) {
    const auto* number = std::get_if<uint64_t>(&extent_value);

    if (number != nullptr) {
      extent = *number;
    }
  }

  std::string size_list;
  std::string name_list;
  std::string type_list;

  for (size_t i = 0; i < fields.size(); ++i) {
    if (i != 0) {
      size_list += ',';
      name_list += ',';
      type_list += ',';
    }

    const auto& field = fields[i];
    auto native_type = field.native_type;

    if (extent != 0 && i < 3 && native_type == PointCloud::kInt16Type && field.storage_size == sizeof(int16_t)) {
      native_type = PointCloud::kFloatType;
    }

    const auto type_name = PointCloud::type_name(native_type);
    size_list += std::to_string(field.storage_size);
    name_list += field.name;
    type_list += type_name.empty() ? "unknown" : type_name;
  }

  std::string result = "protocol {\n";
  result += "  size_list: " + size_list + "\n";
  result += "  name_list: " + name_list + "\n";
  result += "  type_list: " + type_list + "\n";
  result += "}\n";

  return result;
}

static std::string format_tensor_shape(const MessageParser& parser) {
  std::string shape = "[";
  const size_t count = parser.collection_size("shape");

  for (size_t d = 0; d < count; ++d) {
    if (d != 0) {
      shape += ", ";
    }

    MessageParser::Value value;

    if (parser.value("shape", d, std::string_view{}, value)) {
      const auto* number = std::get_if<uint64_t>(&value);

      if (number != nullptr) {
        shape += std::to_string(*number);
      }
    }
  }

  shape += ']';

  return "shape: " + shape + "\n";
}

static std::string format_pointcloud_points(const MessageParser& parser,
                                            const std::vector<MessageParser::Field>& fields,
                                            const MessageFormatOptions& options, bool* truncated) {
  const size_t total = parser.collection_size("data");
  const size_t count = std::min(total, options.max_elements);

  if (truncated != nullptr && total > options.max_elements) {
    *truncated = true;
  }

  std::string result;

  for (size_t i = 0; i < count; ++i) {
    result += "data[" + std::to_string(i) + "] {\n";

    for (const auto& field : fields) {
      MessageParser::Value value;
      std::string text;

      if (parser.value("data", i, field, value)) {
        if (field.is_bool) {
          const auto* number = std::get_if<uint64_t>(&value);
          text = number != nullptr && *number != 0 ? "true" : "false";
        } else {
          text = format_integer(value, options.hex, field.storage_size);
        }
      }

      result += "  " + field.name + ": " + text + "\n";
    }

    result += "}\n";
  }

  return result;
}

MessageParser::Type MessageParser::detect_type(std::string_view serialized_type) noexcept {
  static constexpr std::pair<std::string_view, Type> kTypes[] = {
      {"RawData", Type::kRawData},         {"CameraFrame", Type::kCameraFrame},     {"PointCloud", Type::kPointCloud},
      {"ProxyData", Type::kProxyData},     {"OccupancyGrid", Type::kOccupancyGrid}, {"Tensor", Type::kTensor},
      {"ObjectArray", Type::kObjectArray}, {"AudioFrame", Type::kAudioFrame},       {"FastBuffer", Type::kFastBuffer},
  };

  for (const auto& [name, type] : kTypes) {
    if (serialized_type == name) {
      return type;
    }

    if (serialized_type.size() <= name.size()) {
      continue;
    }

    const size_t offset = serialized_type.size() - name.size();
    const char separator = serialized_type[offset - 1];

    if ((separator == '.' || separator == ':' || separator == '/') && serialized_type.substr(offset) == name) {
      return type;
    }
  }

  return Type::kUnknown;
}

std::string_view MessageParser::type_name(Type type) noexcept {
  switch (type) {
    case Type::kRawData:
      return "RawData";
    case Type::kCameraFrame:
      return "CameraFrame";
    case Type::kPointCloud:
      return "PointCloud";
    case Type::kProxyData:
      return "ProxyData";
    case Type::kOccupancyGrid:
      return "OccupancyGrid";
    case Type::kTensor:
      return "Tensor";
    case Type::kObjectArray:
      return "ObjectArray";
    case Type::kAudioFrame:
      return "AudioFrame";
    case Type::kFastBuffer:
      return "FastBuffer";
    default:
      return {};
  }
}

bool MessageParser::root_value(std::string_view path, Value& out) const {
  if (Helpers::has_startwith(path, "header.")) {
    const Header* header = nullptr;
    switch (type_) {
      case Type::kRawData:
        header = &get<RawData>()->header;
        break;

      case Type::kCameraFrame:
        header = &get<CameraFrame>()->header;
        break;

      case Type::kPointCloud:
        header = &get<PointCloud>()->header;
        break;

      case Type::kOccupancyGrid:
        header = &get<OccupancyGrid>()->header;
        break;

      case Type::kTensor:
        header = &get<Tensor>()->header;
        break;

      case Type::kObjectArray:
        header = &get<ObjectArray>()->header;
        break;

      case Type::kAudioFrame:
        header = &get<AudioFrame>()->header;
        break;
      case Type::kFastBuffer:
        header = &get<FastBuffer::Metadata>()->header;
        break;
      default:
        break;
    }

    return header != nullptr && header_value(*header, path, out);
  }

  switch (type_) {
    case Type::kRawData: {
      const auto& message = *get<RawData>();

      if (read_number(path, "size", message.size(), out)) {
        return true;
      }

      if (read_number(path, "reserved", reserved_[0], out)) {
        return true;
      }

      if (path == "data") {
        out = Bytes::shallow_copy(message.data(), message.size());
        return true;
      }

      break;
    }

    case Type::kFastBuffer: {
      const auto& message = *get<FastBuffer::Metadata>();

      if (path == "metadata") {
        out = Bytes::shallow_copy(message.buffer.data(), message.buffer.size());
        return true;
      }

      return read_number(path, "size", message.size, out) || read_number(path, "protocol", message.protocol, out) ||
             read_number(path, "storage", message.storage, out) ||
             read_number(path, "memory_type", message.memory_type, out) ||
             read_number(path, "metadata_size", message.buffer.size(), out) ||
             read_number(path, "reserved", message.reserved[0], out) ||
             read_number(path, "reserved2", message.reserved[1], out);
    }

    case Type::kCameraFrame: {
      const auto& message = *get<CameraFrame>();

      if (read_number(path, "channel", message.channel(), out)) {
        return true;
      }

      if (read_number(path, "width", message.width(), out)) {
        return true;
      }

      if (read_number(path, "height", message.height(), out)) {
        return true;
      }

      if (read_number(path, "freq", message.freq(), out)) {
        return true;
      }

      if (read_number(path, "format", message.format(), out)) {
        return true;
      }

      if (read_number(path, "stream", message.stream(), out)) {
        return true;
      }

      if (read_number(path, "size", message.size(), out)) {
        return true;
      }

      if (read_number(path, "reserved", reserved_[0], out)) {
        return true;
      }

      if (path == "data") {
        out = Bytes::shallow_copy(message.data(), message.size());
        return true;
      }

      break;
    }

    case Type::kPointCloud: {
      const auto& message = *get<PointCloud>();

      if (read_number(path, "size", message.size(), out)) {
        return true;
      }

      if (read_number(path, "pack_size", message.pack_size(), out)) {
        return true;
      }

      if (read_number(path, "extent", message.get_extent(), out)) {
        return true;
      }

      if (read_number(path, "downsample", message.get_downsample(), out)) {
        return true;
      }

      if (read_number(path, "vertical", message.get_vertical(), out)) {
        return true;
      }

      if (read_number(path, "reserved_size", message.get_reserved_size(), out)) {
        return true;
      }

      if (read_number(path, "get_reserved_size", message.get_reserved_size(), out)) {
        return true;
      }

      if (read_number(path, "reserved", reserved_[0], out)) {
        return true;
      }

      if (read_number(path, "reserved2", reserved_[1], out)) {
        return true;
      }

      if (read_number(path, "reserved3", reserved_[2], out)) {
        return true;
      }

      if (path == "data") {
        out = Bytes::shallow_copy(message.get_internal_data(), message.size() * message.pack_size());
        return true;
      }

      break;
    }

    case Type::kProxyData: {
      const auto& message = *get<ProxyData>();

      if (read_number(path, "control_id", message.control_id(), out)) {
        return true;
      }

      if (read_number(path, "mode", message.mode(), out)) {
        return true;
      }

      if (read_number(path, "timestamp", message.timestamp(), out)) {
        return true;
      }

      if (read_number(path, "seq", message.seq(), out)) {
        return true;
      }

      if (read_number(path, "schema", message.schema(), out)) {
        return true;
      }

      if (read_number(path, "size", message.raw().size(), out)) {
        return true;
      }

      if (read_number(path, "raw.size", message.raw().size(), out)) {
        return true;
      }

      if (read_number(path, "reserved", reserved_[0], out)) {
        return true;
      }

      if (read_number(path, "reserved2", reserved_[1], out)) {
        return true;
      }

      if (read_string(path, "url", message.url(), out)) {
        return true;
      }

      if (read_string(path, "ser", message.ser(), out)) {
        return true;
      }

      if (read_string(path, "hostname", message.hostname(), out)) {
        return true;
      }

      if (path == "raw" || path == "data") {
        out = message.raw();
        return true;
      }

      break;
    }

    case Type::kOccupancyGrid: {
      const auto& message = *get<OccupancyGrid>();

      if (read_string(path, "map_id", message.map_id(), out)) {
        return true;
      }

      if (read_number(path, "channel", message.channel(), out)) {
        return true;
      }

      if (read_number(path, "freq", message.freq(), out)) {
        return true;
      }

      if (read_number(path, "width", message.width(), out)) {
        return true;
      }

      if (read_number(path, "height", message.height(), out)) {
        return true;
      }

      if (read_number(path, "resolution", message.resolution(), out)) {
        return true;
      }

      if (read_number(path, "origin_x", message.origin_x(), out)) {
        return true;
      }

      if (read_number(path, "origin_y", message.origin_y(), out)) {
        return true;
      }

      if (read_number(path, "origin_z", message.origin_z(), out)) {
        return true;
      }

      if (read_number(path, "origin_yaw", message.origin_yaw(), out)) {
        return true;
      }

      if (read_number(path, "cell_type", message.cell_type(), out)) {
        return true;
      }

      if (read_number(path, "cell_size", message.cell_size(), out)) {
        return true;
      }

      if (read_number(path, "default_value", message.default_value(), out)) {
        return true;
      }

      if (read_number(path, "value_min", message.value_min(), out)) {
        return true;
      }

      if (read_number(path, "value_max", message.value_max(), out)) {
        return true;
      }

      if (read_number(path, "occupied_threshold", message.occupied_threshold(), out)) {
        return true;
      }

      if (read_number(path, "free_threshold", message.free_threshold(), out)) {
        return true;
      }

      if (read_number(path, "valid_cell_count", message.valid_cell_count(), out)) {
        return true;
      }

      if (read_number(path, "update_time_ns", message.update_time_ns(), out)) {
        return true;
      }

      if (read_number(path, "size", message.size(), out)) {
        return true;
      }

      if (read_number(path, "reserved", reserved_[0], out)) {
        return true;
      }

      if (read_number(path, "reserved2", reserved_[1], out)) {
        return true;
      }

      if (read_number(path, "reserved3", reserved_[2], out)) {
        return true;
      }

      if (path == "data") {
        out = Bytes::shallow_copy(message.data(), message.size());
        return true;
      }

      break;
    }

    case Type::kTensor: {
      const auto& message = *get<Tensor>();

      if (read_string(path, "name", message.name(), out)) {
        return true;
      }

      if (read_string(path, "model_id", message.model_id(), out)) {
        return true;
      }

      if (read_string(path, "layout", message.layout(), out)) {
        return true;
      }

      if (read_number(path, "dtype", message.dtype(), out)) {
        return true;
      }

      if (read_number(path, "device", message.device(), out)) {
        return true;
      }

      if (read_number(path, "rank", message.rank(), out)) {
        return true;
      }

      if (read_number(path, "num_elements", message.num_elements(), out)) {
        return true;
      }

      if (read_number(path, "element_size", message.element_size(), out)) {
        return true;
      }

      if (read_number(path, "batch_size", message.batch_size(), out)) {
        return true;
      }

      if (read_number(path, "quant_scale", message.quant_scale(), out)) {
        return true;
      }

      if (read_number(path, "quant_zero_point", message.quant_zero_point(), out)) {
        return true;
      }

      if (read_number(path, "channel", message.channel(), out)) {
        return true;
      }

      if (read_number(path, "freq", message.freq(), out)) {
        return true;
      }

      if (read_number(path, "update_time_ns", message.update_time_ns(), out)) {
        return true;
      }

      if (read_number(path, "size", message.size(), out)) {
        return true;
      }

      if (read_number(path, "reserved", reserved_[0], out)) {
        return true;
      }

      if (read_number(path, "reserved2", reserved_[1], out)) {
        return true;
      }

      if (read_number(path, "reserved3", reserved_[2], out)) {
        return true;
      }

      if (path == "data") {
        out = Bytes::shallow_copy(message.data(), message.size());
        return true;
      }

      break;
    }

    case Type::kObjectArray: {
      const auto& message = *get<ObjectArray>();

      if (read_string(path, "source_id", message.source_id(), out)) {
        return true;
      }

      if (read_number(path, "channel", message.channel(), out)) {
        return true;
      }

      if (read_number(path, "freq", message.freq(), out)) {
        return true;
      }

      if (read_number(path, "count", message.count(), out)) {
        return true;
      }

      if (read_number(path, "pack_size", message.pack_size(), out)) {
        return true;
      }

      if (read_number(path, "size", static_cast<uint64_t>(message.count()) * message.pack_size(), out)) {
        return true;
      }

      if (read_number(path, "update_time_ns", message.update_time_ns(), out)) {
        return true;
      }

      if (read_number(path, "reserved", reserved_[0], out)) {
        return true;
      }

      if (read_number(path, "reserved2", reserved_[1], out)) {
        return true;
      }

      if (read_number(path, "reserved3", reserved_[2], out)) {
        return true;
      }

      if (read_number(path, "reserved4", reserved_[3], out)) {
        return true;
      }

      if (read_number(path, "reserved5", reserved_[4], out)) {
        return true;
      }

      if (path == "data") {
        out = Bytes::shallow_copy(message.data(), static_cast<size_t>(message.count()) * message.pack_size());
        return true;
      }

      break;
    }

    case Type::kAudioFrame: {
      const auto& message = *get<AudioFrame>();

      if (read_string(path, "codec", message.codec(), out)) {
        return true;
      }

      if (read_string(path, "language", message.language(), out)) {
        return true;
      }

      if (read_number(path, "channel", message.channel(), out)) {
        return true;
      }

      if (read_number(path, "freq", message.freq(), out)) {
        return true;
      }

      if (read_number(path, "sample_rate", message.sample_rate(), out)) {
        return true;
      }

      if (read_number(path, "num_samples", message.num_samples(), out)) {
        return true;
      }

      if (read_number(path, "num_channels", message.num_channels(), out)) {
        return true;
      }

      if (read_number(path, "bit_depth", message.bit_depth(), out)) {
        return true;
      }

      if (read_number(path, "bitrate", message.bitrate(), out)) {
        return true;
      }

      if (read_number(path, "format", message.format(), out)) {
        return true;
      }

      if (read_number(path, "layout", message.layout(), out)) {
        return true;
      }

      if (read_number(path, "duration_ns", message.duration_ns(), out)) {
        return true;
      }

      if (read_number(path, "update_time_ns", message.update_time_ns(), out)) {
        return true;
      }

      if (read_number(path, "size", message.size(), out)) {
        return true;
      }

      if (read_number(path, "reserved", reserved_[0], out)) {
        return true;
      }

      if (read_number(path, "reserved2", reserved_[1], out)) {
        return true;
      }

      if (path == "data") {
        out = Bytes::shallow_copy(message.data(), message.size());
        return true;
      }

      break;
    }

    default:
      break;
  }

  return false;
}

bool MessageParser::element_value(std::string_view collection, size_t index, std::string_view field, Value& out) const {
  if VUNLIKELY (index >= collection_size(collection)) {
    return false;
  }

  if (type_ == Type::kTensor) {
    const auto& message = *get<Tensor>();

    if (collection == "shape") {
      if VUNLIKELY (!field.empty() && field != "value") {
        return false;
      }

      return store_number(message.shape_at(static_cast<uint8_t>(index)), out);
    }

    if (collection == "strides") {
      if VUNLIKELY (!field.empty() && field != "value") {
        return false;
      }

      return store_number(message.stride_at(static_cast<uint8_t>(index)), out);
    }

    if (collection != "data" || (!field.empty() && field != "value")) {
      return false;
    }

    size_t offset = index;

    if VUNLIKELY (reserved_[4] == 0U) {
      const auto* shape = message.shape();
      const auto* strides = message.strides();
      offset = 0;

      for (auto dim = message.rank(); dim > 0 && index != 0; --dim) {
        const size_t extent = shape[dim - 1];
        offset += (index % extent) * strides[dim - 1];
        index /= extent;
      }
    }

    const uint8_t* data = message.data() + offset * message.element_size();
    switch (message.dtype()) {
      case Tensor::kBool:
        return store_number(read_unaligned<uint8_t>(data) != 0, out);
      case Tensor::kInt8:
        return store_number(read_unaligned<int8_t>(data), out);
      case Tensor::kUint8:
        return store_number(read_unaligned<uint8_t>(data), out);
      case Tensor::kInt16:
        return store_number(read_unaligned<int16_t>(data), out);
      case Tensor::kUint16:
        return store_number(read_unaligned<uint16_t>(data), out);
      case Tensor::kInt32:
        return store_number(read_unaligned<int32_t>(data), out);
      case Tensor::kUint32:
        return store_number(read_unaligned<uint32_t>(data), out);
      case Tensor::kInt64:
        return store_number(read_unaligned<int64_t>(data), out);
      case Tensor::kUint64:
        return store_number(read_unaligned<uint64_t>(data), out);
      case Tensor::kFloat16:
        out = half_to_double(read_unaligned<uint16_t>(data));
        return true;
      case Tensor::kBfloat16: {
        const uint32_t bits = static_cast<uint32_t>(read_unaligned<uint16_t>(data)) << 16U;
        out = static_cast<double>(bits_to_float(bits));
        return true;
      }

      case Tensor::kFloat32:
        return store_number(read_unaligned<float>(data), out);
      case Tensor::kFloat64:
        return store_number(read_unaligned<double>(data), out);
      default:
        return false;
    }
  }

  if (type_ == Type::kOccupancyGrid && collection == "data") {
    const auto& message = *get<OccupancyGrid>();

    if VUNLIKELY (!field.empty() && field != "value") {
      return false;
    }

    const uint8_t* data = message.data() + index * message.cell_size();

    switch (message.cell_type()) {
      case OccupancyGrid::kCellInt8:
        return store_number(read_unaligned<int8_t>(data), out);
      case OccupancyGrid::kCellUint8:
        return store_number(read_unaligned<uint8_t>(data), out);
      case OccupancyGrid::kCellUint16:
        return store_number(read_unaligned<uint16_t>(data), out);
      case OccupancyGrid::kCellFloat32:
        return store_number(read_unaligned<float>(data), out);
      default:
        return false;
    }
  }

  if (type_ == Type::kPointCloud && collection == "data") {
    if VUNLIKELY (point_field_buckets_.empty()) {
      return false;
    }

    constexpr auto kNoField = static_cast<size_t>(-1);
    size_t field_index = point_field_buckets_[hash_point_field(field) & (point_field_buckets_.size() - 1)];

    while (field_index != kNoField && point_fields_[field_index].name != field) {
      field_index = point_field_next_[field_index];
    }

    if VUNLIKELY (field_index == kNoField) {
      return false;
    }

    return point_value(index, point_fields_[field_index], out);
  }

  if (type_ == Type::kAudioFrame && collection == "data") {
    const auto& message = *get<AudioFrame>();

    if VUNLIKELY (!field.empty() && field != "value") {
      return false;
    }

    const size_t element_size = audio_element_size(message.format());
    const uint8_t* data = message.data() + index * element_size;

    switch (message.format()) {
      case AudioFrame::kFormatPcmU8:
        return store_number(read_unaligned<uint8_t>(data), out);
      case AudioFrame::kFormatPcmS16:
        return store_number(read_unaligned<int16_t>(data), out);
      case AudioFrame::kFormatPcmS24: {
        const int32_t magnitude = static_cast<int32_t>(read_unaligned<uint8_t>(data)) |
                                  (static_cast<int32_t>(read_unaligned<uint8_t>(data + 1)) << 8U) |
                                  (static_cast<int32_t>(read_unaligned<uint8_t>(data + 2)) << 16U);
        return store_number((magnitude ^ 0x800000) - 0x800000, out);
      }

      case AudioFrame::kFormatPcmS32:
        return store_number(read_unaligned<int32_t>(data), out);
      case AudioFrame::kFormatPcmF32:
        return store_number(read_unaligned<float>(data), out);
      default:
        return false;
    }
  }

  if (type_ != Type::kObjectArray || collection != "data") {
    return false;
  }

  const auto* object = get<ObjectArray>()->objects(static_cast<uint32_t>(index));

  if VLIKELY (object != nullptr) {
    return object_value(*object, field, out);
  }

  ObjectArray::Object aligned_copy{};

  if VUNLIKELY (!get<ObjectArray>()->get_value(static_cast<uint32_t>(index), aligned_copy)) {
    return false;
  }

  return object_value(aligned_copy, field, out);
}

bool MessageParser::point_value(size_t index, const Field& field, Value& out) const {
  const auto& message = *get<PointCloud>();

  if (message.get_extent() != 0 && field.element_index < 3) {
    if VUNLIKELY (field.storage_size != sizeof(int16_t) || field.byte_offset >= sizeof(int16_t) * 3) {
      return false;
    }

    double parsed = 0;

    if VUNLIKELY (!message.get_value(parsed, index, field.byte_offset)) {
      return false;
    }

    return store_number(parsed, out);
  }

  const auto read_typed = [&field, &message, index, &out](auto type_tag) -> bool {
    using TargetT = decltype(type_tag);

    if VUNLIKELY (field.storage_size != sizeof(TargetT)) {
      return false;
    }

    TargetT parsed{};

    if VUNLIKELY (!message.get_value(parsed, index, field.byte_offset)) {
      return false;
    }

    return store_number(parsed, out);
  };

  switch (field.native_type) {
    case PointCloud::kBoolType:
      return read_typed(bool{});
    case PointCloud::kInt8Type:
      return read_typed(int8_t{});
    case PointCloud::kUint8Type:
      return read_typed(uint8_t{});
    case PointCloud::kInt16Type:
      return read_typed(int16_t{});
    case PointCloud::kUint16Type:
      return read_typed(uint16_t{});
    case PointCloud::kInt32Type:
      return read_typed(int32_t{});
    case PointCloud::kUint32Type:
      return read_typed(uint32_t{});
    case PointCloud::kInt64Type:
      return read_typed(int64_t{});
    case PointCloud::kUint64Type:
      return read_typed(uint64_t{});
    case PointCloud::kFloatType:
      return read_typed(float{});
    case PointCloud::kDoubleType:
      return read_typed(double{});
    case PointCloud::kUnknownType:
      break;
    default:
      return false;
  }

  switch (field.storage_size) {
    case sizeof(uint8_t):
      return read_typed(uint8_t{});
    case sizeof(int16_t):
      return read_typed(int16_t{});
    case sizeof(float):
      return read_typed(float{});
    case sizeof(double):
      return read_typed(double{});
    default:
      return false;
  }
}

std::string format_message(const MessageParser& parser, const MessageFormatOptions& options, bool* truncated) {
  if (truncated != nullptr) {
    *truncated = false;
  }

  std::string result;

  if VUNLIKELY (!parser.valid()) {
    return result;
  }

  const auto fields = parser.fields();
  const bool is_point_cloud = parser.type() == MessageParser::Type::kPointCloud;
  const bool is_tensor = parser.type() == MessageParser::Type::kTensor;

  std::string header;

  size_t index = 0;

  for (; index < fields.size(); ++index) {
    const auto& field = fields[index];

    if (!Helpers::has_startwith(field.name, "header.")) {
      break;
    }

    if (field.is_reserved) {
      continue;
    }

    header += "  " + field.name.substr(std::string_view("header.").size()) + ": " +
              format_scalar(parser, field, options) + "\n";
  }

  if (!header.empty()) {
    result += "header {\n";
    result += header;
    result += "}\n";
  }

  std::vector<MessageParser::Field> point_fields;

  if (is_point_cloud) {
    point_fields = parser.element_fields("data");
    result += format_pointcloud_protocol(parser, point_fields);
  }

  for (; index < fields.size(); ++index) {
    const auto& field = fields[index];

    if (field.is_reserved) {
      continue;
    }

    if (field.type == MessageParser::ValueType::kBytes) {
      if (is_tensor) {
        result += format_tensor_shape(parser);
      }

      if (is_point_cloud) {
        if (options.expand_arrays) {
          result += format_pointcloud_points(parser, point_fields, options, truncated);
        }
      } else {
        result += field.name + ": {...}\n";
      }

      continue;
    }

    result += field.name + ": " + format_scalar(parser, field, options) + "\n";
  }

  return result;
}

}  // namespace zerocopy

}  // namespace vlink
