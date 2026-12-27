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

#include "./eproto_common.h"

#ifdef VLINK_HAS_PROTOBUF_COMPILER

static void import_protos(google::protobuf::compiler::Importer* importer, const std::filesystem::path& root_dir,
                          const std::filesystem::path& sub_dir, const google::protobuf::DescriptorPool*& pool,
                          int depth = 0) {
  if VUNLIKELY (depth >= 100) {
    return;
  }

  std::vector<std::filesystem::directory_entry> file_list;

  try {
    for (const auto& entry : std::filesystem::directory_iterator(sub_dir)) {
      if VUNLIKELY (file_list.size() >= 1000) {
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
    std::error_code ec;

    if (file.is_regular_file(ec) && !ec && file.path().extension() == ".proto") {
      try {
#ifdef _WIN32
        auto relative_path = vlink::Helpers::path_to_string(std::filesystem::relative(file.path(), root_dir));
        std::replace(relative_path.begin(), relative_path.end(), '\\', '/');
#else
        auto relative_path = std::filesystem::relative(file.path(), root_dir).string();
#endif
        const auto* ptr = importer->Import(relative_path);

        if (ptr) {
          pool = ptr->pool();
        }
      } catch (std::filesystem::filesystem_error&) {
        continue;
      }
    } else {
      ec.clear();
      const bool is_symlink = file.is_symlink(ec);

      if (!ec && !is_symlink && file.is_directory(ec) && !ec) {
        import_protos(importer, root_dir, file.path(), pool, depth + 1);
      }
    }
  }
}

int ProtoMessage::load(const std::string& proto_dir, const std::string& target_ser) {
  const google::protobuf::Descriptor* descriptor = nullptr;

  auto schema_interface = vlink::SchemaPluginManager::get().get_interface();

  if (schema_interface) {
    descriptor =
        static_cast<const google::protobuf::Descriptor*>(schema_interface->search_protobuf_descriptor(target_ser));
  } else {
    if VUNLIKELY (proto_dir.empty()) {
      std::cerr << "Must set proto dir [-d], set env 'VLINK_PROTO_DIR', run 'vlink-eproto import <dir>', or load "
                   "VLINK_SCHEMA_PLUGIN."
                << std::endl;
      return 1;
    }

    const google::protobuf::DescriptorPool* pool = nullptr;

    try {
      const auto path = utf8_to_path(proto_dir);
      const auto status = std::filesystem::status(path);

      if VUNLIKELY (!std::filesystem::is_directory(status)) {
        std::cerr << (std::filesystem::exists(status) ? "Proto dir is not a directory." : "Proto dir does not exist.")
                  << std::endl;
        return -1;
      }

      source_tree = std::make_unique<google::protobuf::compiler::DiskSourceTree>();
      importer = std::make_unique<google::protobuf::compiler::Importer>(source_tree.get(), nullptr);
      source_tree->MapPath("", vlink::Helpers::path_to_string(path));

      import_protos(importer.get(), path, path, pool);
    } catch (const std::filesystem::filesystem_error& e) {
      std::cerr << e.what() << std::endl;
      return -1;
    }

    if VUNLIKELY (!pool) {
      std::cerr << "Import proto dir failed." << std::endl;
      return -1;
    }

    descriptor = pool->FindMessageTypeByName(target_ser);
  }

  if VUNLIKELY (!descriptor) {
    std::cerr << "Cannot find ser." << std::endl;
    return -1;
  }

  message.reset(factory.GetPrototype(descriptor)->New());

  if VUNLIKELY (!message) {
    std::cerr << "Create root msg failed." << std::endl;
    return -1;
  }

  return 0;
}

#endif
