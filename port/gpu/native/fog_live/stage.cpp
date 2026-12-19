// SPDX-License-Identifier: GPL-2.0-or-later
#include "fog_live/stage.h"

namespace Core::FogOwn {
std::optional<Stage> StageFor(const frame_passes::FogFacts& f, const char*& why, u32 fault) {
    auto plan = frame_passes::PlanFog(f, why);
    if (!plan) {
        return {};
    }
    Stage s{.plan = *plan};
    const auto& w = plan->stage.compute;
    using R = Role;
    // S15: SRV 0..3 shafts, 4..7 shadow maps, 8 spots, 9 gobos, 10 (set, not read), 11 the previous volume; UAV 0 the volume
    s.commands[VolumeStep] = {.step = VolumeStep, .program = Programs[VolumeStep], .groups = w[0].groups,
                              .srvs = {R::Shaft0, R::Shaft1, R::Shaft2, R::Shaft3, R::Shadow0, R::Shadow1, R::Shadow2, R::Shadow3, R::Spots, R::Gobos,
                                       R::Unread, R::History},
                              .srv_count = 12, .uav = R::Volume, .blocks = Block::View | Block::Lights | Block::Post | Block::Constants};
    // S22, compute branch: SRV 0 (none), 1 depth, 2 (none), 3 the new volume; UAV 0 the first picture
    s.commands[Rasterize] = {.step = Rasterize, .program = Programs[Rasterize], .groups = w[1].groups,
                             .srvs = {R::None, R::Depth, R::None, R::Volume}, .srv_count = 4, .uav = R::Raster,
                             .blocks = Block::View | Block::Post | Block::Constants};
    // SRV 0 the first picture (1..3 as the game sets them, not read); UAV 0 the second picture
    s.commands[Aberration] = {.step = Aberration, .program = Programs[Aberration], .groups = w[2].groups,
                              .srvs = {R::Raster, R::Depth, R::Unread, R::Volume}, .srv_count = 4, .uav = R::Aberrated, .blocks = Block::Post};
    s.count = Commands;
    if ((fault & Fault::ShortVolume) != 0) {
        s.commands[VolumeStep].groups[1] /= 2;
    }
    if ((fault & Fault::SwappedShadows) != 0) {
        std::swap(s.commands[VolumeStep].srvs[6], s.commands[VolumeStep].srvs[7]);
    }
    if ((fault & Fault::OldVolume) != 0) {
        s.commands[Rasterize].srvs[3] = R::History;
    }
    return s;
}

u64 StorageOf(const frame_passes::FogFacts& f, Role role) {
    switch (role) {
    case Role::Shaft0: case Role::Shaft1: case Role::Shaft2: case Role::Shaft3:
        return f.shafts[static_cast<u32>(role) - static_cast<u32>(Role::Shaft0)].storage;
    case Role::Shadow0: case Role::Shadow1: case Role::Shadow2: case Role::Shadow3:
        return f.shadows[static_cast<u32>(role) - static_cast<u32>(Role::Shadow0)].storage;
    case Role::Spots: return f.spots;
    case Role::Gobos: return f.gobos;
    case Role::History: return f.history.storage;
    case Role::Volume: return f.volume.storage;
    case Role::Depth: return f.depth.storage;
    case Role::Raster: return f.raster.storage;
    case Role::Aberrated: return f.aberrated.storage;
    default: return 0;
    }
}

bool Reads(u32 program, u32 slot) {
    switch (program) {
    case 0x572b61b9u: return slot <= 9 || slot == 11;
    case 0x8bcef68bu: return slot == 1 || slot == 3;
    case 0x8d146043u: return slot == 0;
    default: return false;
    }
}
} // namespace Core::FogOwn
