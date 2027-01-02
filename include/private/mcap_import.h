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

/**
 * @file mcap_import.h
 * @brief Configures the MCAP headers shared by the VCAP reader and writer.
 *
 * @details
 * Include this header before any MCAP headers so that all translation units use the
 * same compression settings.  Only @c mcap_import.cc defines @c MCAP_IMPLEMENTATION.
 *
 * @par Include paths
 *
 * @verbatim
 *   vcap_reader.cc ---+
 *   vcap_writer.cc ---+----> mcap_import.h ----+----> mcap/reader.hpp
 *   mcap_import.cc ---+           |            +----> mcap/writer.hpp
 *                                 |
 *                                 +-- MCAP_COMPRESSION_NO_LZ4    always
 *                                 +-- MCAP_COMPRESSION_NO_ZSTD   unless VLINK_ENABLE_ZSTD is set
 * @endverbatim
 *
 * @note An existing @c MCAP_PUBLIC definition takes precedence over the empty default.
 */

#pragma once

#ifndef VLINK_ENABLE_ZSTD
#ifndef MCAP_COMPRESSION_NO_ZSTD
#define MCAP_COMPRESSION_NO_ZSTD
#endif
#endif

#ifndef MCAP_COMPRESSION_NO_LZ4
#define MCAP_COMPRESSION_NO_LZ4
#endif

#ifndef MCAP_PUBLIC
#define MCAP_PUBLIC
#endif

#include <mcap/reader.hpp>
#include <mcap/writer.hpp>
