// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "display_stage/commands.h"

namespace display_stage {
// S26 through S28 read 32-bit counts. The following words are separate
// fields and can be nonzero even with no items in the list.
template<class Count> OverlayFacts OverlayCounts(Count read, bool extraEnabled) {
    OverlayFacts o{};
    o.items=read(0x690);
    o.slotPasses=(read(0x618)!=0)+(read(0x630)!=0);
    o.lists=read(0x648)+read(0x5d0)+read(0x5e8);
    o.extra=extraEnabled && read(0x3d0)!=0;
    o.uiList=read(0x600);
    o.sprites=read(0x678);
    o.known=true;
    return o;
}
// Snapshot of the game's context before DrawVertices. Texture numbers are
// storage IDs. Slots are in context order, never descriptor order.
struct ObservedDraw {
    u32 vs{}, ps{}, samplers{};
    u64 target{};
    std::array<u64,3> slots{};
    bool viewport{}, state{}, block{};
};
inline const char* CompareDraw(const Command& c, const DisplayFacts& f, const ObservedDraw& d) {
    const auto id = [&](Role r) -> u64 {
        switch (r) {
        case Role::T: return f.aa.source.storage;
        case Role::Area: return f.aa.area.storage;
        case Role::Search: return f.aa.search.storage;
        case Role::Edges: return f.aa.edges.storage;
        case Role::Weights: return f.aa.weights.storage;
        case Role::S: return f.aa.target.storage;
        case Role::Display: return f.hdr.display_image.storage;
        default: return 0;
        }
    };
    if (c.kind != Kind::Draw || !c.inputs || c.inputs > d.slots.size()) return "not_draw";
    if (d.vs != c.vs || d.ps != c.ps) return "program";
    if (!d.target || d.target != id(c.target)) return "target";
    for (u32 slot=0; slot<c.inputs; ++slot)
        if (!d.slots[slot] || d.slots[slot] != id(c.slots[slot])) return "slot";
    if ((d.samplers & c.samplers) != c.samplers) return "sampler";
    if (!d.viewport) return "viewport";
    if (!d.state) return "state";
    if (!d.block) return "constants";
    return nullptr;
}
} // namespace display_stage
