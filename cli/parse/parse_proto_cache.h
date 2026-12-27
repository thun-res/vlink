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

#pragma once

#include "./parse_features.h"

#ifdef VLINK_HAS_PROTOBUF_COMPILER

#include <google/protobuf/message.h>

#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "./parse_schema.h"
#include "./parse_types.h"

namespace vlink::parse {

class MessageCache final {
 public:
  MessageCache(ProtoRuntime runtime, const std::string& fbs_dir, const std::vector<std::string>& fbs_dirs = {});

  google::protobuf::Message* get_proto(const std::string& ser, const Bytes* data = nullptr);

#ifdef VLINK_HAS_FBS_COMPILER
  flatbuffers::Parser* get_fbs(const std::string& ser, const Bytes* data = nullptr);
#endif

  size_t extract_fields(const std::string& ser, SchemaType type, const Bytes& data, std::vector<VariantType>& values);

 private:
  const google::protobuf::Descriptor* lookup_descriptor(const std::string& ser);

  ProtoRuntime runtime_;
  std::unordered_map<std::string, std::unique_ptr<google::protobuf::Message>> cache_;
#ifdef VLINK_HAS_FBS_COMPILER
  std::vector<std::filesystem::path> fbs_dirs_;
  std::unordered_map<std::string, std::shared_ptr<flatbuffers::Parser>> fbs_cache_;
#endif
};

}  // namespace vlink::parse

#endif
