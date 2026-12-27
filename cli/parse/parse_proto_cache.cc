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

#include "./parse_proto_cache.h"

#ifdef VLINK_HAS_PROTOBUF_COMPILER

#include <google/protobuf/descriptor.h>
#include <google/protobuf/dynamic_message.h>

#ifdef VLINK_HAS_FBS_COMPILER
#include <flatbuffers/reflection.h>
#endif

#include <limits>
#include <utility>

#include "./parse_context.h"
#include "./parse_extract.h"
#include "./parse_path.h"

namespace vlink::parse {

// MessageCache
MessageCache::MessageCache(ProtoRuntime runtime, [[maybe_unused]] const std::string& fbs_dir,
                           [[maybe_unused]] const std::vector<std::string>& fbs_dirs)
    : runtime_(std::move(runtime)) {
#ifdef VLINK_HAS_FBS_COMPILER
  for (const auto& dir : fbs_dirs) {
    fbs_dirs_.emplace_back(utf8_to_path(dir));
  }

  if (!fbs_dir.empty()) {
    fbs_dirs_.emplace_back(utf8_to_path(fbs_dir));
  }
#endif
}

google::protobuf::Message* MessageCache::get_proto(const std::string& ser, const Bytes* data) {
  if (!runtime_.factory) {
    return nullptr;
  }

  auto [iter, inserted] = cache_.try_emplace(ser);

  if (inserted) {
    const auto* descriptor = lookup_descriptor(ser);
    const auto* prototype = descriptor ? runtime_.factory->GetPrototype(descriptor) : nullptr;

    if (prototype) {
      iter->second.reset(prototype->New());
    }
  }

  auto* message = iter->second.get();

  if (message && data &&
      (data->size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
       !message->ParseFromArray(data->data(), static_cast<int>(data->size())))) {
    return nullptr;
  }

  return message;
}

#ifdef VLINK_HAS_FBS_COMPILER

flatbuffers::Parser* MessageCache::get_fbs(const std::string& ser, const Bytes* data) {
  auto [iter, inserted] = fbs_cache_.try_emplace(ser);
  auto& parser = iter->second;

  if (inserted) {
    if (runtime_.plugin) {
      auto* plugin_parser = static_cast<flatbuffers::Parser*>(runtime_.plugin->create_flatbuffers_parser(ser));

      if (plugin_parser) {
        parser = std::shared_ptr<flatbuffers::Parser>(runtime_.plugin, plugin_parser);
      }
    }

    for (const auto& dir : fbs_dirs_) {
      if (parser) {
        break;
      }

      import_fbs(parser, ser, dir, dir);
    }

    if (parser) {
      const bool size_prefixed = std::exchange(parser->opts.size_prefixed, false);
      parser->Serialize();
      parser->opts.size_prefixed = size_prefixed;
      flatbuffers::Verifier verifier(parser->builder_.GetBufferPointer(), parser->builder_.GetSize());

      if VUNLIKELY (!reflection::VerifySchemaBuffer(verifier) ||
                    !reflection::GetSchema(parser->builder_.GetBufferPointer())->root_table()) {
        parser.reset();
      }
    }

    if VUNLIKELY (!parser && data) {
      print_parse_diagnostic("Warning: No FlatBuffers schema for '", ser, "'. Use --fbs_dir or --schema_plugin.");
    }
  }

  if (parser && data) {
    using flatbuffers::soffset_t;
    using flatbuffers::uoffset_t;

    const auto& schema = *reflection::GetSchema(parser->builder_.GetBufferPointer());
    const auto& root = *schema.root_table();

    if VUNLIKELY (data->size() < FLATBUFFERS_MIN_BUFFER_SIZE ||
                  !(parser->opts.size_prefixed
                        ? flatbuffers::VerifySizePrefixed(schema, root, data->data(), data->size())
                        : flatbuffers::Verify(schema, root, data->data(), data->size()))) {
      return nullptr;
    }
  }

  return parser.get();
}

#endif

size_t MessageCache::extract_fields(const std::string& ser, SchemaType type, const Bytes& data,
                                    std::vector<VariantType>& values) {
  const auto& ctx = ParseContext::get();
  zerocopy::MessageParser parser;
  const bool zerocopy_parsed = type == SchemaType::kZeroCopy && parser.parse(ser, data);
  const auto* proto = type == SchemaType::kProtobuf ? get_proto(ser, &data) : nullptr;
#ifdef VLINK_HAS_FBS_COMPILER
  const auto* fbs = type == SchemaType::kFlatbuffers ? get_fbs(ser, &data) : nullptr;
#endif

  size_t count = 0;
  values.clear();
  values.reserve(ctx.field_specs.size());

  for (size_t i = 0; i < ctx.field_specs.size(); ++i) {
    VariantType val;
    bool found = false;

    if (zerocopy_parsed) {
      found = extract_zerocopy_value(parser, ctx.field_specs[i], val);
    } else if (proto) {
      found = extract_proto_value(*proto, ctx.field_paths[i], 0, val);
#ifdef VLINK_HAS_FBS_COMPILER
    } else if (fbs) {
      found = extract_fbs_value(*fbs, data, ctx.field_paths[i], val);
#endif
    }

    count += static_cast<size_t>(found);
    values.emplace_back(found ? std::move(val) : VariantType{std::string{"N/A"}});
  }

  return count;
}

const google::protobuf::Descriptor* MessageCache::lookup_descriptor(const std::string& ser) {
  if (runtime_.plugin) {
    const auto* descriptor =
        static_cast<const google::protobuf::Descriptor*>(runtime_.plugin->search_protobuf_descriptor(ser));

    if (descriptor != nullptr) {
      return descriptor;
    }
  }

  if (runtime_.pool != nullptr) {
    return runtime_.pool->FindMessageTypeByName(ser);
  }

  return nullptr;
}

}  // namespace vlink::parse

#endif
