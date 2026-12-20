// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "geometry_live/facts.h"
#include "lighting/exit_state.h"
#include <span>

namespace geometry::live {
struct SharedBatch {
    u64 object{};
    bool marked{}, model{}, group{};
};

// Consume only facts that are available before the scene is released.
// Ordinary batches are absent. Shared objects can contribute zero, one,
// or many batches, and may still serve other passes. Do not retain guest
// pointers. A refusal here requires completing normal preparation.
inline std::optional<lighting::GeometryExit> ResolveExit(
    const Facts& facts, std::span<const u64> listed, std::span<const u32> omitted,
    std::span<const SharedBatch> shared, bool secondary) {
    using Exit=lighting::GeometryExit;
    Exit exit;
    exit.secondary=secondary;
    if (listed.size()>100000 || shared.size()>100000) return {};
    struct Body { u32 rank; const BodyFact* fact{}; bool left{}; };
    std::unordered_map<u64,Body> index;
    index.reserve(listed.size());
    for (u32 rank=0;rank<listed.size();++rank)
        if (!listed[rank] || !index.emplace(listed[rank],Body{rank}).second) return {};
    for (const auto& b:facts.bodies) if (b.object.detailed) {
        auto it=index.find(b.object.id);
        if (it==index.end() || it->second.fact) return {};
        it->second.fact=&b;
    }
    for (const auto& [id,body]:index) if (!body.fact) return {};
    const Body* last=nullptr;
    for (u32 rank:omitted) {
        if (rank>=listed.size() || (last && last->rank>=rank)) return {};
        auto& body=index.at(listed[rank]);
        if (!StandingOf(*body.fact,facts).ours) return {};
        body.left=true;
        last=&body;
    }
    for (const auto& b:shared) {
        const auto it=index.find(b.object);
        if (it==index.end() || it->second.left) return {};
        exit.Shared(it->second.rank,b.marked,b.model,b.group);
    }
    if (last) exit.Ordinary(last->rank,last->fact->mark,true);
    if (!exit.valid) return {};
    return exit;
}
} // namespace geometry::live
