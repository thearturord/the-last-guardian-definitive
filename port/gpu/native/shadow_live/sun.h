// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "common/types.h"
#include <cstdlib>
#include <cstring>

namespace Core::ShadowLive {
inline bool CompareSun() {
    static const bool on=[] {
        const auto* p=std::getenv("TLG_M4_SUN_COMPARE");
        return p && *p && !std::getenv("TLG_SHADOW_LIVE");
    }();
    return on;
}
// Only enabled alongside an explicit audit directory. Fault mode
// deliberately refuses complete native inputs on the resolver.
inline int SunZ() {
    static const int mode=[] {
        const auto* v=std::getenv("TLG_M4_SUN_Z");
        return !v || !CompareSun()?0:!std::strcmp(v,"1")?1:!std::strcmp(v,"fault")?2:0;
    }();
    return mode;
}
bool StageSun(u64 view,u32 layer);
void PollSun();
// Scene thread before batches and render thread after the same list.
// Never retain a guest view as a source of mutable scene data.
void PublishSun(u64 scene,u64 node,u64 frameView,u32 layer);
void CompareSunDepth(u64 rd,u64 frameView,u64 target,u32 layer,bool cached);
}
