// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "display_stage/commands.h"

namespace display_stage {
// A separate versioned symbol keeps older post tables usable without
// reading past their last pointer when an old library is selected.
struct Planners {
    decltype(&PlanDisplay) display = PlanDisplay;
    decltype(&PlanDisplayInterval) interval = PlanDisplayInterval;
    decltype(&CommandsFor) commands = CommandsFor;
};
extern "C" const Planners* TlgDisplayStagesV1();
} // namespace display_stage
