// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "finish.h"
#include <cmath>

namespace frame_passes {
// Display conversion only. The result of the post-filter chain is an
// input, even when a different image is bound for overlays in between.
struct HdrInputs {
    Image scene,display;
    u64 sceneStorage{},displayStorage{};
    float white{};
    bool upscaling{};
};
struct HdrOutput {
    FullScreen draw;
    std::array<float,4> constants;
};
inline std::optional<HdrOutput> PlanHdr(const HdrInputs& in) {
    if(in.upscaling || !in.sceneStorage || !in.displayStorage || in.sceneStorage==in.displayStorage ||
       !std::isfinite(in.white) || in.white<=0 || in.white>10000 ||
       in.scene.format!=122 || in.display.format!=64 ||
       in.scene.depth!=1 || in.display.depth!=1 || in.scene.width!=320 || in.scene.height!=180 ||
       in.display.width!=in.scene.width || in.display.height!=in.scene.height)return {};
    return HdrOutput{{0x1568d230,0xd1884a19,Surface::Display,{Surface::Scene},1,false},
                     {in.white,0,0,0}};
}
} // namespace frame_passes
