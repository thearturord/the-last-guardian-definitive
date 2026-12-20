// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <optional>

namespace frame_passes {
// Directional shadows only. Published decisions, without engine addresses,
// draw lists or any assumption that a cached texture is already resident.
struct CascadeInputs {
    unsigned count{};
    bool nearEnabled{}, firstInRange{};
    enum class Cache { Absent, Pending, Ready };
    struct Far {
        bool refresh{}, useCache{}, previousDepthReady{};
        Cache texture{};
    };
    std::array<Far,2> far{};
};
struct Cascade {
    enum class Start { Inactive, Preserve, ClearZero, ClearOne, RestoreDepth };
    Start start{};
    // Set up the depth target even if caster selection later yields no work.
    bool selectCasters{}, cacheFlag{};
    constexpr bool operator==(const Cascade&) const=default;
};
using Cascades=std::array<Cascade,4>;

// S1 initializes all targets before drawing any caster. RestoreDepth is
// itself a draw from the cached depth texture. No Z pass follows that hit.
// Compare the requested operations with S1 before checking availability.
// In particular, a cache handle shows intent only. It cannot authorize use.
constexpr std::optional<Cascades> CascadeRequests(const CascadeInputs& in) {
    using enum Cascade::Start;
    using enum CascadeInputs::Cache;
    Cascades plan{};
    if(!in.count)return plan;
    if(in.count<2 || in.count>plan.size())return {};
    for(unsigned i=0;i<2;++i) {
        plan[i]={in.nearEnabled ? ClearOne : ClearZero,
                 in.nearEnabled && (i!=0 || in.firstInRange),false};
    }
    for(unsigned i=2;i<in.count;++i) {
        const auto& f=in.far[i-2];
        if(!f.refresh) {
            plan[i]={Preserve};
        } else if(f.useCache && f.texture!=Absent) {
            plan[i]={RestoreDepth};
        } else {
            plan[i]={ClearOne,true,f.useCache};
        }
    }
    return plan;
}
constexpr std::optional<Cascades> PlanCascades(const CascadeInputs& in) {
    auto plan=CascadeRequests(in);
    if(!plan)return {};
    for(unsigned i=2;i<in.count;++i) {
        const auto& f=in.far[i-2];
        const auto start=(*plan)[i].start;
        if(start==Cascade::Start::Preserve && !f.previousDepthReady)return {};
        if(start==Cascade::Start::RestoreDepth && f.texture!=CascadeInputs::Cache::Ready)return {};
    }
    return plan;
}
} // namespace frame_passes
