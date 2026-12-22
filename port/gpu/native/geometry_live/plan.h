// SPDX-License-Identifier: GPL-2.0-or-later
// plan: the facts of one frame -> both geometry passes as finished commands, with the names of what they read. No engine memory, no device: the same code runs
// in the game (own.cpp) and over a capture (tests/scene_replay/gbuffer.cpp).
#pragma once
#include <atomic>
#include <algorithm>
#include <set>
#include "geometry_live/facts.h"
#include "render_core/triangle_runs.h"
namespace forward_scene { struct Section; }

namespace geometry::live {
/// What the backend can draw with, at one moment
struct Shelf {
    std::vector<ProgramRec> records; ///< by number
    std::map<std::tuple<ProgramName, bool, bool>, u32> numbers; ///< name, instanced, coloured
    u64 edition{};
    [[nodiscard]] Catalogue Numbers() const;
};
struct Drawn {
    Schedule schedule;             ///< null: nothing to draw
    std::vector<Command> commands;
};
using Pair = std::array<Drawn, 2>; ///< the depth pass, the colour pass
/// Where a resource of the scene is in a plan's lists
struct Used {
    std::vector<std::pair<Key, BufferFact>> buffers;
    std::vector<std::pair<Key, u64>> images; ///< textures only: the targets are the caller's
    std::vector<u32> at;                     ///< by the key's index: place + 1, images after the buffers
    [[nodiscard]] u32 Place(const Key& k) const { return k.index < at.size() && at[k.index] != 0 ? at[k.index] - 1 : ~0u; }
};
struct Planned {
    FrameStamp stamp{};
    Targets targets;
    Pair ours;
    std::array<render::runs::Visible, 2> visible; ///< (runs.h) of `ours`, by draw; empty: every draw whole
    Used used;
    std::shared_ptr<Planned> forward; ///< independent S6 job with its own inputs, no back reference
    struct Section {
        u64 object, material;
        u32 first, count, program;
        Cull cull;
        bool operator==(const Section&) const = default;
    };
    std::vector<Section> sections; ///< validate the residual CPU state path before retiring GPU draws
    std::shared_ptr<const u8> generation;
    std::shared_ptr<std::vector<forward_scene::Section>> sorted_colour,leading_colour;
    std::string forward_refusal;
    std::set<Key> history; ///< slot 88 resources actually bound to the camera
    std::set<Key> streams;                 ///< buffers bound as storage, which the device wants aligned
    std::map<u64, ClusterFact> clusters;   ///< as planned; their rings may step until the pass (reader.h ReadRings)
    std::map<u64, Mirror::Ring> rings;
    u32 bodies{}, seen{}, draws{}, elsewhere{};
    u64 triangles{};                       ///< of the draws whose count is known here (not the clusters')
    Mirror::Edits edits;
    // for a comparison only (`engine_order` given): the same frame with what the game leaves to chance taken from the game
    std::optional<Pair> ties;              ///< bodies at one distance in the order its sort left them in
    u32 moved{};
    bool only_ties{true};                  ///< its order differs from ours in nothing else
    struct Material { u32 pass{}, block{}; u64 surface{}; bool second{}; };
    std::array<std::vector<Material>, 2> materials; ///< the blocks of `ours` and `ties` that hold a surface's published constants
};
/// Only evidence may cross permutations within one material run.
/// Recording and CPU handover still require the exact current order.
struct ForwardProof {
    std::shared_ptr<const u8> generation;
    std::vector<Planned::Section> sections;
    u32 equal{}, controls{};
    bool Same(const Planned& p) const {
        if (!generation || generation!=p.generation || sections.size()!=p.sections.size()) return false;
        const auto group=[](const auto& a) { return std::tuple{a.material,a.program,a.cull}; };
        for (std::size_t first=0; first<sections.size();) {
            std::size_t end=first+1;
            while (end<sections.size() && group(sections[end])==group(sections[first])) ++end;
            if (!std::is_permutation(sections.begin()+first,sections.begin()+end,p.sections.begin()+first)) return false;
            first=end;
        }
        return true;
    }
    void Observe(const Planned& p) {
        if (!Same(p)) *this={p.generation,p.sections};
    }
    bool Ready() const { return equal>=12 && controls>=5; }
};

/// Deliberate errors (tests): each must be seen by a comparison
namespace fault {
constexpr u32 PreviousCamera = 1, Eye = 2, Draws = 4, Stencil = 8;
constexpr u32 Refuse = 16, Late = 32; ///< not errors: every plan is refused, or cannot be used any more when the pass comes (own.cpp)
}
/// Where a plan's time goes, summed, in nanoseconds
struct PlanTimes { std::atomic<u64> sync{0}, select{0}, plan{0}, finish{0}, names{0}; };
/// Empty: planned. Otherwise why not: the frame is the game's
std::string MakePlan(const Facts& facts, Mirror& mirror, const Shelf& shelf, u32 width, u32 height, const std::vector<u64>* engine_order, u32 faults, Planned& out, PlanTimes* times = nullptr, bool forward = false);
/// The blocks whose surface has another version by now
struct Newer { u32 pass{}, block{}; Published bytes; };
std::vector<Newer> NewerMaterials(const Planned& plan, u32 which, const std::map<u64, SurfaceFact>& now);
} // namespace geometry::live
