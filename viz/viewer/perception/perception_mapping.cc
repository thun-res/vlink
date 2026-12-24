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

#include "./perception_mapping.h"

#include <flatbuffers/flatbuffers.h>
#include <flatbuffers/reflection.h>
#include <vlink/base/functional.h>
#include <vlink/base/helpers.h>
#include <vlink/base/logger.h>
#include <vlink/zerocopy/message_parser.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <clocale>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>
#include <numeric>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#if defined(__APPLE__)
#include <xlocale.h>
#endif

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcpp"
#endif
#include <google/protobuf/descriptor.h>
#include <google/protobuf/message.h>
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

//
#ifdef VLINK_ENABLE_EXPRTK
#include <vlink/external/exprtk_api.h>
#endif

#ifdef _WIN32
#undef min
#undef max
#undef GetMessage
#undef ERROR
#endif

namespace perception {
namespace mapping {

struct PathToken final {
  bool is_index{false};
  std::string name;
  uint32_t index{0};
};

bool tokenize_path(const std::string& path, std::vector<PathToken>& out) {
  out.clear();
  std::string current;

  auto flush = [&out, &current]() {
    if (!current.empty()) {
      out.push_back(PathToken{false, current, 0});
      current.clear();
    }
  };

  for (size_t i = 0; i < path.size(); ++i) {
    const char ch = path[i];

    if (ch == '.') {
      flush();
    } else if (ch == '[') {
      flush();
      std::string digits;
      ++i;

      while (i < path.size() && path[i] != ']') {
        digits.push_back(path[i]);
        ++i;
      }

      if (i >= path.size() || path[i] != ']' || digits.empty()) {
        return false;
      }

      for (const char digit : digits) {
        if (digit < '0' || digit > '9') {
          return false;
        }
      }

      uint32_t parsed_index = 0;
      const auto res = std::from_chars(digits.data(), digits.data() + digits.size(), parsed_index);

      if (res.ec != std::errc() || res.ptr != digits.data() + digits.size()) {
        return false;
      }

      out.push_back(PathToken{true, std::string(), parsed_index});
    } else {
      current.push_back(ch);
    }
  }

  flush();
  return !out.empty();
}

const std::vector<PathToken>& tokenize_path_cached(const std::string& path) {
  static thread_local std::unordered_map<std::string, std::vector<PathToken>> cache;

  const auto it = cache.find(path);

  if (it != cache.end()) {
    return it->second;
  }

  std::vector<PathToken> tokens;

  if (!tokenize_path(path, tokens)) {
    tokens.clear();
  }

  return cache.emplace(path, std::move(tokens)).first->second;
}

std::string format_double_string(double value) {
  if (std::isnan(value)) {
    return std::string();
  }

  char buffer[64];
  std::snprintf(buffer, sizeof(buffer), "%g", value);
  return std::string(buffer);
}

bool proto_type_is_numeric(google::protobuf::FieldDescriptor::CppType type) {
  switch (type) {
    case google::protobuf::FieldDescriptor::CPPTYPE_DOUBLE:
    case google::protobuf::FieldDescriptor::CPPTYPE_FLOAT:
    case google::protobuf::FieldDescriptor::CPPTYPE_INT32:
    case google::protobuf::FieldDescriptor::CPPTYPE_INT64:
    case google::protobuf::FieldDescriptor::CPPTYPE_UINT32:
    case google::protobuf::FieldDescriptor::CPPTYPE_UINT64:
    case google::protobuf::FieldDescriptor::CPPTYPE_BOOL:
    case google::protobuf::FieldDescriptor::CPPTYPE_ENUM:
      return true;
    default:
      return false;
  }
}

double proto_field_numeric(const google::protobuf::Message& message, const google::protobuf::FieldDescriptor* field) {
  const auto* ref = message.GetReflection();

  switch (field->cpp_type()) {
    case google::protobuf::FieldDescriptor::CPPTYPE_DOUBLE:
      return ref->GetDouble(message, field);
    case google::protobuf::FieldDescriptor::CPPTYPE_FLOAT:
      return static_cast<double>(ref->GetFloat(message, field));
    case google::protobuf::FieldDescriptor::CPPTYPE_INT32:
      return static_cast<double>(ref->GetInt32(message, field));
    case google::protobuf::FieldDescriptor::CPPTYPE_INT64:
      return static_cast<double>(ref->GetInt64(message, field));
    case google::protobuf::FieldDescriptor::CPPTYPE_UINT32:
      return static_cast<double>(ref->GetUInt32(message, field));
    case google::protobuf::FieldDescriptor::CPPTYPE_UINT64:
      return static_cast<double>(ref->GetUInt64(message, field));
    case google::protobuf::FieldDescriptor::CPPTYPE_BOOL:
      return ref->GetBool(message, field) ? 1.0 : 0.0;
    case google::protobuf::FieldDescriptor::CPPTYPE_ENUM:
      return static_cast<double>(ref->GetEnumValue(message, field));
    default:
      return 0.0;
  }
}

double proto_repeated_numeric(const google::protobuf::Message& message, const google::protobuf::FieldDescriptor* field,
                              int index) {
  const auto* ref = message.GetReflection();

  switch (field->cpp_type()) {
    case google::protobuf::FieldDescriptor::CPPTYPE_DOUBLE:
      return ref->GetRepeatedDouble(message, field, index);
    case google::protobuf::FieldDescriptor::CPPTYPE_FLOAT:
      return static_cast<double>(ref->GetRepeatedFloat(message, field, index));
    case google::protobuf::FieldDescriptor::CPPTYPE_INT32:
      return static_cast<double>(ref->GetRepeatedInt32(message, field, index));
    case google::protobuf::FieldDescriptor::CPPTYPE_INT64:
      return static_cast<double>(ref->GetRepeatedInt64(message, field, index));
    case google::protobuf::FieldDescriptor::CPPTYPE_UINT32:
      return static_cast<double>(ref->GetRepeatedUInt32(message, field, index));
    case google::protobuf::FieldDescriptor::CPPTYPE_UINT64:
      return static_cast<double>(ref->GetRepeatedUInt64(message, field, index));
    case google::protobuf::FieldDescriptor::CPPTYPE_BOOL:
      return ref->GetRepeatedBool(message, field, index) ? 1.0 : 0.0;
    case google::protobuf::FieldDescriptor::CPPTYPE_ENUM:
      return static_cast<double>(ref->GetRepeatedEnumValue(message, field, index));
    default:
      return 0.0;
  }
}

[[nodiscard]] static bool proto_field_has_presence(const google::protobuf::FieldDescriptor* field) {
#if GOOGLE_PROTOBUF_VERSION >= 3012000
  return field->has_presence();
#else
  return !field->is_repeated() && (field->cpp_type() == google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE ||
                                   field->is_extension() || field->containing_oneof() != nullptr ||
                                   field->file()->syntax() != google::protobuf::FileDescriptor::SYNTAX_PROTO3);
#endif
}

bool resolve_proto_numeric(const google::protobuf::Message& root, const std::string& path, double& out) {
  const std::vector<PathToken>& tokens = tokenize_path_cached(path);

  if (tokens.empty()) {
    return false;
  }

  const google::protobuf::Message* current = &root;

  for (size_t i = 0; i < tokens.size(); ++i) {
    if (tokens[i].is_index) {
      return false;
    }

    const auto* desc = current->GetDescriptor();
    const auto* ref = current->GetReflection();
    const auto* field = desc->FindFieldByName(tokens[i].name);

    if (!field) {
      return false;
    }

    const bool last = i + 1 == tokens.size();

    if (field->is_repeated()) {
      if (i + 1 >= tokens.size() || !tokens[i + 1].is_index) {
        return false;
      }

      const auto index = static_cast<int>(tokens[i + 1].index);

      if (index < 0 || index >= ref->FieldSize(*current, field)) {
        return false;
      }

      if (field->cpp_type() == google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE) {
        current = &ref->GetRepeatedMessage(*current, field, index);
        ++i;
        continue;
      }

      if (i + 2 != tokens.size() || !proto_type_is_numeric(field->cpp_type())) {
        return false;
      }

      out = proto_repeated_numeric(*current, field, index);
      return true;
    }

    if (proto_field_has_presence(field) && !ref->HasField(*current, field)) {
      return false;
    }

    if (last) {
      if (!proto_type_is_numeric(field->cpp_type())) {
        return false;
      }

      out = proto_field_numeric(*current, field);
      return true;
    }

    if (field->cpp_type() != google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE) {
      return false;
    }

    current = &ref->GetMessage(*current, field);
  }

  return false;
}

bool resolve_proto_string(const google::protobuf::Message& root, const std::string& path, std::string& out) {
  const std::vector<PathToken>& tokens = tokenize_path_cached(path);

  if (tokens.empty()) {
    return false;
  }

  const google::protobuf::Message* current = &root;

  for (size_t i = 0; i < tokens.size(); ++i) {
    if (tokens[i].is_index) {
      return false;
    }

    const auto* desc = current->GetDescriptor();
    const auto* ref = current->GetReflection();
    const auto* field = desc->FindFieldByName(tokens[i].name);

    if (!field) {
      return false;
    }

    const bool last = i + 1 == tokens.size();

    if (field->is_repeated()) {
      if (i + 1 >= tokens.size() || !tokens[i + 1].is_index) {
        return false;
      }

      const auto index = static_cast<int>(tokens[i + 1].index);

      if (index < 0 || index >= ref->FieldSize(*current, field)) {
        return false;
      }

      if (field->cpp_type() == google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE) {
        current = &ref->GetRepeatedMessage(*current, field, index);
        ++i;
        continue;
      }

      if (i + 2 != tokens.size()) {
        return false;
      }

      if (field->cpp_type() == google::protobuf::FieldDescriptor::CPPTYPE_STRING) {
        out = ref->GetRepeatedString(*current, field, index);
        return true;
      }

      if (field->cpp_type() == google::protobuf::FieldDescriptor::CPPTYPE_ENUM) {
        const auto number = ref->GetRepeatedEnumValue(*current, field, index);
        const auto* enum_value = field->enum_type()->FindValueByNumber(number);

        if (!enum_value) {
          out = std::to_string(number);
          return true;
        }

        const std::string name = std::string(enum_value->name());
        const size_t last_underscore = name.find_last_of('_');
        out = (last_underscore != std::string::npos && last_underscore + 1 < name.size())
                  ? name.substr(last_underscore + 1)
                  : name;
        return true;
      }

      return false;
    }

    if (proto_field_has_presence(field) && !ref->HasField(*current, field)) {
      return false;
    }

    if (last) {
      if (field->cpp_type() == google::protobuf::FieldDescriptor::CPPTYPE_STRING) {
        out = ref->GetString(*current, field);
        return true;
      }

      if (field->cpp_type() == google::protobuf::FieldDescriptor::CPPTYPE_ENUM) {
        const auto number = ref->GetEnumValue(*current, field);
        const auto* enum_value = field->enum_type()->FindValueByNumber(number);

        if (!enum_value) {
          out = std::to_string(number);
          return true;
        }

        const std::string name = std::string(enum_value->name());
        const size_t last_underscore = name.find_last_of('_');
        out = (last_underscore != std::string::npos && last_underscore + 1 < name.size())
                  ? name.substr(last_underscore + 1)
                  : name;
        return true;
      }

      return false;
    }

    if (field->cpp_type() != google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE) {
      return false;
    }

    current = &ref->GetMessage(*current, field);
  }

  return false;
}

bool resolve_proto_uint64(const google::protobuf::Message& root, const std::string& path, uint64_t& out) {
  const std::vector<PathToken>& tokens = tokenize_path_cached(path);

  if (tokens.empty()) {
    return false;
  }

  const google::protobuf::Message* current = &root;

  for (size_t i = 0; i < tokens.size(); ++i) {
    if (tokens[i].is_index) {
      return false;
    }

    const auto* field = current->GetDescriptor()->FindFieldByName(tokens[i].name);

    if (!field) {
      return false;
    }

    const auto* ref = current->GetReflection();
    const bool last = i + 1 == tokens.size();

    if (field->is_repeated()) {
      if (i + 1 >= tokens.size() || !tokens[i + 1].is_index) {
        return false;
      }

      const auto index = static_cast<int>(tokens[i + 1].index);

      if (index < 0 || index >= ref->FieldSize(*current, field)) {
        return false;
      }

      if (field->cpp_type() == google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE) {
        current = &ref->GetRepeatedMessage(*current, field, index);
        ++i;
        continue;
      }

      if (i + 2 != tokens.size()) {
        return false;
      }

      switch (field->cpp_type()) {
        case google::protobuf::FieldDescriptor::CPPTYPE_UINT64:
          out = ref->GetRepeatedUInt64(*current, field, index);
          return true;
        case google::protobuf::FieldDescriptor::CPPTYPE_UINT32:
          out = ref->GetRepeatedUInt32(*current, field, index);
          return true;
        case google::protobuf::FieldDescriptor::CPPTYPE_INT64: {
          const int64_t value = ref->GetRepeatedInt64(*current, field, index);
          out = value > 0 ? static_cast<uint64_t>(value) : 0;
          return true;
        }
        case google::protobuf::FieldDescriptor::CPPTYPE_INT32: {
          const int32_t value = ref->GetRepeatedInt32(*current, field, index);
          out = value > 0 ? static_cast<uint64_t>(value) : 0;
          return true;
        }
        case google::protobuf::FieldDescriptor::CPPTYPE_ENUM: {
          const int value = ref->GetRepeatedEnumValue(*current, field, index);
          out = value > 0 ? static_cast<uint64_t>(value) : 0;
          return true;
        }
        default:
          return false;
      }
    }

    if (proto_field_has_presence(field) && !ref->HasField(*current, field)) {
      return false;
    }

    if (!last) {
      if (field->cpp_type() != google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE) {
        return false;
      }

      current = &ref->GetMessage(*current, field);
      continue;
    }

    switch (field->cpp_type()) {
      case google::protobuf::FieldDescriptor::CPPTYPE_UINT64:
        out = ref->GetUInt64(*current, field);
        return true;
      case google::protobuf::FieldDescriptor::CPPTYPE_UINT32:
        out = ref->GetUInt32(*current, field);
        return true;
      case google::protobuf::FieldDescriptor::CPPTYPE_INT64: {
        const int64_t value = ref->GetInt64(*current, field);
        out = value > 0 ? static_cast<uint64_t>(value) : 0;
        return true;
      }
      case google::protobuf::FieldDescriptor::CPPTYPE_INT32: {
        const int32_t value = ref->GetInt32(*current, field);
        out = value > 0 ? static_cast<uint64_t>(value) : 0;
        return true;
      }
      case google::protobuf::FieldDescriptor::CPPTYPE_ENUM: {
        const int value = ref->GetEnumValue(*current, field);
        out = value > 0 ? static_cast<uint64_t>(value) : 0;
        return true;
      }
      default:
        return false;
    }
  }

  return false;
}

const reflection::Object* fbs_object_at(const reflection::Schema& schema, int32_t index) {
  if (!schema.objects() || index < 0 || static_cast<uint32_t>(index) >= schema.objects()->size()) {
    return nullptr;
  }

  return schema.objects()->Get(static_cast<uint32_t>(index));
}

const reflection::Field* find_fbs_field(const reflection::Object& object, const std::string& name) {
  if (!object.fields()) {
    return nullptr;
  }

  for (const auto* field : *object.fields()) {
    if (field && field->name() && std::strcmp(field->name()->c_str(), name.c_str()) == 0) {
      return field;
    }
  }

  return nullptr;
}

bool fbs_type_is_numeric(reflection::BaseType type) {
  switch (type) {
    case reflection::Bool:
    case reflection::Byte:
    case reflection::UByte:
    case reflection::Short:
    case reflection::UShort:
    case reflection::Int:
    case reflection::UInt:
    case reflection::Long:
    case reflection::ULong:
    case reflection::Float:
    case reflection::Double:
      return true;
    default:
      return false;
  }
}

double fbs_field_numeric(const flatbuffers::Table& table, const reflection::Field& field) {
  switch (field.type()->base_type()) {
    case reflection::Float:
    case reflection::Double:
      return flatbuffers::GetAnyFieldF(table, field);
    case reflection::ULong:
      return static_cast<double>(static_cast<uint64_t>(flatbuffers::GetAnyFieldI(table, field)));
    case reflection::Bool:
    case reflection::Byte:
    case reflection::UByte:
    case reflection::Short:
    case reflection::UShort:
    case reflection::Int:
    case reflection::UInt:
    case reflection::Long:
      return static_cast<double>(flatbuffers::GetAnyFieldI(table, field));
    default:
      return 0.0;
  }
}

[[maybe_unused]] bool resolve_fbs_numeric(const flatbuffers::Table& root_table, const reflection::Object& root_obj,
                                          const reflection::Schema& schema, const std::string& path, double& out) {
  const std::vector<PathToken>& tokens = tokenize_path_cached(path);

  if (tokens.empty()) {
    return false;
  }

  const flatbuffers::Table* table = &root_table;
  const reflection::Object* obj = &root_obj;

  for (size_t i = 0; i < tokens.size(); ++i) {
    if (tokens[i].is_index) {
      return false;
    }

    const auto* field = find_fbs_field(*obj, tokens[i].name);

    if (!field || !field->type()) {
      return false;
    }

    const bool last = i + 1 == tokens.size();
    const auto base_type = field->type()->base_type();

    if (last) {
      if (!fbs_type_is_numeric(base_type)) {
        return false;
      }

      out = fbs_field_numeric(*table, *field);
      return true;
    }

    if (base_type == reflection::Obj) {
      const auto* sub_table = flatbuffers::GetFieldT(*table, *field);
      const auto* sub_obj = fbs_object_at(schema, field->type()->index());

      if (!sub_table || !sub_obj) {
        return false;
      }

      table = sub_table;
      obj = sub_obj;
      continue;
    }

    if (base_type == reflection::Vector && field->type()->element() == reflection::Obj) {
      if (i + 1 >= tokens.size() || !tokens[i + 1].is_index) {
        return false;
      }

      const auto* vec = flatbuffers::GetFieldAnyV(*table, *field);
      const auto* sub_obj = fbs_object_at(schema, field->type()->index());

      if (!vec || !sub_obj || tokens[i + 1].index >= vec->size()) {
        return false;
      }

      const auto* sub_table = flatbuffers::GetAnyVectorElemPointer<const flatbuffers::Table>(vec, tokens[i + 1].index);

      if (!sub_table) {
        return false;
      }

      table = sub_table;
      obj = sub_obj;
      ++i;
      continue;
    }

    return false;
  }

  return false;
}

[[maybe_unused]] bool resolve_fbs_uint64(const flatbuffers::Table& root_table, const reflection::Object& root_obj,
                                         const reflection::Schema& schema, const std::string& path, uint64_t& out) {
  const std::vector<PathToken>& tokens = tokenize_path_cached(path);

  if (tokens.empty()) {
    return false;
  }

  const flatbuffers::Table* table = &root_table;
  const reflection::Object* obj = &root_obj;

  for (size_t i = 0; i < tokens.size(); ++i) {
    if (tokens[i].is_index) {
      return false;
    }

    const auto* field = find_fbs_field(*obj, tokens[i].name);

    if (!field || !field->type()) {
      return false;
    }

    const bool last = i + 1 == tokens.size();
    const auto type = field->type()->base_type();

    if (!last) {
      if (type != reflection::Obj) {
        return false;
      }

      const auto* sub_table = flatbuffers::GetFieldT(*table, *field);
      const auto* sub_obj = fbs_object_at(schema, field->type()->index());

      if (!sub_table || !sub_obj) {
        return false;
      }

      table = sub_table;
      obj = sub_obj;
      continue;
    }

    switch (type) {
      case reflection::ULong:
      case reflection::UInt:
      case reflection::UShort:
      case reflection::UByte:
      case reflection::Bool:
        out = static_cast<uint64_t>(flatbuffers::GetAnyFieldI(*table, *field));
        return true;
      case reflection::Long:
      case reflection::Int:
      case reflection::Short:
      case reflection::Byte: {
        const int64_t value = flatbuffers::GetAnyFieldI(*table, *field);
        out = value > 0 ? static_cast<uint64_t>(value) : 0;
        return true;
      }
      default:
        return false;
    }
  }

  return false;
}

struct FbsRef final {
  const flatbuffers::Table* table{nullptr};
  const flatbuffers::Struct* structure{nullptr};
  const reflection::Object* obj{nullptr};
};

FbsRef fbs_child(FbsRef parent, const reflection::Field& field, const reflection::Schema& schema) {
  if ((!parent.table && !parent.structure) || !field.type() || field.type()->base_type() != reflection::Obj) {
    return {};
  }

  const auto* child_obj = fbs_object_at(schema, field.type()->index());

  if (!child_obj) {
    return {};
  }

  if (child_obj->is_struct()) {
    const auto* child = parent.structure ? flatbuffers::GetFieldStruct(*parent.structure, field)
                                         : flatbuffers::GetFieldStruct(*parent.table, field);
    return {nullptr, child, child_obj};
  }

  if (parent.structure || !parent.table) {
    return {};
  }

  return {flatbuffers::GetFieldT(*parent.table, field), nullptr, child_obj};
}

FbsRef fbs_vector_child(FbsRef parent, const reflection::Field& field, const reflection::Schema& schema, size_t index) {
  if (parent.structure || !parent.table || !field.type() || field.type()->base_type() != reflection::Vector ||
      field.type()->element() != reflection::Obj) {
    return {};
  }

  const auto* child_obj = fbs_object_at(schema, field.type()->index());
  const auto* vec = flatbuffers::GetFieldAnyV(*parent.table, field);

  if (!child_obj || !vec || index >= vec->size()) {
    return {};
  }

  if (child_obj->is_struct()) {
    const auto* child = flatbuffers::GetAnyVectorElemAddressOf<const flatbuffers::Struct>(
        vec, index, static_cast<size_t>(child_obj->bytesize()));
    return {nullptr, child, child_obj};
  }

  return {flatbuffers::GetAnyVectorElemPointer<const flatbuffers::Table>(vec, index), nullptr, child_obj};
}

int64_t fbs_ref_integer(FbsRef ref, const reflection::Field& field) {
  return ref.structure ? flatbuffers::GetAnyFieldI(*ref.structure, field)
                       : flatbuffers::GetAnyFieldI(*ref.table, field);
}

double fbs_ref_floating(FbsRef ref, const reflection::Field& field) {
  return ref.structure ? flatbuffers::GetAnyFieldF(*ref.structure, field)
                       : flatbuffers::GetAnyFieldF(*ref.table, field);
}

bool resolve_fbs_ref_numeric(FbsRef ref, const reflection::Schema& schema, const std::string& path, double& out) {
  const auto& tokens = tokenize_path_cached(path);

  if (tokens.empty() || !ref.obj || (!ref.table && !ref.structure)) {
    return false;
  }

  for (size_t i = 0; i < tokens.size(); ++i) {
    if (tokens[i].is_index) {
      return false;
    }

    const auto* field = find_fbs_field(*ref.obj, tokens[i].name);

    if (!field || !field->type()) {
      return false;
    }

    const auto base_type = field->type()->base_type();

    if (i + 1 == tokens.size()) {
      if (!fbs_type_is_numeric(base_type)) {
        return false;
      }

      if (!ref.structure && ref.table && field->optional() && !ref.table->CheckField(field->offset())) {
        return false;
      }

      if (base_type == reflection::Float || base_type == reflection::Double) {
        out = fbs_ref_floating(ref, *field);
      } else if (base_type == reflection::ULong) {
        out = static_cast<double>(static_cast<uint64_t>(fbs_ref_integer(ref, *field)));
      } else {
        out = static_cast<double>(fbs_ref_integer(ref, *field));
      }

      return true;
    }

    if (base_type == reflection::Vector) {
      if (i + 1 >= tokens.size() || !tokens[i + 1].is_index) {
        return false;
      }

      const auto elem_type = field->type()->element();

      if (elem_type != reflection::Obj) {
        if (i + 2 != tokens.size() || ref.structure || !ref.table || !fbs_type_is_numeric(elem_type)) {
          return false;
        }

        const auto* vec = flatbuffers::GetFieldAnyV(*ref.table, *field);

        if (!vec || tokens[i + 1].index >= vec->size()) {
          return false;
        }

        if (elem_type == reflection::Float || elem_type == reflection::Double) {
          out = flatbuffers::GetAnyVectorElemF(vec, elem_type, tokens[i + 1].index);
        } else if (elem_type == reflection::ULong) {
          out = static_cast<double>(
              static_cast<uint64_t>(flatbuffers::GetAnyVectorElemI(vec, elem_type, tokens[i + 1].index)));
        } else {
          out = static_cast<double>(flatbuffers::GetAnyVectorElemI(vec, elem_type, tokens[i + 1].index));
        }

        return true;
      }

      ref = fbs_vector_child(ref, *field, schema, tokens[i + 1].index);
      ++i;
    } else {
      ref = fbs_child(ref, *field, schema);
    }

    if (!ref.obj || (!ref.table && !ref.structure)) {
      return false;
    }
  }

  return false;
}

bool resolve_fbs_ref_uint64(FbsRef ref, const reflection::Schema& schema, const std::string& path, uint64_t& out) {
  const auto& tokens = tokenize_path_cached(path);

  if (tokens.empty() || !ref.obj || (!ref.table && !ref.structure)) {
    return false;
  }

  for (size_t i = 0; i < tokens.size(); ++i) {
    if (tokens[i].is_index) {
      return false;
    }

    const auto* field = find_fbs_field(*ref.obj, tokens[i].name);

    if (!field || !field->type()) {
      return false;
    }

    const auto type = field->type()->base_type();

    if (i + 1 == tokens.size()) {
      if (!fbs_type_is_numeric(type) || type == reflection::Float || type == reflection::Double) {
        return false;
      }

      if (!ref.structure && ref.table && field->optional() && !ref.table->CheckField(field->offset())) {
        return false;
      }

      const int64_t value = fbs_ref_integer(ref, *field);
      const bool is_unsigned = type == reflection::ULong || type == reflection::UInt || type == reflection::UShort ||
                               type == reflection::UByte || type == reflection::Bool;
      out = is_unsigned ? static_cast<uint64_t>(value) : (value > 0 ? static_cast<uint64_t>(value) : 0);
      return true;
    }

    if (type == reflection::Vector) {
      if (i + 1 >= tokens.size() || !tokens[i + 1].is_index) {
        return false;
      }

      const auto elem_type = field->type()->element();

      if (elem_type != reflection::Obj) {
        if (i + 2 != tokens.size() || ref.structure || !ref.table || !fbs_type_is_numeric(elem_type) ||
            elem_type == reflection::Float || elem_type == reflection::Double) {
          return false;
        }

        const auto* vec = flatbuffers::GetFieldAnyV(*ref.table, *field);

        if (!vec || tokens[i + 1].index >= vec->size()) {
          return false;
        }

        const int64_t value = flatbuffers::GetAnyVectorElemI(vec, elem_type, tokens[i + 1].index);
        const bool is_unsigned = elem_type == reflection::ULong || elem_type == reflection::UInt ||
                                 elem_type == reflection::UShort || elem_type == reflection::UByte ||
                                 elem_type == reflection::Bool;
        out = is_unsigned ? static_cast<uint64_t>(value) : (value > 0 ? static_cast<uint64_t>(value) : 0);
        return true;
      }

      ref = fbs_vector_child(ref, *field, schema, tokens[i + 1].index);
      ++i;
    } else {
      ref = fbs_child(ref, *field, schema);
    }

    if (!ref.obj || (!ref.table && !ref.structure)) {
      return false;
    }
  }

  return false;
}

bool resolve_fbs_ref_string(FbsRef ref, const reflection::Schema& schema, const std::string& path, std::string& out) {
  const auto& tokens = tokenize_path_cached(path);

  if (tokens.empty() || !ref.obj || (!ref.table && !ref.structure)) {
    return false;
  }

  auto format_fbs_enum = [&schema](int enum_index, int64_t enum_value, std::string& dst) -> bool {
    if (enum_index < 0 || !schema.enums() || enum_index >= static_cast<int>(schema.enums()->size())) {
      return false;
    }

    const auto* enum_def = schema.enums()->Get(static_cast<uint32_t>(enum_index));

    if (!enum_def || !enum_def->values()) {
      return false;
    }

    for (const auto* value : *enum_def->values()) {
      if (value && value->value() == enum_value && value->name()) {
        const std::string name = value->name()->str();
        const size_t last_underscore = name.find_last_of('_');
        dst = (last_underscore != std::string::npos && last_underscore + 1 < name.size())
                  ? name.substr(last_underscore + 1)
                  : name;
        return true;
      }
    }

    return false;
  };

  for (size_t i = 0; i < tokens.size(); ++i) {
    if (tokens[i].is_index) {
      return false;
    }

    const auto* field = find_fbs_field(*ref.obj, tokens[i].name);

    if (!field || !field->type()) {
      return false;
    }

    const auto base_type = field->type()->base_type();

    if (i + 1 == tokens.size()) {
      if (base_type == reflection::String) {
        if (!ref.table || ref.structure) {
          return false;
        }

        const auto* value = flatbuffers::GetFieldS(*ref.table, *field);

        if (!value) {
          return false;
        }

        out = value->str();
        return true;
      }

      if ((!fbs_type_is_numeric(base_type) && base_type != reflection::UType) || base_type == reflection::Float ||
          base_type == reflection::Double) {
        return false;
      }

      if (!ref.structure && ref.table && field->optional() && !ref.table->CheckField(field->offset())) {
        return false;
      }

      return format_fbs_enum(field->type()->index(), fbs_ref_integer(ref, *field), out);
    }

    if (base_type == reflection::Vector) {
      if (i + 1 >= tokens.size() || !tokens[i + 1].is_index) {
        return false;
      }

      const auto elem_type = field->type()->element();

      if (elem_type != reflection::Obj) {
        if (i + 2 != tokens.size() || ref.structure || !ref.table) {
          return false;
        }

        const auto* vec = flatbuffers::GetFieldAnyV(*ref.table, *field);

        if (!vec || tokens[i + 1].index >= vec->size()) {
          return false;
        }

        if (elem_type == reflection::String) {
          const auto* value = flatbuffers::GetAnyVectorElemPointer<const flatbuffers::String>(vec, tokens[i + 1].index);

          if (!value) {
            return false;
          }

          out = value->str();
          return true;
        }

        if ((!fbs_type_is_numeric(elem_type) && elem_type != reflection::UType) || elem_type == reflection::Float ||
            elem_type == reflection::Double) {
          return false;
        }

        return format_fbs_enum(field->type()->index(),
                               flatbuffers::GetAnyVectorElemI(vec, elem_type, tokens[i + 1].index), out);
      }

      ref = fbs_vector_child(ref, *field, schema, tokens[i + 1].index);
      ++i;
    } else {
      ref = fbs_child(ref, *field, schema);
    }

    if (!ref.obj || (!ref.table && !ref.structure)) {
      return false;
    }
  }

  return false;
}

#ifdef VLINK_ENABLE_EXPRTK

bool is_reserved_identifier(const std::string& token) {
  static const std::unordered_set<std::string> kReserved{"pi", "inf", "nan", "epsilon", "e",  "true", "false", "and",
                                                         "or", "not", "xor", "mod",     "if", "else", "while", "for"};
  return kReserved.find(token) != kReserved.end();
}

std::vector<std::string> extract_identifiers(const std::string& expression) {
  std::vector<std::string> out;
  std::unordered_set<std::string> seen;

  size_t i = 0;

  while (i < expression.size()) {
    const auto ch = static_cast<unsigned char>(expression[i]);

    if (std::isdigit(ch) ||
        (ch == '.' && i + 1 < expression.size() && std::isdigit(static_cast<unsigned char>(expression[i + 1])))) {
      size_t j = i;

      if (ch == '0' && i + 1 < expression.size() && (expression[i + 1] == 'x' || expression[i + 1] == 'X')) {
        j += 2;
        while (j < expression.size() && std::isxdigit(static_cast<unsigned char>(expression[j]))) {
          ++j;
        }
      } else {
        while (j < expression.size() &&
               (std::isdigit(static_cast<unsigned char>(expression[j])) || expression[j] == '.')) {
          ++j;
        }

        if (j < expression.size() && (expression[j] == 'e' || expression[j] == 'E')) {
          size_t exp = j + 1;

          if (exp < expression.size() && (expression[exp] == '+' || expression[exp] == '-')) {
            ++exp;
          }

          if (exp < expression.size() && std::isdigit(static_cast<unsigned char>(expression[exp]))) {
            j = exp;
            while (j < expression.size() && std::isdigit(static_cast<unsigned char>(expression[j]))) {
              ++j;
            }
          }
        }
      }

      i = j;
      continue;
    }

    if (std::isalpha(ch) || ch == '_') {
      size_t j = i + 1;

      while (j < expression.size()) {
        const auto next = static_cast<unsigned char>(expression[j]);

        if (std::isalnum(next) || next == '_' || next == '.' || next == '[' || next == ']') {
          ++j;
        } else {
          break;
        }
      }

      std::string token = expression.substr(i, j - i);

      while (!token.empty() && token.back() == '.') {
        token.pop_back();
      }

      size_t k = j;

      while (k < expression.size() && std::isspace(static_cast<unsigned char>(expression[k]))) {
        ++k;
      }

      const bool is_call = k < expression.size() && expression[k] == '(';

      if (!is_call && !token.empty() && !is_reserved_identifier(token) && seen.insert(token).second) {
        out.push_back(token);
      }

      i = j;
    } else {
      ++i;
    }
  }

  return out;
}

void replace_identifier(std::string& expression, const std::string& token, const std::string& replacement) {
  size_t pos = 0;

  while ((pos = expression.find(token, pos)) != std::string::npos) {
    const char before = pos > 0 ? expression[pos - 1] : ' ';
    const size_t after_index = pos + token.size();
    const char after = after_index < expression.size() ? expression[after_index] : ' ';

    size_t k = after_index;
    while (k < expression.size() && std::isspace(static_cast<unsigned char>(expression[k]))) {
      ++k;
    }

    const bool is_call = k < expression.size() && expression[k] == '(';
    const bool boundary_before = !(std::isalnum(static_cast<unsigned char>(before)) || before == '_' || before == '.');
    const bool boundary_after = !(std::isalnum(static_cast<unsigned char>(after)) || after == '_' || after == '.');

    if (boundary_before && boundary_after && !is_call) {
      expression.replace(pos, token.size(), replacement);
      pos += replacement.size();
    } else {
      pos += token.size();
    }
  }
}

struct CompiledExpression final {
  bool built{false};
  bool ok{false};
  std::vector<std::string> identifiers;
  std::vector<double> values;
  vlink::ExprtkSymbolTable symbols;
  vlink::ExprtkExpression expression;
  bool warned_missing_value{false};
};

void build_compiled_expression(CompiledExpression& compiled, const std::string& expression) {
  compiled.built = true;
  compiled.identifiers = extract_identifiers(expression);
  compiled.values.assign(compiled.identifiers.size(), 0.0);
  compiled.symbols.add_constants();

  std::vector<size_t> order(compiled.identifiers.size());
  std::iota(order.begin(), order.end(), 0);
  std::sort(order.begin(), order.end(), [&compiled](size_t a, size_t b) {
    return compiled.identifiers[a].size() > compiled.identifiers[b].size();
  });

  std::string rewritten = expression;

  for (const size_t index : order) {
    const std::string name = "vlinkid" + std::to_string(index);
    replace_identifier(rewritten, compiled.identifiers[index], name);
    compiled.symbols.add_variable(name, compiled.values[index]);
  }

  compiled.expression.register_symbol_table(compiled.symbols);

  compiled.ok = compiled.expression.compile(rewritten);

  if VUNLIKELY (!compiled.ok) {
    MLOG_W("Failed to compile perception expression: {} (processed: {})", expression, rewritten);
  }
}

double evaluate_expression(const std::string& expression, const vlink::Function<double(const std::string&)>& resolve) {
  static thread_local std::unordered_map<std::string, CompiledExpression> cache;

  auto& compiled = cache[expression];

  if VUNLIKELY (!compiled.built) {
    build_compiled_expression(compiled, expression);
  }

  if VUNLIKELY (!compiled.ok) {
    return std::numeric_limits<double>::quiet_NaN();
  }

  for (size_t i = 0; i < compiled.identifiers.size(); ++i) {
    compiled.values[i] = resolve(compiled.identifiers[i]);

    if VUNLIKELY (!std::isfinite(compiled.values[i])) {
      if (!compiled.warned_missing_value) {
        MLOG_W("Perception expression '{}' cannot resolve numeric field '{}'", expression, compiled.identifiers[i]);
        compiled.warned_missing_value = true;
      }

      return std::numeric_limits<double>::quiet_NaN();
    }
  }

  return compiled.expression.value();
}

#else

double evaluate_expression(const std::string& expression, const vlink::Function<double(const std::string&)>& resolve) {
  (void)expression;
  (void)resolve;

  return 0.0;
}

#endif

uint32_t to_uint32(double value) {
  if (!(value > 0.0)) {
    return 0;
  }

  if (value >= 4294967295.0) {
    return 4294967295U;
  }

  return static_cast<uint32_t>(std::llround(value));
}

uint64_t to_uint64(double value) {
  if (!(value > 0.0)) {
    return 0;
  }

  constexpr double kUint64Max = static_cast<double>(std::numeric_limits<uint64_t>::max());

  if (value >= kUint64Max) {
    return std::numeric_limits<uint64_t>::max();
  }

  return static_cast<uint64_t>(value + 0.5);
}

uint8_t to_uint8(double value) {
  if (!(value > 0.0)) {
    return 0;
  }

  if (value >= 255.0) {
    return 255U;
  }

  return static_cast<uint8_t>(std::llround(value));
}

[[nodiscard]] static bool parse_numeric_default(const perception::FieldMapping& mapping, double& value) {
  if (!mapping.has_default_value || mapping.default_value.empty() ||
      mapping.default_value.find('\0') != std::string::npos) {
    return false;
  }

  if (mapping.default_value == "true") {
    value = 1.0;
    return true;
  }

  if (mapping.default_value == "false" || mapping.default_value == "null") {
    value = 0.0;
    return true;
  }

  errno = 0;
  char* end = nullptr;
  const char* begin = mapping.default_value.c_str();
  const char* expected_end = begin + mapping.default_value.size();

#if defined(_WIN32)
  static const _locale_t kCLocale = _create_locale(LC_NUMERIC, "C");
  const double parsed = kCLocale != nullptr ? _strtod_l(begin, &end, kCLocale) : std::strtod(begin, &end);
#else
  static const locale_t kCLocale = newlocale(LC_NUMERIC_MASK, "C", nullptr);
  const double parsed = kCLocale != nullptr ? strtod_l(begin, &end, kCLocale) : std::strtod(begin, &end);
#endif

  if (end == begin || end != expected_end || errno == ERANGE || !std::isfinite(parsed)) {
    return false;
  }

  value = parsed;
  return true;
}

[[nodiscard]] static bool parse_uint64_default(const perception::FieldMapping& mapping, uint64_t& value) {
  if (!mapping.has_default_value || mapping.default_value.empty()) {
    return false;
  }

  if (mapping.default_value == "true") {
    value = 1;
    return true;
  }

  if (mapping.default_value == "false" || mapping.default_value == "null") {
    value = 0;
    return true;
  }

  std::string_view sv(mapping.default_value);

  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())) != 0) {
    sv.remove_prefix(1);
  }

  if (!sv.empty() && sv.front() == '+') {
    sv.remove_prefix(1);
  }

  if (sv.empty()) {
    return false;
  }

  const char* begin = sv.data();
  const char* end = begin + sv.size();
  uint64_t parsed = 0;
  const auto [ptr, ec] = std::from_chars(begin, end, parsed);

  if (ec != std::errc{} || ptr != end) {
    return false;
  }

  value = parsed;
  return true;
}

