/*
 * Copyright (C) 2027 by Thun Lu. All rights reserved.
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

#include "./parse_extract.h"

#include <vlink/base/helpers.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "./parse_path.h"

#ifdef VLINK_HAS_PROTOBUF_COMPILER

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcpp"
#endif

#ifdef VLINK_HAS_FBS_COMPILER
#include <flatbuffers/reflection.h>
#endif

#include <google/protobuf/compiler/importer.h>
#include <google/protobuf/descriptor.h>
#include <google/protobuf/message.h>
#include <google/protobuf/reflection.h>
#include <google/protobuf/text_format.h>

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

static constexpr int kMaxSchemaImportDepth = 100;
static constexpr size_t kMaxSchemaDirEntries = 1000;

void import_protos(google::protobuf::compiler::Importer* importer, const std::filesystem::path& root_dir,
                   const std::filesystem::path& sub_dir, const google::protobuf::DescriptorPool*& pool, int depth) {
  if VUNLIKELY (depth >= kMaxSchemaImportDepth) {
    return;
  }

  std::vector<std::filesystem::directory_entry> file_list;

  try {
    for (const auto& entry : std::filesystem::directory_iterator(sub_dir)) {
      if VUNLIKELY (file_list.size() >= kMaxSchemaDirEntries) {
        break;
      }

      file_list.emplace_back(entry);
    }
  } catch (std::filesystem::filesystem_error&) {
    return;
  }

  if VUNLIKELY (file_list.empty()) {
    return;
  }

  for (const auto& file : file_list) {
    try {
      if (file.is_regular_file() && file.path().extension() == ".proto") {
#ifdef _WIN32
        auto relative_path = vlink::Helpers::path_to_string(std::filesystem::relative(file.path(), root_dir));
        std::replace(relative_path.begin(), relative_path.end(), '\\', '/');
#else
        auto relative_path = std::filesystem::relative(file.path(), root_dir).string();
#endif

        const auto* ptr = importer->Import(relative_path);

        if VLIKELY (ptr) {
          pool = ptr->pool();
        }
      } else if (!file.is_symlink() && file.is_directory()) {
        import_protos(importer, root_dir, file.path(), pool, depth + 1);
      }
    } catch (std::filesystem::filesystem_error&) {
      continue;
    }
  }
}

static bool proto_field_has_presence(const google::protobuf::FieldDescriptor* field) {
#if GOOGLE_PROTOBUF_VERSION >= 3012000
  return field->has_presence();
#else
  return !field->is_repeated() && (field->cpp_type() == google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE ||
                                   field->is_extension() || field->containing_oneof() != nullptr ||
                                   field->file()->syntax() != google::protobuf::FileDescriptor::SYNTAX_PROTO3);
#endif
}

FieldPath parse_field_path(std::string_view spec) {
  FieldPath path;

  while (true) {
    const auto dot = spec.find('.');
    const auto part = spec.substr(0, dot);
    const auto bracket = part.find('[');
    int index = -1;

    if (bracket != std::string_view::npos) {
      if (part.back() != ']' || bracket + 2 >= part.size()) {
        return {};
      }

      const auto* end = part.data() + part.size() - 1;
      const auto [ptr, ec] = std::from_chars(part.data() + bracket + 1, end, index);

      if (ec != std::errc() || ptr != end || index < 0) {
        return {};
      }
    }

    path.emplace_back(part.substr(0, bracket), index);

    if (dot == std::string_view::npos) {
      return path;
    }

    spec.remove_prefix(dot + 1);
  }
}

bool extract_proto_value(const google::protobuf::Message& message, const FieldPath& path_parts, size_t depth,
                         VariantType& result) {
  if VUNLIKELY (depth >= path_parts.size()) {
    return false;
  }

  const auto* descriptor = message.GetDescriptor();
  const auto* reflection = message.GetReflection();

  const auto& field_name = path_parts[depth].first;
  const int array_index = path_parts[depth].second;
  const auto* field = descriptor->FindFieldByName(field_name);

  if VUNLIKELY (!field) {
    return false;
  }

  if VUNLIKELY (array_index >= 0 && !field->is_repeated()) {
    return false;
  }

  bool is_leaf = (depth == path_parts.size() - 1);

  auto extract_scalar = [&field, &result](auto get_fn) -> bool {
    if (field->cpp_type() == google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE) {
      return false;
    }

    result = get_fn(field->cpp_type());
    return true;
  };

  if (field->is_repeated()) {
    if VUNLIKELY (array_index < 0 || array_index >= reflection->FieldSize(message, field)) {
      return false;
    }

    if (field->cpp_type() == google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE) {
      const auto& sub_msg = reflection->GetRepeatedMessage(message, field, array_index);

      if (is_leaf) {
        std::string text;
        bool ret = google::protobuf::TextFormat::PrintToString(sub_msg, &text);

        if VLIKELY (ret) {
          result = std::move(text);
        } else {
          result = "";
        }

        return true;
      }

      return extract_proto_value(sub_msg, path_parts, depth + 1, result);
    }

    if (!is_leaf) {
      return false;
    }

    return extract_scalar([&message, &reflection, &field, &array_index](int cpp_type) -> VariantType {
      using google::protobuf::FieldDescriptor;

      switch (cpp_type) {
        case FieldDescriptor::CPPTYPE_INT32:
          return static_cast<int64_t>(reflection->GetRepeatedInt32(message, field, array_index));
        case FieldDescriptor::CPPTYPE_INT64:
          return reflection->GetRepeatedInt64(message, field, array_index);
        case FieldDescriptor::CPPTYPE_UINT32:
          return static_cast<int64_t>(reflection->GetRepeatedUInt32(message, field, array_index));
        case FieldDescriptor::CPPTYPE_UINT64:
          return reflection->GetRepeatedUInt64(message, field, array_index);
        case FieldDescriptor::CPPTYPE_DOUBLE:
          return reflection->GetRepeatedDouble(message, field, array_index);
        case FieldDescriptor::CPPTYPE_FLOAT:
          return static_cast<double>(reflection->GetRepeatedFloat(message, field, array_index));
        case FieldDescriptor::CPPTYPE_BOOL:
          return static_cast<int64_t>(reflection->GetRepeatedBool(message, field, array_index));
        case FieldDescriptor::CPPTYPE_ENUM:
          return static_cast<int64_t>(reflection->GetRepeatedEnumValue(message, field, array_index));
        case FieldDescriptor::CPPTYPE_STRING:
          if (field->type() == FieldDescriptor::TYPE_BYTES) {
            std::string scratch;
            const auto& value = reflection->GetRepeatedStringReference(message, field, array_index, &scratch);
            return &value == &scratch
                       ? vlink::Bytes::from_string(value)
                       : vlink::Bytes::shallow_copy(reinterpret_cast<const uint8_t*>(value.data()), value.size());
          }

          return reflection->GetRepeatedString(message, field, array_index);
        default:
          return int64_t{0};
      }
    });
  }

  if (proto_field_has_presence(field) && !reflection->HasField(message, field)) {
    return false;
  }

  if (field->cpp_type() == google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE) {
    const auto& sub_msg = reflection->GetMessage(message, field);

    if (is_leaf) {
      std::string text;
      bool ret = google::protobuf::TextFormat::PrintToString(sub_msg, &text);

      if VLIKELY (ret) {
        result = std::move(text);
      } else {
        result = "";
      }

      return true;
    }

    return extract_proto_value(sub_msg, path_parts, depth + 1, result);
  }

  if (!is_leaf) {
    return false;
  }

  return extract_scalar([&reflection, &message, &field](int cpp_type) -> VariantType {
    using google::protobuf::FieldDescriptor;

    switch (cpp_type) {
      case FieldDescriptor::CPPTYPE_INT32:
        return static_cast<int64_t>(reflection->GetInt32(message, field));
      case FieldDescriptor::CPPTYPE_INT64:
        return reflection->GetInt64(message, field);
      case FieldDescriptor::CPPTYPE_UINT32:
        return static_cast<int64_t>(reflection->GetUInt32(message, field));
      case FieldDescriptor::CPPTYPE_UINT64:
        return reflection->GetUInt64(message, field);
      case FieldDescriptor::CPPTYPE_DOUBLE:
        return reflection->GetDouble(message, field);
      case FieldDescriptor::CPPTYPE_FLOAT:
        return static_cast<double>(reflection->GetFloat(message, field));
      case FieldDescriptor::CPPTYPE_BOOL:
        return static_cast<int64_t>(reflection->GetBool(message, field));
      case FieldDescriptor::CPPTYPE_ENUM:
        return static_cast<int64_t>(reflection->GetEnumValue(message, field));
      case FieldDescriptor::CPPTYPE_STRING:
        if (field->type() == FieldDescriptor::TYPE_BYTES) {
          std::string scratch;
          const auto& value = reflection->GetStringReference(message, field, &scratch);
          return &value == &scratch
                     ? vlink::Bytes::from_string(value)
                     : vlink::Bytes::shallow_copy(reinterpret_cast<const uint8_t*>(value.data()), value.size());
        }

        return reflection->GetString(message, field);
      default:
        return int64_t{0};
    }
  });
}

#ifdef VLINK_HAS_FBS_COMPILER

bool extract_fbs_value(const flatbuffers::Parser& parser, const vlink::Bytes& bytes, const FieldPath& path_parts,
                       VariantType& result) {
  const auto* schema = reflection::GetSchema(parser.builder_.GetBufferPointer());
  const auto* object = schema->root_table();
  const auto* data = bytes.data() + (parser.opts.size_prefixed ? sizeof(flatbuffers::uoffset_t) : 0);

  for (size_t depth = 0; depth < path_parts.size(); ++depth) {
    const auto& [name, index] = path_parts[depth];
    const auto* field = object->fields()->LookupByKey(name.c_str());

    if VUNLIKELY (!field) {
      return false;
    }

    const auto& type = *field->type();
    auto base = type.base_type();
    const bool leaf = depth + 1 == path_parts.size();
    data = object->is_struct() ? data + field->offset() : flatbuffers::GetAnyRoot(data)->GetAddressOf(field->offset());

    if (base == reflection::Vector || base == reflection::Array) {
      if (!data) {
        return false;
      }

      flatbuffers::uoffset_t size = type.fixed_length();

      if (base == reflection::Vector) {
        data = flatbuffers::GetRoot<uint8_t>(data);
        size = flatbuffers::ReadScalar<flatbuffers::uoffset_t>(data);
        data += sizeof(flatbuffers::uoffset_t);
      }

      base = type.element();

      if (leaf && index < 0 && (base == reflection::UByte || base == reflection::Byte)) {
        result = vlink::Bytes::shallow_copy(data, size);
        return true;
      }

      if VUNLIKELY (index < 0 || static_cast<size_t>(index) >= size) {
        return false;
      }

      data += flatbuffers::GetTypeSizeInline(base, type.index(), *schema) * index;
    } else if (index >= 0 || (!data && field->optional())) {
      return false;
    }

    if (!leaf) {
      if (!data || base != reflection::Obj) {
        return false;
      }

      object = schema->objects()->Get(type.index());
      continue;
    }

    if (base == reflection::ULong) {
      result = data ? flatbuffers::ReadScalar<uint64_t>(data) : static_cast<uint64_t>(field->default_integer());
    } else if (flatbuffers::IsInteger(base)) {
      result = data ? flatbuffers::GetAnyValueI(base, data) : field->default_integer();
    } else if (flatbuffers::IsFloat(base)) {
      result = data ? flatbuffers::GetAnyValueF(base, data) : field->default_real();
    } else if (base == reflection::String && data) {
      result = flatbuffers::GetRoot<flatbuffers::String>(data)->str();
    } else {
      return false;
    }

    return true;
  }

  return false;
}

#endif

#endif

bool extract_zerocopy_value(const vlink::zerocopy::MessageParser& parser, const std::string& field,
                            VariantType& result) {
  if VUNLIKELY (!parser.value(field, result)) {
    return false;
  }

  const auto* binary = std::get_if<vlink::Bytes>(&result);

  if (binary) {
    result = std::string("<binary:") + std::to_string(binary->size()) + ">";
  }

  return true;
}

std::string format_zerocopy_message(const std::string& ser, const vlink::Bytes& bytes) {
  vlink::zerocopy::MessageParser message_parser;
  const auto zerocopy_type = vlink::zerocopy::MessageParser::detect_type(ser);

  if VUNLIKELY (zerocopy_type == vlink::zerocopy::MessageParser::Type::kUnknown) {
    return "<unsupported zerocopy type>";
  }

  if VUNLIKELY (!message_parser.parse(zerocopy_type, bytes)) {
    return "<malformed zerocopy payload>";
  }

  vlink::zerocopy::MessageFormatOptions format_options;
  format_options.date = true;
  format_options.enum_name = true;
  format_options.expand_arrays = false;

  return vlink::zerocopy::format_message(message_parser, format_options);
}

vlink::Bytes extract_zerocopy_binary(const vlink::zerocopy::MessageParser& parser, const std::string& field) {
  vlink::zerocopy::MessageParser::Value value;

  if VUNLIKELY (!parser.value(field, value)) {
    return {};
  }

  auto* binary = std::get_if<vlink::Bytes>(&value);

  if VUNLIKELY (binary == nullptr) {
    return {};
  }

  return std::move(*binary);
}

bool write_pcd_file(const std::string& file_path, const vlink::zerocopy::PointCloud& point_cloud) {
  if VUNLIKELY (!point_cloud.is_valid()) {
    return false;
  }

  vlink::zerocopy::PointCloud::KeyList key_list;
  (void)point_cloud.get_key_map(&key_list);

  if VUNLIKELY (key_list.empty()) {
    return false;
  }

  const bool compressed = point_cloud.get_extent() != 0;

  if VUNLIKELY (compressed && key_list.size() < 3) {
    return false;
  }

  std::string fields_str;
  std::string size_str;
  std::string type_str;
  std::string count_str;
  size_t stride = 0;

  for (size_t i = 0; i < key_list.size(); ++i) {
    const auto& field = key_list[i];

    if VUNLIKELY (field.size == 0) {
      return false;
    }

    if (i > 0) {
      fields_str += ' ';
      size_str += ' ';
      type_str += ' ';
      count_str += ' ';
    }

    const bool compressed_coordinate = compressed && i < 3;
    fields_str += field.name;
    const size_t field_size = compressed_coordinate ? sizeof(float) : field.size;
    stride += field_size;
    size_str += std::to_string(field_size);
    count_str += '1';

    if (compressed_coordinate || field.type == vlink::zerocopy::PointCloud::kFloatType ||
        field.type == vlink::zerocopy::PointCloud::kDoubleType ||
        (field.type == vlink::zerocopy::PointCloud::kUnknownType && field.size >= sizeof(float))) {
      type_str += 'F';
    } else if (field.type == vlink::zerocopy::PointCloud::kInt8Type ||
               field.type == vlink::zerocopy::PointCloud::kInt16Type ||
               field.type == vlink::zerocopy::PointCloud::kInt32Type ||
               field.type == vlink::zerocopy::PointCloud::kInt64Type ||
               (field.type == vlink::zerocopy::PointCloud::kUnknownType && field.size == sizeof(int16_t))) {
      type_str += 'I';
    } else {
      type_str += 'U';
    }
  }

  if VUNLIKELY (compressed && stride != point_cloud.pack_size() + 3 * (sizeof(float) - sizeof(int16_t))) {
    return false;
  }

  std::ofstream file(vlink::parse::utf8_to_path(file_path), std::ios::binary);

  if VUNLIKELY (!file.is_open()) {
    return false;
  }

  file << "# .PCD v0.7 - Point Cloud Data file format\n";
  file << "VERSION 0.7\n";
  file << "FIELDS " << fields_str << "\n";
  file << "SIZE " << size_str << "\n";
  file << "TYPE " << type_str << "\n";
  file << "COUNT " << count_str << "\n";
  file << "WIDTH " << point_cloud.size() << "\n";
  file << "HEIGHT 1\n";
  file << "VIEWPOINT 0 0 0 1 0 0 0\n";
  file << "POINTS " << point_cloud.size() << "\n";
  file << "DATA binary\n";

  if (!compressed) {
    file.write(reinterpret_cast<const char*>(point_cloud.get_internal_data()),
               static_cast<std::streamsize>(point_cloud.size() * point_cloud.pack_size()));
  } else {
    std::array<uint8_t, 4096> buffer;
    const size_t block = buffer.size() / stride;

    for (size_t i = 0; i < point_cloud.size(); i += block) {
      const size_t count = std::min(block, point_cloud.size() - i);

      if VUNLIKELY (!point_cloud.unpack_xyz(buffer.data(), i, count)) {
        return false;
      }

      file.write(reinterpret_cast<const char*>(buffer.data()), static_cast<std::streamsize>(count * stride));
    }
  }

  file.close();
  return file.good();
}
