// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "common/types.h"
#include <cstdlib>
#include <string_view>

namespace Core::Vkb::Seal {
// TLG_M5_SEAL=1 publishes the cave graphics list on its final typed EOP.
// check keeps the original path. pulse forces whole-frame refusals.
// probe holds the guest caller briefly to distinguish release from its ack.
enum class Mode { Off, Check, Pulse, Probe, Own };
inline Mode Setting() {
    static const Mode mode=[] {
        const auto* env=std::getenv("TLG_M5_SEAL");
        std::string_view v=env ? env : "";
        return v=="1"?Mode::Own:v=="probe"?Mode::Probe:v=="pulse"?Mode::Pulse:
               v=="check"?Mode::Check:Mode::Off;
    }();
    return mode;
}
enum Event : u8 { Publish=64, Verdict, Closed, LegacyEntry, Ack, Pixels, RingCompare };
void Begin(u64 address,u64 value);
void End();
bool VolumesReady();
}
namespace Core::Vkb::Stream {
void ResolveFrameSeal(u64 frame,bool valid);
}