using SlotMap = std::unordered_map<std::string, const perception::FieldMapping*>;

std::vector<std::string> split_paths(const std::string& spec) {
  std::vector<std::string> out;
  const auto input = vlink::Helpers::trim_string_view(spec);

  if VUNLIKELY (input.empty()) {
    return {""};
  }

  size_t start = 0;

  while (start <= input.size()) {
    const size_t comma = input.find(',', start);
    const size_t end = comma == std::string_view::npos ? input.size() : comma;
    const auto field = vlink::Helpers::trim_string_view(input.substr(start, end - start));

    if (field.empty()) {
      out.emplace_back();
    } else {
      auto parts = vlink::Helpers::split_any(std::string(field), " ");
      out.insert(out.end(), std::make_move_iterator(parts.begin()), std::make_move_iterator(parts.end()));
    }

    if (comma == std::string_view::npos) {
      break;
    }

    start = comma + 1;
  }

  if VUNLIKELY (out.empty()) {
    out.emplace_back();
  }

  return out;
}

void parse_target(const std::string& target, int& collection_index, std::string& slot) {
  collection_index = 0;
  slot = target;

  if (target.size() < 2 || target[0] != '$') {
    return;
  }

  const size_t dot = target.find('.');

  if (dot == std::string::npos || dot < 2) {
    return;
  }

  int index = 0;

  for (size_t k = 1; k < dot; ++k) {
    if (target[k] < '0' || target[k] > '9') {
      return;
    }

    if (index > 1000000) {
      return;
    }

    index = index * 10 + (target[k] - '0');
  }

  collection_index = index;
  slot = target.substr(dot + 1);
}

