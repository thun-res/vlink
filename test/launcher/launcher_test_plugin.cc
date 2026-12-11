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

#include "./test_modules.h"

using vlink_launcher_test::AlgoControlLoop;
using vlink_launcher_test::AlgoFusionInference;
using vlink_launcher_test::AlgoImuSensor;
using vlink_launcher_test::AlgoPlannerModule;
using vlink_launcher_test::AlgoPointCloudSensor;
using vlink_launcher_test::BytesPerceptionNode;
using vlink_launcher_test::CoroutineProbeModule;
using vlink_launcher_test::FusionComponent;
using vlink_launcher_test::IntraPubModule;
using vlink_launcher_test::IntraSubModule;
using vlink_launcher_test::PlannerSinkNode;
using vlink_launcher_test::ProbeModule;
using vlink_launcher_test::ThrowingCtorModule;
using vlink_launcher_test::TimerProbeModule;
using vlink_launcher_test::TriSensorFusionComponent;
#ifdef VLINK_ENABLE_COROUTINE
using vlink_launcher_test::DeclarativeCoroModule;
#endif

VLINK_LAUNCHER_MODULE_BEGIN()
VLINK_LAUNCHER_MODULE_CLASS(ProbeModule)
VLINK_LAUNCHER_MODULE_CLASS(ThrowingCtorModule)
VLINK_LAUNCHER_MODULE_CLASS(IntraPubModule)
VLINK_LAUNCHER_MODULE_CLASS(IntraSubModule)
VLINK_LAUNCHER_MODULE_CLASS(CoroutineProbeModule)
VLINK_LAUNCHER_MODULE_CLASS(FusionComponent)
VLINK_LAUNCHER_MODULE_CLASS(TimerProbeModule)
VLINK_LAUNCHER_MODULE_CLASS(BytesPerceptionNode)
VLINK_LAUNCHER_MODULE_CLASS(PlannerSinkNode)
VLINK_LAUNCHER_MODULE_CLASS(AlgoPointCloudSensor)
VLINK_LAUNCHER_MODULE_CLASS(AlgoImuSensor)
VLINK_LAUNCHER_MODULE_CLASS(AlgoFusionInference)
VLINK_LAUNCHER_MODULE_CLASS(AlgoControlLoop)
VLINK_LAUNCHER_MODULE_CLASS(AlgoPlannerModule)
VLINK_LAUNCHER_MODULE_CLASS(TriSensorFusionComponent)
#ifdef VLINK_ENABLE_COROUTINE
VLINK_LAUNCHER_MODULE_CLASS(DeclarativeCoroModule)
#endif
VLINK_LAUNCHER_MODULE_END()

// NOLINTEND
