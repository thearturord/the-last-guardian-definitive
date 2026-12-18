// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "lighting/tiles.h"
#include "lighting/mask_gpu.h"
#include "lighting_live/decision.h"
#include "render_gpu/timer.h"
#include <nlohmann/json_fwd.hpp>

namespace Core::LightingOwn {
using namespace lighting;
bool GraphOn();
bool DepthMatches(u64 publication,u64 camera,const Facts&);
void Module(u32 hash,std::span<const u32> words);
bool BeginMask(u64 rd,u64 camera,u64 targets,u64 depth,u64 depthView);
void EndMask();
void StartTiles(u64 rd,u64 camera,u64 targets);
void FinishTiles();
void GraphReport(nlohmann::json& out);

struct Route {
    std::shared_ptr<Producers> publication;
    u64 camera{};
    Facts inputs;
    std::shared_ptr<Schedule> order;
    std::shared_ptr<const Gpu> gpu;
    std::shared_ptr<const TilePacket> tiles;
    Bindings actual;
    std::atomic<bool> computed{};
    bool Fits(const Facts&,const Bindings&) const;
};
std::shared_ptr<Route> CurrentRoute(u64 camera);
} // namespace Core::LightingOwn
