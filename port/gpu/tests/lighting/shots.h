// SPDX-License-Identifier: GPL-2.0-or-later
// shots: what the engine said about the lighting of each recorded frame, read out of the recorded memory as it was when that frame's G-buffer was drawn, and what the game dispatched then
#pragma once
#include <algorithm>
#include "scene_replay/connected.h"
#include <cstdio>
#include <map>
#include <string>
#include <vector>
#include "lighting/reader.h"
#include "scene_replay/dataset.h"
#include "scene_replay/guest.h"
#include "scene_replay/memory.h"

namespace lighting {
using dataset::json;
using dataset::Set;
inline int bad = 0;
inline void Fail(const std::string& what) { if (++bad <= 20) std::printf("FAIL %s\n", what.c_str()); }
inline constexpr auto At = [](auto e) { return static_cast<std::size_t>(e); };
inline constexpr u64 Full[] = {0xc7bc26c4, 0xf3d1253d, 0x775d0654, 0xe9523c39, 0x2c06b143, 0x720f6273, 0xbbb1ed66, 0xdcf9176e, 0x0eeb1ea0, 0x368c02c1}; // the engine's ten
struct Shot {
    u64 n{};
    Facts facts;
    u64 camera_view{}, depth_view{}, target_view{};
    json boundary;
    const dataset::Dispatch *clear{}, *populate{};
    std::vector<u8> view_constants, light_constants; ///< as they were then
    std::vector<const dataset::Dispatch*> game;      ///< its lighting dispatches, in order
    const dataset::Dispatch* cull{};
    const dataset::Dispatch* fog{}; ///< it looks at every light's shadow map of the frame
    MaskFacts mask;                  ///< the light mask's, at the same moment
    std::vector<u32> mask_constants; ///< what the frame before's last look-up left in the engine's block
    /// The game's dispatch of this program; null: it was not recorded
    const dataset::Dispatch* Of(const Program& p) const {
        for (const auto* d : game) if (std::stoull(d->program, nullptr, 16) == p.hash) return d;
        if (p.hash == 0x9c667237) return clear;
        if (p.hash == 0x63375a84) return populate;
        return cull != nullptr && std::stoull(cull->program, nullptr, 16) == p.hash ? cull : nullptr;
    }
};
inline std::vector<Shot> Read(const Set& set, replay::Mapped& m, bool reserved=false) {
    std::map<u64, const dataset::Frame*> at;
    for (const auto& f : set.passes) if (f.line["pass"] == "gbuffer") at[Set::Order(f.line, "memory_pass")] = &f;
    std::vector<replay::Range> ranges;
    for (const auto& r : set.about["base"]["ranges"]) ranges.push_back({r[0], r[1]});
    std::vector<Shot> out;
    const auto put = [&](const std::vector<replay::Run>& runs) { if (const auto w = m.Put(runs, set.pieces); !w.empty()) std::printf("FAIL memory: %s\n", w.c_str()), std::exit(1); };
    if (!reserved) if (const auto w = m.Reserve(ranges); !w.empty()) std::printf("FAIL memory: %s\n", w.c_str()), std::exit(1);
    put(set.Runs(set.about["base"]["runs"]));
    Core::NativeGuest::g_image_base = set.about["image_base"];
    for (const auto& [order, runs] : set.memory) {
        put(set.Runs(runs));
        const auto f = at.find(order);
        if (f == at.end()) continue;
        Shot x{.n = f->second->Number()};
        x.facts.stamp = {1, x.n + 1, x.n + 1};
        const auto no = m.Guarded([&] {
            const json& l = f->second->line;
            Core::Lighting::ReadFacts(l["rd"], l["frame_view"], l["env_texture"], x.facts);
            x.view_constants = Core::Lighting::ReadConstants(x.facts.buffers[At(Buffer::ViewConstants)]), x.light_constants = Core::Lighting::ReadConstants(x.facts.buffers[At(Buffer::LightConstants)]);
            x.mask.stamp = x.facts.stamp, Core::Lighting::ReadFacts(l["rd"], l["frame_view"], l["env_texture"], x.mask);
            x.camera_view = l["frame_view"];
            using Core::NativeGuest::R;
            x.depth_view = R<u64>(R<u64>(R<u64>(l["rd"].get<u64>() + 0x3a8) + 0x48) + 0x10);
            x.target_view = R<u64>(R<u64>(R<u64>(l["env_texture"].get<u64>() + 0x20) + 0x50) + 0x10);
            const u64 block = l["rd"].get<u64>() + 0x2dc0;
            for (u32 i = 0; i < 20; ++i) x.mask_constants.push_back(Core::NativeGuest::R<u32>(block + 4ull * i));
        });
        if (no) Fail("frame " + std::to_string(x.n) + ": the reader wants memory that was not recorded, " + std::to_string(*no));
        out.push_back(std::move(x));
    }
    const auto& whole = set.about["whole_frames"]; // (a dispatch's frame is its place in this list)
    for (Shot& x : out) for (const auto& frame : whole) if (frame["n"] == x.n && frame.contains("s11")) {
        if (!x.boundary.is_null() || !frame.value("seen_to_the_end", false)) Fail("duplicate or incomplete mask capture");
        x.boundary = frame["s11"];
    }
    for (Shot& x : out) for (const auto& d : set.whole) {
        if (!d.whole["frame"].is_number() || whole[d.whole["frame"].get<std::size_t>()]["n"] != x.n) continue;
        const u64 hash = std::stoull(d.program, nullptr, 16);
        if (std::find(std::begin(Full), std::end(Full), hash) != std::end(Full)) x.game.push_back(&d);
        const auto once = [&](const dataset::Dispatch*& dest) {
            if (dest) Fail("duplicate lighting dispatch");
            dest = &d;
        };
        if (hash == 0x9c667237) once(x.clear);
        if (hash == 0x63375a84) once(x.populate);
        if (hash == 0xd3bcee20) once(x.cull);
        if (hash == 0x572b61b9) x.fog = &d;
    }
    return out;
}
} // namespace lighting