SlotMap build_slot_map(const PerceptionConfig::MappingRule& rule, int collection_index) {
  SlotMap slot_map;
  slot_map.reserve(rule.field_mappings.size());

  for (const auto& mapping : rule.field_mappings) {
    if (mapping.target.empty()) {
      continue;
    }

    int index = 0;
    std::string slot;
    parse_target(mapping.target, index, slot);

    if (slot.empty()) {
      continue;
    }

    if (index == collection_index) {
      slot_map[slot] = &mapping;
    } else if (index == 0) {
      slot_map.emplace(slot, &mapping);
    }
  }

  return slot_map;
}

const perception::FieldMapping* find_slot(const SlotMap& slot_map, const char* name) {
  const auto it = slot_map.find(name);
  return it == slot_map.end() ? nullptr : it->second;
}

template <typename ReaderT, typename ElemT>
void read_double(const ReaderT& reader, const ElemT& elem, const SlotMap& slot_map, const char* name, double& dst,
                 bool allow_non_finite = false) {
  const auto* mapping = find_slot(slot_map, name);

  if (mapping != nullptr) {
    const double value = reader.value(elem, *mapping);

    if (allow_non_finite || std::isfinite(value)) {
      dst = value;
    }
  }
}

template <typename ReaderT, typename ElemT>
void read_uint32(const ReaderT& reader, const ElemT& elem, const SlotMap& slot_map, const char* name, uint32_t& dst) {
  const auto* mapping = find_slot(slot_map, name);

  if (mapping != nullptr) {
    dst = to_uint32(reader.value(elem, *mapping));
  }
}

