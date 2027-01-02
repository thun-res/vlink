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
 * @file license_check.h
 * @brief Tracks the trial period from the first node initialization.
 *
 * @details
 * With @c VLINK_ENABLE_CHECK_LICENSE enabled, @c NodeImpl::init_ext() creates one
 * @c LicenseCheck shared by all nodes.  An @c ElapsedTimer measures the trial period
 * independently of the simulation clock.
 *
 * @par Trial checks
 *
 * @verbatim
 *   First node ----> immediate check ---+
 *                                       |
 *   MessageLoop ---> every 10 seconds --+--> do_check()
 *                                                |
 *                          +---------------------+-------------------+
 *                          v                                         v
 *                    Under 10 minutes                       10 minutes or more
 *                          |                                         |
 *                          v                                         v
 *                 Log seconds remaining                           abort()
 * @endverbatim
 */

#pragma once

#include <memory>

#include "./base/message_loop.h"

namespace vlink {

/**
 * @class LicenseCheck
 * @brief Owns the message loop and timer for the shared trial period.
 */
class LicenseCheck final : protected MessageLoop {
 public:
  /**
   * @brief Starts the periodic timer and performs the first check on the calling thread.
   */
  LicenseCheck();

  /**
   * @brief Stops the loop and waits for it to exit during normal shutdown.
   */
  ~LicenseCheck() override;

  /**
   * @brief Reports the remaining trial time or aborts the process once the period expires.
   */
  void do_check();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;

  VLINK_DISALLOW_COPY_AND_ASSIGN(LicenseCheck)
};

}  // namespace vlink
