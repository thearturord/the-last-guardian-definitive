// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "bloom/plan.h"
#include "post_live/stage.h"

namespace Core::PostOwn {
// The library replay and the live producer use the same planners. Keep
// the executable's own copies hidden during the dlopen test.
struct Stages {
    decltype(&bloom::PlanBloom) pyramid = bloom::PlanBloom;
    decltype(&AsyncStageFor) async = AsyncStageFor;
    decltype(&FinishStageFor) finish = FinishStageFor;
    decltype(&frame_passes::PlanPostInterval) interval = frame_passes::PlanPostInterval;
};
extern "C" const Stages* TlgPostStages();
} // namespace Core::PostOwn