template <typename ReaderT, typename ElemT>
void read_uint64(const ReaderT& reader, const ElemT& elem, const SlotMap& slot_map, const char* name, uint64_t& dst) {
  const auto* mapping = find_slot(slot_map, name);

  if (mapping != nullptr) {
    dst = reader.uint64_value(elem, *mapping);
  }
}

template <typename ReaderT, typename ElemT>
void read_uint8(const ReaderT& reader, const ElemT& elem, const SlotMap& slot_map, const char* name, uint8_t& dst) {
  const auto* mapping = find_slot(slot_map, name);

  if (mapping != nullptr) {
    dst = to_uint8(reader.value(elem, *mapping));
  }
}

template <typename ReaderT, typename ElemT>
void read_int32(const ReaderT& reader, const ElemT& elem, const SlotMap& slot_map, const char* name, int32_t& dst) {
  const auto* mapping = find_slot(slot_map, name);

  if (mapping != nullptr) {
    const double value = reader.value(elem, *mapping);

    if (std::isfinite(value)) {
      const double clamped = std::clamp(value, static_cast<double>(std::numeric_limits<int32_t>::min()),
                                        static_cast<double>(std::numeric_limits<int32_t>::max()));
      dst = static_cast<int32_t>(std::llround(clamped));
    }
  }
}

