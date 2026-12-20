// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "common/types.h"
#include <cstdlib>

namespace Core::ShadowLive {
inline bool CompareSun() {
    static const bool on=[] {
        const auto* p=std::getenv("TLG_M4_SUN_COMPARE");
        return p && *p && !std::getenv("TLG_SHADOW_LIVE");
    }();
    return on;
}
// Scene thread before batches and render thread after the same list.
// Never retain a guest view as a source of mutable scene data.
void PublishSun(u64 scene,u64 node,u64 frameView,u32 layer);
void CompareSunDepth(u64 rd,u64 frameView,u64 target,u32 layer,bool cached);
}
