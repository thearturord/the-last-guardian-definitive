// SPDX-License-Identifier: GPL-2.0-or-later
// recompiled: the material programs of a capture, as the game's backend had made them, and what each reads. For the replay (gbuffer.cpp) and the built library (gbuffer_live.cpp)
#pragma once
#include <map>
#include <string>
#include <tuple>
#include <vector>
#include "dataset.h"
#include "geometry_live/gpu.h"
#include "geometry_live/plan.h"

namespace geometry::live {
using dataset::json;
class Recompiled {
public:
    json programs;
    explicit Recompiled(const dataset::Set& set) : set_(set) {
        const auto text = [&](const char* what) { return json::parse(set.Bytes(dataset::Set::Of(set.about[what]["piece"]))); };
        programs = text("library");
        for (const json& m : text("programs")) modules_[{m[0], m[1]}].push_back(m[2]);
    }
    [[nodiscard]] ProgramCode Code(u32 n) const {
        const json& p = programs[n];
        ProgramCode c;
        const auto words = [&](const char* stage, const json& s) {
            const auto b = set_.Bytes(dataset::Set::Of(modules_.at({stage, s["hash"]}).at(s["module"])));
            std::vector<u32> w(b.size() / 4);
            std::memcpy(w.data(), b.data(), w.size() * 4);
            return w;
        };
        c.vertex = words("vertex", p["vs"]);
        if (p.contains("ps")) c.pixel = words("pixel", p["ps"]);
        for (u32 i = 0; i < 2; ++i) if (const char* s = i == 0 ? "vs" : "ps"; p.contains(s)) c.buffers[i] = p[s]["buffers"].size(), c.images[i] = p[s]["images"].size(), c.samplers[i] = p[s]["samplers"].size();
        for (const json& f : p["colors"]) c.colour_formats.push_back(f[0]);
        c.depth_format = p["depth_format"], c.depth_clamp = p["depth_clamp"], c.depth_clip = p["depth_clip"], c.negative_one_to_one = p["negative_one_to_one"], c.provoking_first = p["provoking_first"];
        return c;
    }
    /// Empty, or what of this program our encoder does not know
    [[nodiscard]] std::string Unknown(u32 n) const {
        const json& p = programs[n];
        if (!p["attributes"].empty()) return "vertex attributes";
        if (p["samples"] != 1 || p["topology"] != 4 || p["polygon"] != 0 || p["logic_op"] != false) return "a raster setup";
        for (const json& c : p["colors"]) if (c[1] != 15 || c[2] != false) return "blending or a colour mask";
        for (const char* s : {"vs", "ps"}) if (p.contains(s)) {
            if (p[s]["flat"] != false) return "flat user data";
            for (const json& b : p[s]["buffers"]) if (b[6] != false || !((b[0] == 0 && (b[1] == 3 || b[1] == 1)) || (b[0] == 1 && b[5] == 6))) return "a buffer of kind " + b.dump();
            for (const json& i : p[s]["images"]) if (i[5] != 1 || i[6] != false || i[7] != 1) return "an image of kind " + i.dump();
        }
        return {};
    }

    /// What each program reads
    [[nodiscard]] std::vector<ProgramRec> Records() const {
        std::vector<ProgramRec> all;
        for (const json& p : programs) {
            ProgramRec r;
            r.has_pixel = p.contains("ps"), r.instanced = p["indirect"];
            for (const char* s : {"vs", "ps"}) if (p.contains(s)) {
                StageInputs& in = *s == 'v' ? r.vertex : r.pixel;
                for (const json& b : p[s]["buffers"]) in.buffers.push_back({b[0] == 0 ? b[1] == 3 ? BufferKind::Constants : BufferKind::Stream : BufferKind::Unused, b[2]});
                for (const json& i : p[s]["images"]) in.images.push_back(i[2]);
                for (const json& i : p[s]["samplers"]) in.samplers.push_back(i[2]);
            }
            all.push_back(std::move(r));
        }
        return all;
    }
    [[nodiscard]] ProgramName Name(u32 n) const {
        const auto hash = [&](const char* s) { return programs[n].contains(s) ? static_cast<u32>(std::stoull(programs[n][s]["hash"].get<std::string>(), nullptr, 16)) : 0u; };
        return {hash("vs"), hash("ps")};
    }
    /// As the running game's library (geometry_live/programs.h) holds them
    [[nodiscard]] Shelf AsShelf() const {
        Shelf s;
        s.records = Records(), s.edition = 1;
        for (u32 n = 0; n < programs.size(); ++n) if (Unknown(n).empty() && programs[n]["depth_format"] == TargetDepth && (programs[n]["colors"].empty() || programs[n]["colors"].size() == ColourTargets)) s.numbers.try_emplace({Name(n), programs[n]["indirect"], !programs[n]["colors"].empty()}, n);
        return s;
    }
    [[nodiscard]] Catalogue Numbers() const {
        std::map<std::tuple<ProgramName, bool, bool>, u32> by;
        for (u32 n = 0; n < programs.size(); ++n) if (Unknown(n).empty() && programs[n]["depth_format"] == TargetDepth && (programs[n]["colors"].empty() || programs[n]["colors"].size() == ColourTargets)) by.try_emplace({Name(n), programs[n]["indirect"], !programs[n]["colors"].empty()}, n);
        return {[by](const ProgramName& p, bool instanced, bool coloured) { const auto it = by.find({p, instanced, coloured}); return it != by.end() ? it->second : NoProgram; }, 1};
    }

private:
    static constexpr std::size_t ColourTargets = Colours;
    static constexpr u32 TargetDepth = static_cast<u32>(VK_FORMAT_D32_SFLOAT_S8_UINT); ///< (the shadow passes have the same programs over another format)
    const dataset::Set& set_;
    std::map<std::pair<std::string, std::string>, std::vector<std::string>> modules_;
};
} // namespace geometry::live