template <typename ReaderT, typename ElemT>
void read_int(const ReaderT& reader, const ElemT& elem, const SlotMap& slot_map, const char* name, int& dst) {
  const auto* mapping = find_slot(slot_map, name);

  if (mapping != nullptr) {
    const double value = reader.value(elem, *mapping);

    if (std::isfinite(value)) {
      const double clamped = std::clamp(value, static_cast<double>(std::numeric_limits<int>::min()),
                                        static_cast<double>(std::numeric_limits<int>::max()));
      dst = static_cast<int>(std::llround(clamped));
    }
  }
}

template <typename ReaderT, typename ElemT>
void read_float(const ReaderT& reader, const ElemT& elem, const SlotMap& slot_map, const char* name, float& dst) {
  const auto* mapping = find_slot(slot_map, name);

  if (mapping != nullptr) {
    const double value = reader.value(elem, *mapping);

    if (std::isfinite(value)) {
      dst = static_cast<float>(value);
    }
  }
}

template <typename ReaderT, typename ElemT>
void read_string(const ReaderT& reader, const ElemT& elem, const SlotMap& slot_map, const char* name,
                 std::string& dst) {
  const auto* mapping = find_slot(slot_map, name);

  if (mapping != nullptr) {
    dst = reader.text(elem, *mapping);
  }
}

template <typename ReaderT, typename ElemT>
BoxObject read_box(const ReaderT& reader, const ElemT& elem, const SlotMap& slot_map) {
  BoxObject box;

  read_double(reader, elem, slot_map, "x", box.position[0], true);
  read_double(reader, elem, slot_map, "y", box.position[1], true);
  read_double(reader, elem, slot_map, "z", box.position[2], true);
  read_double(reader, elem, slot_map, "length", box.size[0]);
  read_double(reader, elem, slot_map, "width", box.size[1]);
  read_double(reader, elem, slot_map, "height", box.size[2]);
  read_double(reader, elem, slot_map, "yaw", box.yaw);
  read_double(reader, elem, slot_map, "vx", box.velocity[0]);
  read_double(reader, elem, slot_map, "vy", box.velocity[1]);
  read_double(reader, elem, slot_map, "vz", box.velocity[2]);
  read_double(reader, elem, slot_map, "score", box.score);
  read_uint32(reader, elem, slot_map, "class_id", box.class_id);
  read_uint64(reader, elem, slot_map, "track_id", box.track_id);
  read_uint32(reader, elem, slot_map, "color", box.color);
  read_string(reader, elem, slot_map, "label", box.label);

  read_uint8(reader, elem, slot_map, "color_state", box.color_state);
  read_float(reader, elem, slot_map, "confidence", box.confidence);
  read_int32(reader, elem, slot_map, "countdown", box.countdown);

  read_uint32(reader, elem, slot_map, "type_id", box.type_id);
  read_double(reader, elem, slot_map, "marker_size", box.marker_size);

  read_double(reader, elem, slot_map, "qx", box.orientation[0]);
  read_double(reader, elem, slot_map, "qy", box.orientation[1]);
  read_double(reader, elem, slot_map, "qz", box.orientation[2]);
  read_double(reader, elem, slot_map, "qw", box.orientation[3]);
  read_double(reader, elem, slot_map, "fov_h", box.fov_h);
  read_double(reader, elem, slot_map, "fov_v", box.fov_v);
  read_double(reader, elem, slot_map, "near", box.near_dist);
  read_double(reader, elem, slot_map, "far", box.far_dist);

  read_double(reader, elem, slot_map, "cov_xx", box.covariance[0]);
  read_double(reader, elem, slot_map, "cov_xy", box.covariance[1]);
  box.covariance[2] = box.covariance[1];
  read_double(reader, elem, slot_map, "cov_yy", box.covariance[3]);

  return box;
}

template <typename ReaderT, typename ElemT>
ParkingSlot read_slot(const ReaderT& reader, const ElemT& elem, const SlotMap& slot_map) {
  ParkingSlot slot;

  static const char* const kCornerNames[4][3] = {
      {"corner0_x", "corner0_y", "corner0_z"},
      {"corner1_x", "corner1_y", "corner1_z"},
      {"corner2_x", "corner2_y", "corner2_z"},
      {"corner3_x", "corner3_y", "corner3_z"},
  };

  for (int c = 0; c < 4; ++c) {
    for (int axis = 0; axis < 3; ++axis) {
      read_double(reader, elem, slot_map, kCornerNames[c][axis], slot.corners[c][axis], true);
    }
  }

  read_uint64(reader, elem, slot_map, "slot_id", slot.slot_id);
  read_uint32(reader, elem, slot_map, "slot_type", slot.slot_type);
  read_uint32(reader, elem, slot_map, "color", slot.color);
  read_float(reader, elem, slot_map, "confidence", slot.confidence);

  return slot;
}

template <typename ReaderT, typename ElemT>
PolyPoint read_point(const ReaderT& reader, const ElemT& elem, const SlotMap& slot_map) {
  PolyPoint point;

  read_double(reader, elem, slot_map, "x", point.x, true);
  read_double(reader, elem, slot_map, "y", point.y, true);
  read_double(reader, elem, slot_map, "z", point.z, true);
  read_double(reader, elem, slot_map, "yaw", point.yaw);
  read_double(reader, elem, slot_map, "speed", point.speed);
  read_double(reader, elem, slot_map, "timestamp", point.timestamp);

  return point;
}

template <typename ReaderT, typename ElemT>
void read_polyline_attributes(const ReaderT& reader, const ElemT& elem, const SlotMap& slot_map, Polyline& line) {
  read_uint32(reader, elem, slot_map, "color", line.color);
  read_int(reader, elem, slot_map, "type", line.type);
  read_string(reader, elem, slot_map, "label", line.label);
  read_uint64(reader, elem, slot_map, "track_id", line.track_id);
  read_float(reader, elem, slot_map, "confidence", line.confidence);
}

bool is_finite3(const double (&values)[3]) {
  return std::isfinite(values[0]) && std::isfinite(values[1]) && std::isfinite(values[2]);
}

bool point_is_finite(const PolyPoint& point) {
  return std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.z);
}

template <typename ReaderT>
void fill_boxes(const ReaderT& reader, const std::string& collection, const SlotMap& slot_map,
                std::vector<BoxObject>& out) {
  std::vector<typename ReaderT::Elem> elems;
  reader.collect(reader.root(), collection, elems);
  out.reserve(out.size() + elems.size());

  for (const auto& elem : elems) {
    BoxObject box = read_box(reader, elem, slot_map);

    if (is_finite3(box.position)) {
      out.emplace_back(std::move(box));
    }
  }
}

template <typename ReaderT>
void fill_slots(const ReaderT& reader, const std::string& collection, const SlotMap& slot_map,
                std::vector<ParkingSlot>& out) {
  std::vector<typename ReaderT::Elem> elems;
  reader.collect(reader.root(), collection, elems);
  out.reserve(out.size() + elems.size());

  for (const auto& elem : elems) {
    ParkingSlot slot = read_slot(reader, elem, slot_map);

    if (is_finite3(slot.corners[0]) && is_finite3(slot.corners[1]) && is_finite3(slot.corners[2]) &&
        is_finite3(slot.corners[3])) {
      out.emplace_back(std::move(slot));
    }
  }
}

