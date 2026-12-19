// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "work.h"
#include <algorithm>
#include <cmath>
#include <vector>

namespace frame_passes::transparency {
// Values after camera selection. Keep the published object order within ties.
// An emitter with no live instances can still require a clear and composite.
struct Part {
    u64 primitive{}, material{};
    u32 start{}, count{}, materialFlags{}, materialKind{};
    u32 regular{}, polygon{};
    bool usePolygon{};
    std::uint8_t blend{};
};
struct Emitter {
    u64 id{}, model{};
    u32 category{};
    float priority{};
    u32 flags{};
    bool special{};
    std::vector<Part> parts;
};
struct View {
    bool swapped{}, fur{};
    u32 flags{};
};
enum class Factor { Zero, One, Alpha, InverseAlpha };
struct Blend {
    Factor src, dst, srcAlpha, dstAlpha;
    bool operator==(const Blend&) const=default;
};
inline constexpr Blend CompositeBlend{Factor::One,Factor::Alpha,Factor::Zero,Factor::Zero};
struct Packet {
    u64 primitive{}, material{};
    u32 vertices{}, instances{}, firstParticle{};
    Blend blend{};
    u32 slot{};
    std::uint8_t flags{};
    bool operator==(const Packet&) const=default;
};
struct Batch {
    u64 emitter{}, model{};
    std::vector<Packet> draws;
    bool operator==(const Batch&) const=default;
};
enum class Step { FullDraws, ReduceDepth, ClearReduced, ReducedDraws, ClearSmall, Composite };
struct Plan {
    std::vector<Batch> full, reduced;
    std::vector<Step> steps;
    bool operator==(const Plan&) const=default;
};
// Full draws replace destination alpha. Reduced draws accumulate the
// fraction of the background still visible, starting from opaque black.
constexpr std::optional<Blend> State(bool full,std::uint8_t flags) {
    using enum Factor;
    if(!(flags&3))return {}; // Other two families need their own evidence.
    const auto dst=flags&1 ? InverseAlpha : One;
    return Blend{Alpha,dst,full?One:Zero,full?Zero:dst};
}
// Scope: the second transparent list call (S21) with its normal camera.
// No implicit permission to skip callbacks, inherit depth, or issue commands.
// Missing material programs and unresolved resources still need binding checks.
inline std::optional<Plan> Schedule(View view, std::span<const Emitter> visible) {
    if(view.swapped || view.fur)return {};
    Plan plan;
    std::vector<const Emitter*> order;
    for(const auto& e:visible) {
        if(e.category!=9 && e.category!=10)return {};
        if(e.flags&0x101020)continue;
        if(!e.id || !e.model || e.special || !std::isfinite(e.priority))return {};
        order.push_back(&e);
    }
    std::stable_sort(order.begin(),order.end(),[](auto a,auto b){return a->priority>b->priority;});
    for(auto e:order) {
        Batch batch{e->id,e->model,{}};
        u32 slots=0;
        for(const auto& p:e->parts) {
            if(!p.primitive || !p.material)return {};
            if((p.materialFlags&0x200) || ((p.materialFlags&0x800) && (view.flags&12)))continue;
            if(p.materialKind!=0)return {};
            const auto slot=slots++;
            if(!p.count)continue;
            const auto v=p.usePolygon?p.polygon:p.regular;
            if((v!=4 && v!=7) || p.count>0x7fffffffu || p.start>0xffffffffu-p.count)return {};
            const auto blend=State(e->category==10,p.blend);
            if(!blend)return {};
            batch.draws.push_back({p.primitive,p.material,v,p.count,p.start,*blend,slot,p.blend});
        }
        if(slots)(e->category==10?plan.full:plan.reduced).push_back(std::move(batch));
    }
    if(!plan.full.empty())plan.steps.push_back(Step::FullDraws);
    if(!plan.reduced.empty()) {
        // TransparentListPass also clears the smallest target on this path,
        // even though only the first reduction is sampled here.
        plan.steps.insert(plan.steps.end(),{Step::ReduceDepth,Step::ClearReduced,Step::ReducedDraws,
                                            Step::ClearSmall,Step::Composite});
    }
    return plan;
}
} // namespace frame_passes::transparency
