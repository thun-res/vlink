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

#include <vlink/base/macros.h>
//
#include <cstddef>
#include <cstdint>
#include <limits>

namespace vlink {

[[nodiscard]] inline bool is_valid_utf8(const uint8_t* data, size_t size,
                                        size_t maximum = std::numeric_limits<size_t>::max()) noexcept {
  size_t position = 0;
  size_t count = 0;

  while (position < size) {
    const uint8_t first = data[position];

    if VLIKELY (first <= 0x7FU) {
      ++position;

      if (maximum != std::numeric_limits<size_t>::max()) {
        ++count;

        if VUNLIKELY (count > maximum) {
          return false;
        }
      }

      continue;
    }

    size_t continuation_count = 0;
    uint8_t second_min = 0x80U;
    uint8_t second_max = 0xBFU;

    if (first >= 0xC2U && first <= 0xDFU) {
      continuation_count = 1U;
    } else if (first >= 0xE0U && first <= 0xEFU) {
      continuation_count = 2U;
      second_min = first == 0xE0U ? 0xA0U : 0x80U;
      second_max = first == 0xEDU ? 0x9FU : 0xBFU;
    } else if (first >= 0xF0U && first <= 0xF4U) {
      continuation_count = 3U;
      second_min = first == 0xF0U ? 0x90U : 0x80U;
      second_max = first == 0xF4U ? 0x8FU : 0xBFU;
    } else {
      return false;
    }

    if VUNLIKELY (continuation_count > size - position - 1U) {
      return false;
    }

    const uint8_t second = data[position + 1U];

    if VUNLIKELY (second < second_min || second > second_max) {
      return false;
    }

    for (size_t index = 2U; index <= continuation_count; ++index) {
      const uint8_t continuation = data[position + index];

      if VUNLIKELY (continuation < 0x80U || continuation > 0xBFU) {
        return false;
      }
    }

    position += continuation_count + 1U;

    if (maximum != std::numeric_limits<size_t>::max()) {
      ++count;

      if VUNLIKELY (count > maximum) {
        return false;
      }
    }
  }

  return true;
}

}  // namespace vlink