template <typename ReaderT>
void fill_polylines(const ReaderT& reader, const std::string& outer_path, const std::string& inner_path,
                    const SlotMap& slot_map, std::vector<Polyline>& out) {
  std::vector<typename ReaderT::Elem> outer;
  reader.collect(reader.root(), outer_path, outer);

  if (inner_path.empty()) {
    Polyline line;
    read_polyline_attributes(reader, reader.root(), slot_map, line);
    line.points.reserve(outer.size());

    for (const auto& elem : outer) {
      PolyPoint point = read_point(reader, elem, slot_map);

      if (point_is_finite(point)) {
        line.points.emplace_back(point);
      }
    }

    if (!line.points.empty()) {
      out.emplace_back(std::move(line));
    }

    return;
  }

  out.reserve(out.size() + outer.size());

  for (const auto& line_elem : outer) {
    const auto* filter = find_slot(slot_map, "__filter");

    if (filter != nullptr) {
      const double selected = reader.value(line_elem, *filter);

      if (!std::isfinite(selected) || selected == 0.0) {
        continue;
      }
    }

    Polyline line;
    read_polyline_attributes(reader, line_elem, slot_map, line);

    std::vector<typename ReaderT::Elem> inner;
    reader.collect(line_elem, inner_path, inner);
    line.points.reserve(inner.size());

    for (const auto& point_elem : inner) {
      PolyPoint point = read_point(reader, point_elem, slot_map);

      if (point_is_finite(point)) {
        line.points.emplace_back(point);
      }
    }

    if (!line.points.empty()) {
      out.emplace_back(std::move(line));
    }
  }
}

template <typename ReaderT>
void fill_cloud(const ReaderT& reader, const std::string& collection, const SlotMap& slot_map, Layer& out) {
  std::vector<typename ReaderT::Elem> elems;
  reader.collect(reader.root(), collection, elems);
  out.cloud.reserve(out.cloud.size() + elems.size());

  const bool has_value = find_slot(slot_map, "intensity") != nullptr;
  out.has_value_channel = out.has_value_channel || has_value;

  for (const auto& elem : elems) {
    CloudPoint point;
    read_double(reader, elem, slot_map, "x", point.x, true);
    read_double(reader, elem, slot_map, "y", point.y, true);
    read_double(reader, elem, slot_map, "z", point.z, true);

    if (has_value) {
      read_double(reader, elem, slot_map, "intensity", point.value);
    }

    if (std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.z)) {
      out.cloud.emplace_back(point);
    }
  }
}

template <typename ReaderT>
void fill_grid(const ReaderT& reader, const std::string& collection, const SlotMap& slot_map, Layer& out) {
  Grid& grid = out.grid;
  out.grid_valid = false;
  grid.origin_x = 0.0;
  grid.origin_y = 0.0;
  grid.origin_z = 0.0;
  grid.origin_yaw = 0.0;
  grid.resolution = 0.1;
  grid.width = 0;
  grid.height = 0;
  grid.cells.clear();

  std::vector<typename ReaderT::Elem> elems;
  reader.collect(reader.root(), collection, elems);

  if (elems.empty()) {
    return;
  }

  const auto& elem = elems.front();

  read_double(reader, elem, slot_map, "origin_x", grid.origin_x, true);
  read_double(reader, elem, slot_map, "origin_y", grid.origin_y, true);
  read_double(reader, elem, slot_map, "origin_z", grid.origin_z, true);
  read_double(reader, elem, slot_map, "origin_yaw", grid.origin_yaw, true);
  read_double(reader, elem, slot_map, "resolution", grid.resolution, true);
  read_uint32(reader, elem, slot_map, "width", grid.width);
  read_uint32(reader, elem, slot_map, "height", grid.height);

  const auto* mapping = find_slot(slot_map, "cells");

  if (mapping && !mapping->source.empty()) {
    std::vector<double> values;
    reader.collect_scalars(elem, mapping->source, values);
    grid.cells.reserve(values.size());

    for (const double value : values) {
      if (!std::isfinite(value)) {
        grid.cells.emplace_back(static_cast<int8_t>(-1));
        continue;
      }

      const double clamped = std::min(std::max(value, -128.0), 127.0);
      grid.cells.emplace_back(static_cast<int8_t>(std::llround(clamped)));
    }
  }

  const bool valid_dimensions =
      grid.width > 0 && grid.height > 0 && grid.width <= std::numeric_limits<size_t>::max() / grid.height;
  const size_t expected_cells = valid_dimensions ? static_cast<size_t>(grid.width) * grid.height : 0;
  out.grid_valid = valid_dimensions && std::isfinite(grid.origin_x) && std::isfinite(grid.origin_y) &&
                   std::isfinite(grid.origin_z) && std::isfinite(grid.origin_yaw) && std::isfinite(grid.resolution) &&
                   grid.resolution > 0.0 && grid.cells.size() == expected_cells;
}

template <typename ReaderT>
void decode_with_reader(const ReaderT& reader, const PerceptionConfig::MappingRule& rule, Layer& out) {
  out.type = rule.type;

  const std::vector<std::string> collections = split_paths(rule.collection.toStdString());
  const std::vector<std::string> inners = split_paths(rule.inner_collection.toStdString());

  for (size_t ci = 0; ci < collections.size(); ++ci) {
    const SlotMap slot_map = build_slot_map(rule, static_cast<int>(ci + 1));
    const std::string& collection = collections[ci];
    const std::string& inner = ci < inners.size() ? inners[ci] : inners.back();

    switch (rule.type) {
      case RenderType::kObjectDetection:
      case RenderType::kTrafficLight:
      case RenderType::kTrafficSign:
      case RenderType::kCameraFrustum:
      case RenderType::kCovarianceEllipse: {
        fill_boxes(reader, collection, slot_map, out.boxes);
        break;
      }

      case RenderType::kParkingSlot: {
        fill_slots(reader, collection, slot_map, out.parking_slots);
        break;
      }

      case RenderType::kPointCloud: {
        fill_cloud(reader, collection, slot_map, out);
        break;
      }

      case RenderType::kOccupancyGrid: {
        if (ci == 0) {
          fill_grid(reader, collection, slot_map, out);
        }

        break;
      }

      case RenderType::kLaneLine:
      case RenderType::kPrediction:
      case RenderType::kStopLine:
      case RenderType::kFreespace:
      case RenderType::kHdMap:
      case RenderType::kEgoTrajectory: {
        fill_polylines(reader, collection, inner, slot_map, out.polylines);
        break;
      }

      default: {
        break;
      }
    }
  }
}

void collect_proto_elements(const google::protobuf::Message* msg, const std::vector<PathToken>& tokens, size_t i,
                            std::vector<const google::protobuf::Message*>& out) {
  if (i >= tokens.size()) {
    out.emplace_back(msg);
    return;
  }

  if (tokens[i].is_index) {
    return;
  }

  const auto* field = msg->GetDescriptor()->FindFieldByName(tokens[i].name);

  if (!field || field->cpp_type() != google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE) {
    return;
  }

  const auto* ref = msg->GetReflection();
  const bool last = i + 1 == tokens.size();

  if (field->is_repeated()) {
    if (i + 1 < tokens.size() && tokens[i + 1].is_index) {
      const auto index = static_cast<int>(tokens[i + 1].index);

      if (index < 0 || index >= ref->FieldSize(*msg, field)) {
        return;
      }

      const auto* sub = &ref->GetRepeatedMessage(*msg, field, index);

      if (i + 2 >= tokens.size()) {
        out.emplace_back(sub);
      } else {
        collect_proto_elements(sub, tokens, i + 2, out);
      }

      return;
    }

    const int count = ref->FieldSize(*msg, field);

    if (last && count > 0 && out.empty()) {
      out.reserve(static_cast<size_t>(count));
    }

    for (int k = 0; k < count; ++k) {
      const auto* sub = &ref->GetRepeatedMessage(*msg, field, k);

      if (last) {
        out.emplace_back(sub);
      } else {
        collect_proto_elements(sub, tokens, i + 1, out);
      }
    }

    return;
  }

  if (proto_field_has_presence(field) && !ref->HasField(*msg, field)) {
    return;
  }

  const auto* sub = &ref->GetMessage(*msg, field);

  if (last) {
    out.emplace_back(sub);
  } else {
    collect_proto_elements(sub, tokens, i + 1, out);
  }
}

class ProtoReader final {
 public:
  using Elem = const google::protobuf::Message*;

  explicit ProtoReader(const google::protobuf::Message& root) : root_(&root) {}

  [[nodiscard]] Elem root() const { return root_; }

  void collect(Elem base, const std::string& path, std::vector<Elem>& out) const {
    if (path.empty()) {
      out.emplace_back(base);
      return;
    }

    const std::vector<PathToken>& tokens = tokenize_path_cached(path);

    if (tokens.empty()) {
      return;
    }

    collect_proto_elements(base, tokens, 0, out);
  }

  [[nodiscard]] double value(Elem elem, const perception::FieldMapping& mapping, bool* resolved_out = nullptr) const {
    double unresolved_return = 0.0;

    if (!mapping.expression.empty()) {
      const double evaluated = evaluate_expression(mapping.expression, [elem](const std::string& identifier) {
        double resolved = 0.0;
        return resolve_proto_numeric(*elem, identifier, resolved) ? resolved : std::numeric_limits<double>::quiet_NaN();
      });

      if (std::isfinite(evaluated)) {
        if (resolved_out != nullptr) {
          *resolved_out = true;
        }

        return evaluated;
      }

      unresolved_return = evaluated;
    } else {
      double resolved = 0.0;

      if (!mapping.source.empty() && resolve_proto_numeric(*elem, mapping.source, resolved)) {
        if (resolved_out != nullptr) {
          *resolved_out = true;
        }

        return resolved;
      }
    }

    double fallback = 0.0;
    const bool has_fallback = parse_numeric_default(mapping, fallback);

    if (resolved_out != nullptr) {
      *resolved_out = has_fallback;
    }

    return has_fallback ? fallback : unresolved_return;
  }

  [[nodiscard]] uint64_t uint64_value(Elem elem, const perception::FieldMapping& mapping) const {
    uint64_t resolved = 0;

    if (!mapping.expression.empty()) {
      const double evaluated = evaluate_expression(mapping.expression, [elem](const std::string& identifier) {
        double numeric_value = 0.0;
        return resolve_proto_numeric(*elem, identifier, numeric_value) ? numeric_value
                                                                       : std::numeric_limits<double>::quiet_NaN();
      });

      if (std::isfinite(evaluated)) {
        return to_uint64(evaluated);
      }
    } else if (!mapping.source.empty()) {
      if (resolve_proto_uint64(*elem, mapping.source, resolved)) {
        return resolved;
      }

      double numeric_value = 0.0;

      if (resolve_proto_numeric(*elem, mapping.source, numeric_value)) {
        return to_uint64(numeric_value);
      }
    }

    if (parse_uint64_default(mapping, resolved)) {
      return resolved;
    }

    double fallback = 0.0;
    return parse_numeric_default(mapping, fallback) ? to_uint64(fallback) : 0;
  }

