// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "geometry_live/facts.h"

namespace geometry::live {
// RenderDev_GetShaderVariant (01c822c0), identity at variant + 0x20.
// Only the five-target, non-instanced G-buffer path. FindTargets
// requires the velocity target, which native_render_scene sets only for
// the velocity variant. Never infer a depth, group or provider override.
using ColourKey = std::array<u32, 4>;
// Only published single names. Reject empty, truncated, non-ASCII and
// compound names rather than assuming a character encoding or separator.
template<class Byte>
std::optional<u32> ColourName(Byte read) {
    u32 hash = 0x811c9dc5u;
    for (u32 i = 0; i < 64; ++i) {
        const u8 c = read(i);
        if (!c) return i && hash ? std::optional<u32>{hash} : std::nullopt;
        if (c >= 128) return {};
        hash = (hash ^ c) * 0x1000193u;
    }
    return {};
}
inline std::optional<ColourKey> SolidColour(const ObjectFact& o, const SurfaceRec& s,
                                            u32 shader, u32 layout, bool extra, bool special,
                                            u32 name = 0, bool previous_pose = false) {
    // FrameData_BuildBatches publishes the other pose ring at batch
    // +0x28 for path 1. A missing previous pose is not a static mesh.
    if (o.path > 1 || previous_pose != (o.path == 1) || (o.flags & 1) || o.source || o.material_override || o.group ||
        s.code || s.sub || s.has_set != (name != 0) || LayerOf(s) != Layer::Solid) return {};
    return ColourKey{shader, 0x10000000u | (previous_pose ? 0x80000000u : 0u) | (extra ? 0x100u : 0u) | (special ? 0x200u : 0u), layout & 0xffffu, name};
}

// RenderDev_GetShaderVariant 01c8231d and 01c82352, camera forward mode 0.
// Only sorted, non-grouped sections without a provider override. The
// nonzero subpass and type 2 both contribute bits to the colour key.
inline std::optional<ColourKey> SortedColour(const ObjectFact& o, const SurfaceRec& s,
                                             u32 shader, u32 layout, bool extra, bool special,
                                             u32 name, bool previous_pose) {
    if (o.path > 1 || previous_pose != (o.path == 1) || o.source || o.material_override || o.group ||
        s.code != 2 || !s.sub || s.sub > 3 || (s.flags & 0xa00) || s.has_set != (name != 0)) return {};
    return ColourKey{shader, 0x30000080u | (previous_pose ? 0x80000000u : 0u) |
        (extra ? 0x100u : 0u) | (special ? 0x200u : 0u), layout & 0xffffu, name};
}

// One publication only. An ambiguous key stays poisoned even on a later
// matching observation. Keep names only; the normal catalogue still has
// to validate the actual programs and all their bindings.
class ColourChoices {
public:
    void See(ColourKey key, ProgramName pair) {
        if (!pair.vertex || !pair.pixel) return;
        auto [it, fresh] = choices_.try_emplace(key, pair);
        if (!fresh && it->second != pair) it->second = {};
    }
    [[nodiscard]] ProgramName Lookup(ColourKey key) const {
        auto it = choices_.find(key);
        return it == choices_.end() ? ProgramName{} : it->second;
    }
private:
    std::map<ColourKey, ProgramName> choices_;
};
} // namespace geometry::live
