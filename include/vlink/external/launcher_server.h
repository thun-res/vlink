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
 * @file launcher_server.h
 * @brief Orchestrator server, process host, and cross-process instance control header (@c vlink::launcher_server).
 *
 * @details
 * Include @c \<vlink/external/launcher_server.h\> when embedding @c vlink::Launcher, supervising
 * TOML manifests via @c Launcher::serve(), querying or stopping running launcher instances via
 * @c Launcher::list_instances() / @c query_instance() / @c stop_instance(), or implementing a custom
 * managed process host via @c try_run_launcher_host().
 *
 * @par Header Composition
 * @code
 *  +-------------------------------------------------------------------+
 *  |                vlink/external/launcher_server.h                   |
 *  +-------------------------------------------------------------------+
 *                                   |
 *                                   v
 *  +-------------------------------------------------------------------+
 *  |                     launcher/launcher.h                           |
 *  |  vlink::Launcher · LauncherClient · serve() / start() / stop()    |
 *  |  list/query/control/wait_instance_ready/stop_instance()           |
 *  +-------------------------------------------------------------------+
 *                                   |
 *                                   v
 *  +-------------------------------------------------------------------+
 *  |                     launcher/scheduler.h                          |
 *  |  vlink::LauncherScheduler · DAG · Timers · C++20 Coroutines       |
 *  +-------------------------------------------------------------------+
 * @endcode
 *
 * @par Target Separation
 * | Target                    | Header                              | Consumer                                   |
 * | ------------------------- | ----------------------------------- | ------------------------------------------ |
 * | @c vlink::launcher_api    | @c vlink/external/launcher_api.h    | Plugins, standalone modules, daemons       |
 * | @c vlink::launcher_server | @c vlink/external/launcher_server.h | Embedded orchestrator, @c vlink-launcher   |
 *
 * @par Example
 * @code
 * #include <vlink/external/launcher_server.h>
 *
 * int main() {
 *   vlink::Launcher launcher;
 *   std::string err;
 *   if (!launcher.load_file("app.toml", &err)) {
 *     return 1;
 *   }
 *   return launcher.serve({}, true, &err);
 * }
 * @endcode
 *
 * @see launcher_api.h, launcher/launcher.h
 */

#pragma once

#include "./launcher/launcher.h"