  [[nodiscard]] std::string text(Elem elem, const perception::FieldMapping& mapping,
                                 bool* resolved_out = nullptr) const {
    if (!mapping.expression.empty()) {
      const double evaluated = evaluate_expression(mapping.expression, [elem](const std::string& identifier) {
        double resolved = 0.0;
        return resolve_proto_numeric(*elem, identifier, resolved) ? resolved : std::numeric_limits<double>::quiet_NaN();
      });

      if (std::isfinite(evaluated)) {
        if (resolved_out != nullptr) {
          *resolved_out = true;
        }

        return format_double_string(evaluated);
      }
    } else {
      std::string resolved;

      if (!mapping.source.empty() && resolve_proto_string(*elem, mapping.source, resolved)) {
        if (resolved_out != nullptr) {
          *resolved_out = true;
        }

        return resolved;
      }
    }

    if (resolved_out != nullptr) {
      *resolved_out = mapping.has_default_value;
    }

    return mapping.has_default_value ? mapping.default_value : std::string();
  }

  void collect_scalars(Elem base, const std::string& path, std::vector<double>& out) const {
    const std::vector<PathToken>& tokens = tokenize_path_cached(path);

    if (tokens.empty()) {
      return;
    }

    const google::protobuf::Message* current = base;

    for (size_t i = 0; i + 1 < tokens.size(); ++i) {
      if (tokens[i].is_index) {
        return;
      }

      const auto* field = current->GetDescriptor()->FindFieldByName(tokens[i].name);

      if (!field || field->cpp_type() != google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE || field->is_repeated()) {
        return;
      }

      current = &current->GetReflection()->GetMessage(*current, field);
    }

    if (tokens.back().is_index) {
      return;
    }

    const auto* field = current->GetDescriptor()->FindFieldByName(tokens.back().name);

    if (!field || !field->is_repeated() || !proto_type_is_numeric(field->cpp_type())) {
      return;
    }

    const auto* ref = current->GetReflection();
    const int count = ref->FieldSize(*current, field);
    out.reserve(out.size() + static_cast<size_t>(count));

    for (int i = 0; i < count; ++i) {
      out.emplace_back(proto_repeated_numeric(*current, field, i));
    }
  }

 private:
  const google::protobuf::Message* root_;
};

void collect_fbs_elements(FbsRef ref, const reflection::Schema& schema, const std::vector<PathToken>& tokens, size_t i,
                          std::vector<FbsRef>& out) {
  if (!ref.obj || (!ref.table && !ref.structure)) {
    return;
  }

  if (i >= tokens.size()) {
    out.emplace_back(ref);
    return;
  }

  if (tokens[i].is_index) {
    return;
  }

  const auto* field = find_fbs_field(*ref.obj, tokens[i].name);

  if (!field || !field->type()) {
    return;
  }

  const bool last = i + 1 == tokens.size();
  const auto base_type = field->type()->base_type();

  if (base_type == reflection::Obj) {
    const FbsRef child = fbs_child(ref, *field, schema);

    if (!child.obj || (!child.table && !child.structure)) {
      return;
    }

    if (last) {
      out.emplace_back(child);
    } else {
      collect_fbs_elements(child, schema, tokens, i + 1, out);
    }

    return;
  }

  if (base_type != reflection::Vector || field->type()->element() != reflection::Obj || ref.structure || !ref.table) {
    return;
  }

  if (i + 1 < tokens.size() && tokens[i + 1].is_index) {
    const FbsRef child = fbs_vector_child(ref, *field, schema, tokens[i + 1].index);

    if (!child.obj || (!child.table && !child.structure)) {
      return;
    }

    if (i + 2 >= tokens.size()) {
      out.emplace_back(child);
    } else {
      collect_fbs_elements(child, schema, tokens, i + 2, out);
    }

    return;
  }

  const auto* vec = flatbuffers::GetFieldAnyV(*ref.table, *field);
  const auto* elem_obj = fbs_object_at(schema, field->type()->index());

  if (!vec || !elem_obj) {
    return;
  }

  if (last) {
    out.reserve(out.size() + vec->size());
  }

  for (flatbuffers::uoffset_t k = 0; k < vec->size(); ++k) {
    FbsRef child;

    if (elem_obj->is_struct()) {
      const auto* elem_struct = flatbuffers::GetAnyVectorElemAddressOf<const flatbuffers::Struct>(
          vec, k, static_cast<size_t>(elem_obj->bytesize()));
      child = {nullptr, elem_struct, elem_obj};
    } else {
      const auto* elem_table = flatbuffers::GetAnyVectorElemPointer<const flatbuffers::Table>(vec, k);
      child = {elem_table, nullptr, elem_obj};
    }

    if (!child.table && !child.structure) {
      continue;
    }

    if (last) {
      out.emplace_back(child);
    } else {
      collect_fbs_elements(child, schema, tokens, i + 1, out);
    }
  }
}

class FbsReader final {
 public:
  using Elem = FbsRef;

  FbsReader(const flatbuffers::Table& root, const reflection::Schema& schema, const reflection::Object& root_obj)
      : root_{&root, nullptr, &root_obj}, schema_(&schema) {}

  [[nodiscard]] Elem root() const { return root_; }

  void collect(Elem base, const std::string& path, std::vector<Elem>& out) const {
    if (path.empty()) {
      out.emplace_back(base);
      return;
    }

    const std::vector<PathToken>& tokens = tokenize_path_cached(path);

    if (tokens.empty() || !schema_->objects()) {
      return;
    }

    collect_fbs_elements(base, *schema_, tokens, 0, out);
  }

  [[nodiscard]] double value(Elem elem, const perception::FieldMapping& mapping, bool* resolved_out = nullptr) const {
    double unresolved_return = 0.0;

    if (!mapping.expression.empty()) {
      const FbsRef ref = elem;
      const auto* schema = schema_;

      const double evaluated = evaluate_expression(mapping.expression, [ref, schema](const std::string& identifier) {
        double resolved = 0.0;
        return resolve_fbs_ref_numeric(ref, *schema, identifier, resolved) ? resolved
                                                                           : std::numeric_limits<double>::quiet_NaN();
      });

      if (std::isfinite(evaluated)) {
        if (resolved_out != nullptr) {
          *resolved_out = true;
        }

        return evaluated;
      }

      unresolved_return = evaluated;
    } else {
      double resolved = 0.0;

      if (!mapping.source.empty() && resolve_fbs_ref_numeric(elem, *schema_, mapping.source, resolved)) {
        if (resolved_out != nullptr) {
          *resolved_out = true;
        }

        return resolved;
      }
    }

    double fallback = 0.0;
    const bool has_fallback = parse_numeric_default(mapping, fallback);

    if (resolved_out != nullptr) {
      *resolved_out = has_fallback;
    }

    return has_fallback ? fallback : unresolved_return;
  }

  [[nodiscard]] uint64_t uint64_value(Elem elem, const perception::FieldMapping& mapping) const {
    uint64_t resolved = 0;

    if (!mapping.expression.empty()) {
      const FbsRef ref = elem;
      const auto* schema = schema_;

      const double evaluated = evaluate_expression(mapping.expression, [ref, schema](const std::string& identifier) {
        double numeric_value = 0.0;
        return resolve_fbs_ref_numeric(ref, *schema, identifier, numeric_value)
                   ? numeric_value
                   : std::numeric_limits<double>::quiet_NaN();
      });

      if (std::isfinite(evaluated)) {
        return to_uint64(evaluated);
      }
    } else if (!mapping.source.empty()) {
      if (resolve_fbs_ref_uint64(elem, *schema_, mapping.source, resolved)) {
        return resolved;
      }

      double numeric_value = 0.0;

      if (resolve_fbs_ref_numeric(elem, *schema_, mapping.source, numeric_value)) {
        return to_uint64(numeric_value);
      }
    }

    if (parse_uint64_default(mapping, resolved)) {
      return resolved;
    }

    double fallback = 0.0;
    return parse_numeric_default(mapping, fallback) ? to_uint64(fallback) : 0;
  }

  [[nodiscard]] std::string text(Elem elem, const perception::FieldMapping& mapping,
                                 bool* resolved_out = nullptr) const {
    if (!mapping.expression.empty()) {
      const FbsRef ref = elem;
      const auto* schema = schema_;

      const double evaluated = evaluate_expression(mapping.expression, [ref, schema](const std::string& identifier) {
        double resolved = 0.0;
        return resolve_fbs_ref_numeric(ref, *schema, identifier, resolved) ? resolved
                                                                           : std::numeric_limits<double>::quiet_NaN();
      });

      if (std::isfinite(evaluated)) {
        if (resolved_out != nullptr) {
          *resolved_out = true;
        }

        return format_double_string(evaluated);
      }
    } else {
      std::string resolved;

      if (!mapping.source.empty() && resolve_fbs_ref_string(elem, *schema_, mapping.source, resolved)) {
        if (resolved_out != nullptr) {
          *resolved_out = true;
        }

        return resolved;
      }
    }

    if (resolved_out != nullptr) {
      *resolved_out = mapping.has_default_value;
    }

    return mapping.has_default_value ? mapping.default_value : std::string();
  }

  void collect_scalars(Elem base, const std::string& path, std::vector<double>& out) const {
    const std::vector<PathToken>& tokens = tokenize_path_cached(path);

    if (tokens.empty() || !schema_->objects()) {
      return;
    }

    FbsRef current = base;

    if (!current.obj || (!current.table && !current.structure)) {
      return;
    }

    for (size_t i = 0; i + 1 < tokens.size(); ++i) {
      if (tokens[i].is_index) {
        return;
      }

      const auto* field = find_fbs_field(*current.obj, tokens[i].name);

      if (!field || !field->type() || field->type()->base_type() != reflection::Obj) {
        return;
      }

      current = fbs_child(current, *field, *schema_);

      if (!current.obj || (!current.table && !current.structure)) {
        return;
      }
    }

    if (tokens.back().is_index) {
      return;
    }

    const auto* field = find_fbs_field(*current.obj, tokens.back().name);

    if (!field || !field->type() || !current.table || field->type()->base_type() != reflection::Vector ||
        !fbs_type_is_numeric(field->type()->element())) {
      return;
    }

    const auto* vec = flatbuffers::GetFieldAnyV(*current.table, *field);

    if (!vec) {
      return;
    }

    out.reserve(out.size() + vec->size());

    for (flatbuffers::uoffset_t i = 0; i < vec->size(); ++i) {
      out.emplace_back(flatbuffers::GetAnyVectorElemF(vec, field->type()->element(), i));
    }
  }

