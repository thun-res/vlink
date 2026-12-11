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

/**
 * @file launcher_api.h
 * @brief Client and module development umbrella header for VLink Launcher (@c vlink::launcher_api).
 *
 * @details
 * Include @c \<vlink/external/launcher_api.h\> when implementing business modules, Cyber RT-style
 * message-driven components, C++20 coroutine modules, standalone @c VLINK_LAUNCHER_MAIN binaries,
 * or supervised processes calling @c LauncherNotify.  To embed the orchestrator server itself,
 * include @c \<vlink/external/launcher_server.h\> and link @c vlink::launcher_server.
 *
 * @par Header Composition
 * @code
 *  +-------------------------------------------------------------------+
 *  |                vlink/external/launcher_api.h                      |
 *  +-------------------------------------------------------------------+
 *           |                         |                        |
 *           v                         v                        v
 *  +------------------+    +---------------------+   +--------------------+
 *  | launcher/        |    | launcher/           |   | launcher/          |
 *  | scheduler.h      |    | module.h            |   | component.h        |
 *  +------------------+    +---------------------+   +--------------------+
 *  | LauncherScheduler|    | LauncherModule      |   | LauncherComponent  |
 *  | DAG & Dual Timer |    | LauncherContext     |   | Cyber RT Multi-Ch  |
 *  | C++20 Co Awaiter |    | LauncherNotify      |   | Latest-Only Strand |
 *  |                  |    | LauncherCoroutine   |   |                    |
 *  +------------------+    +---------------------+   +--------------------+
 * @endcode
 *
 * @par Included Headers
 * | Header                                 | Primary Symbols                                                  |
 * | -------------------------------------- | ---------------------------------------------------------------- |
 * | @c vlink/external/launcher/scheduler.h | @c vlink::LauncherScheduler, dual-backend timers, DAG, C++20     |
 * | @c vlink/external/launcher/module.h    | @c LauncherModule, @c LauncherContext, @c LauncherNotify, macros |
 * | @c vlink/external/launcher/component.h | @c vlink::LauncherComponent\<Msg0T, AuxMsgT...\>                 |
 *
 * @par Example
 * @code
 * #include <vlink/external/launcher_api.h>
 *
 * class MyNode final : public vlink::LauncherComponent<std::string> {
 *  public:
 *   MyNode() : LauncherComponent({"intra://demo/input"}) {}
 *
 *  protected:
 *   void on_proc(vlink::LauncherContext& ctx, const std::string& msg) override {
 *     (void)ctx.heartbeat();
 *     (void)msg;
 *   }
 * };
 *
 * VLINK_LAUNCHER_MODULE(MyNode)
 * @endcode
 *
 * @see launcher_server.h, launcher/scheduler.h, launcher/module.h, launcher/component.h
 */

#pragma once

#include "./launcher/component.h"
#include "./launcher/module.h"
#include "./launcher/scheduler.h"
