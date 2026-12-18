// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "geometry_live/facts.h"

namespace geometry::live {
// RenderDev_GetShaderVariant (01c822c0), identity at variant + 0x20.
// Only the ordinary, unskinned, five-target G-buffer path. FindTargets
// requires the velocity target, which native_render_scene sets only for
// the velocity variant. Never infer a depth, group or named technique.
using ColourKey = std::array<u32, 4>;
inline std::optional<ColourKey> StaticColour(const ObjectFact& o, const SurfaceRec& s,
                                           u32 shader, u32 layout, bool extra, bool special) {
    if (o.path || (o.flags & 1) || o.source || o.material_override || o.group ||
        s.code || s.sub || s.has_set || LayerOf(s) != Layer::Solid) return {};
    return ColourKey{shader, 0x10000000u | (extra ? 0x100u : 0u) | (special ? 0x200u : 0u), layout & 0xffffu, 0};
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