 private:
  Elem root_;
  const reflection::Schema* schema_;
};

class ZerocopyReader final {
 public:
  struct Elem final {
    std::string collection;
    size_t index{0};
    bool indexed{false};
  };

  bool reset(const vlink::Bytes& raw, const std::string& ser) {
    point_fields_.clear();
    point_field_indices_.clear();

    if (!parser_.parse(ser, raw)) {
      return false;
    }

    if (parser_.type() == vlink::zerocopy::MessageParser::Type::kPointCloud) {
      point_fields_ = parser_.element_fields("data");
      point_field_indices_.reserve(point_fields_.size());

      for (size_t i = 0; i < point_fields_.size(); ++i) {
        point_field_indices_.emplace(point_fields_[i].name, i);
      }
    }

    return true;
  }

  [[nodiscard]] Elem root() const { return {}; }

  void collect(const Elem& base, const std::string& path, std::vector<Elem>& out) const {
    if (path.empty()) {
      out.emplace_back(base);
      return;
    }

    const size_t count = parser_.collection_size(path);

    if (count == 0) {
      return;
    }

    out.reserve(out.size() + count);

    for (size_t i = 0; i < count; ++i) {
      out.emplace_back(Elem{path, i, true});
    }
  }

  [[nodiscard]] double value(const Elem& elem, const perception::FieldMapping& mapping,
                             bool* resolved_out = nullptr) const {
    double unresolved_return = 0.0;

    if (!mapping.expression.empty()) {
      auto resolve = [this, &elem](const std::string& identifier) {
        double resolved = 0.0;
        return numeric(elem, identifier, resolved) ? resolved : std::numeric_limits<double>::quiet_NaN();
      };

      const double evaluated = evaluate_expression(mapping.expression, resolve);

      if (std::isfinite(evaluated)) {
        if (resolved_out != nullptr) {
          *resolved_out = true;
        }

        return evaluated;
      }

      unresolved_return = evaluated;
    } else {
      double resolved = 0.0;

      if (!mapping.source.empty() && numeric(elem, mapping.source, resolved)) {
        if (resolved_out != nullptr) {
          *resolved_out = true;
        }

        return resolved;
      }
    }

    double fallback = 0.0;
    const bool has_fallback = parse_numeric_default(mapping, fallback);

    if (resolved_out != nullptr) {
      *resolved_out = has_fallback;
    }

    return has_fallback ? fallback : unresolved_return;
  }

  [[nodiscard]] uint64_t uint64_value(const Elem& elem, const perception::FieldMapping& mapping) const {
    uint64_t resolved = 0;

    if (!mapping.expression.empty()) {
      auto resolve = [this, &elem](const std::string& identifier) {
        double numeric_value = 0.0;
        return numeric(elem, identifier, numeric_value) ? numeric_value : std::numeric_limits<double>::quiet_NaN();
      };

      const double evaluated = evaluate_expression(mapping.expression, resolve);

      if (std::isfinite(evaluated)) {
        return to_uint64(evaluated);
      }
    } else if (!mapping.source.empty()) {
      vlink::zerocopy::MessageParser::Value parsed_value;
      bool parsed = false;

      if (elem.indexed) {
        parsed = parser_.value(elem.collection, elem.index, mapping.source, parsed_value);
      } else {
        parsed = parser_.value(mapping.source, parsed_value);
      }

      if (parsed) {
        const auto* unsigned_value = std::get_if<uint64_t>(&parsed_value);

        if (unsigned_value != nullptr) {
          return *unsigned_value;
        }

        const auto* signed_value = std::get_if<int64_t>(&parsed_value);

        if (signed_value != nullptr) {
          return *signed_value > 0 ? static_cast<uint64_t>(*signed_value) : 0;
        }
      }

      double numeric_value = 0.0;

      if (numeric(elem, mapping.source, numeric_value)) {
        return to_uint64(numeric_value);
      }
    }

    if (parse_uint64_default(mapping, resolved)) {
      return resolved;
    }

    double fallback = 0.0;
    return parse_numeric_default(mapping, fallback) ? to_uint64(fallback) : 0;
  }

  [[nodiscard]] std::string text(const Elem& elem, const perception::FieldMapping& mapping,
                                 bool* resolved_out = nullptr) const {
    if (!mapping.expression.empty()) {
      auto resolve = [this, &elem](const std::string& identifier) {
        double resolved = 0.0;
        return numeric(elem, identifier, resolved) ? resolved : std::numeric_limits<double>::quiet_NaN();
      };

      const double evaluated = evaluate_expression(mapping.expression, resolve);

      if (std::isfinite(evaluated)) {
        if (resolved_out != nullptr) {
          *resolved_out = true;
        }

        return format_double_string(evaluated);
      }
    } else {
      std::string resolved;

      if (!mapping.source.empty() && text_value(elem, mapping.source, resolved)) {
        if (resolved_out != nullptr) {
          *resolved_out = true;
        }

        return resolved;
      }
    }

    if (resolved_out != nullptr) {
      *resolved_out = mapping.has_default_value;
    }

    return mapping.has_default_value ? mapping.default_value : std::string();
  }

  void collect_scalars(const Elem&, const std::string& path, std::vector<double>& out) const {
    const size_t count = parser_.collection_size(path);
    out.reserve(out.size() + count);

    for (size_t i = 0; i < count; ++i) {
      double value = 0.0;
      bool precision_loss = false;

      if (parser_.numeric(path, i, "value", value, &precision_loss)) {
        warn_precision_loss(precision_loss);
        out.emplace_back(value);
      }
    }
  }

 private:
  bool numeric(const Elem& elem, const std::string& field, double& out) const {
    bool precision_loss = false;
    bool parsed = false;

    if (elem.indexed) {
      if (parser_.type() == vlink::zerocopy::MessageParser::Type::kPointCloud) {
        const auto iter = point_field_indices_.find(field);

        if (iter != point_field_indices_.end()) {
          parsed = parser_.numeric(elem.collection, elem.index, point_fields_[iter->second], out, &precision_loss);
        }
      } else {
        parsed = parser_.numeric(elem.collection, elem.index, field, out, &precision_loss);
      }
    } else {
      parsed = parser_.numeric(field, out, &precision_loss);
    }

    if VLIKELY (parsed) {
      warn_precision_loss(precision_loss);
    }

    return parsed;
  }

  static void warn_precision_loss(bool precision_loss) {
    static std::atomic_bool warned{false};

    if VUNLIKELY (precision_loss && !warned.exchange(true, std::memory_order_relaxed)) {
      MLOG_W("Perception expression input exceeds the exact integer range of ExprTk double values (2^53)");
    }
  }

  bool text_value(const Elem& elem, const std::string& field, std::string& out) const {
    if (elem.indexed) {
      return parser_.text(elem.collection, elem.index, field, out);
    }

    return parser_.text(field, out);
  }

  vlink::zerocopy::MessageParser parser_;
  std::vector<vlink::zerocopy::MessageParser::Field> point_fields_;
  std::unordered_map<std::string, size_t> point_field_indices_;
};

bool is_hud_text_slot(const std::string& slot) {
  return slot == "gear" || slot == "turn_signal" || slot == "drive_mode";
}

template <typename ReaderT>
void fill_hud(const ReaderT& reader, const PerceptionConfig::MappingRule& rule, std::vector<HudField>& out) {
  out.reserve(rule.field_mappings.size());

  for (const auto& mapping : rule.field_mappings) {
    if (mapping.target.empty()) {
      continue;
    }

    HudField field;
    field.slot = mapping.target;
    field.is_text = is_hud_text_slot(mapping.target);

    bool resolved = false;

    if (field.is_text) {
      field.text = reader.text(reader.root(), mapping, &resolved);
    } else {
      field.value = reader.value(reader.root(), mapping, &resolved);
    }

    if (!resolved) {
      continue;
    }

    out.emplace_back(std::move(field));
  }
}

bool decode_zerocopy(const vlink::Bytes& raw, const std::string& ser, const PerceptionConfig::MappingRule& rule,
                     Layer& out) {
  ZerocopyReader reader;

  if (!reader.reset(raw, ser)) {
    return false;
  }

  decode_with_reader(reader, rule, out);
  return true;
}

bool decode_hud_zerocopy(const vlink::Bytes& raw, const std::string& ser, const PerceptionConfig::MappingRule& rule,
                         std::vector<HudField>& out) {
  ZerocopyReader reader;

  if (!reader.reset(raw, ser)) {
    return false;
  }

  fill_hud(reader, rule, out);
  return true;
}

bool decode_zerocopy_batch(const vlink::Bytes& raw, const std::string& ser,
                           const std::vector<PerceptionConfig::MappingRule>& mappings,
                           const std::vector<PerceptionConfig::MappingRule>& hud_bindings, std::vector<Layer>& layers,
                           std::vector<std::vector<HudField>>& hud_fields) {
  ZerocopyReader reader;

  if (!reader.reset(raw, ser)) {
    return false;
  }

  layers.clear();
  layers.resize(mappings.size());

  for (size_t i = 0; i < mappings.size(); ++i) {
    decode_with_reader(reader, mappings[i], layers[i]);
  }

  hud_fields.clear();
  hud_fields.resize(hud_bindings.size());

  for (size_t i = 0; i < hud_bindings.size(); ++i) {
    fill_hud(reader, hud_bindings[i], hud_fields[i]);
  }

  return true;
}

void decode_proto(const google::protobuf::Message& root, const PerceptionConfig::MappingRule& rule, Layer& out) {
  const ProtoReader reader(root);
  decode_with_reader(reader, rule, out);
}

void decode_fbs(const flatbuffers::Table& root, const reflection::Schema& schema, const reflection::Object& root_obj,
                const PerceptionConfig::MappingRule& rule, Layer& out) {
  const FbsReader reader(root, schema, root_obj);
  decode_with_reader(reader, rule, out);
}

void decode_hud_proto(const google::protobuf::Message& root, const PerceptionConfig::MappingRule& rule,
                      std::vector<HudField>& out) {
  const ProtoReader reader(root);
  fill_hud(reader, rule, out);
}

void decode_hud_fbs(const flatbuffers::Table& root, const reflection::Schema& schema,
                    const reflection::Object& root_obj, const PerceptionConfig::MappingRule& rule,
                    std::vector<HudField>& out) {
  const FbsReader reader(root, schema, root_obj);
  fill_hud(reader, rule, out);
}

}  // namespace mapping
}  // namespace perception

// NOLINTEND
