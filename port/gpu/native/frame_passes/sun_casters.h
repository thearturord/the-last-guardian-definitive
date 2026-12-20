// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "shadow_live/facts.h"
#include <algorithm>
#include <bit>
#include <span>
#include <unordered_map>

namespace frame_passes {
using render::u32;
using render::u64;
// Scene_CullViews schedules the split. The caller supplies only the nominated
// category, its objects, the light's matrix, eye and occluders. No engine
// selection or Z packets enter the decision.
struct SunCaster {
    u64 object{};
    u32 flags{};
    bool operator==(const SunCaster&) const = default;
};
struct SunList {
    std::vector<SunCaster> ordered;
    unsigned excluded{},details{},sources{},forceOnce{};
    // Import only the published rank *among ties*, as for camera emitters.
    // The independently selected IDs must be a bijection. A priority
    // inversion cannot be repaired by consulting the reference.
    bool ApplyTies(std::span<const u64> actual) {
        if(actual.size()!=ordered.size()) return false;
        std::unordered_map<u64,SunCaster> byId;
        for(auto c:ordered) if(!c.object || !byId.emplace(c.object,c).second)return false;
        std::vector<SunCaster> tied;
        tied.reserve(ordered.size());
        for(auto id:actual) {
            const auto it=byId.find(id);
            if(it==byId.end() || it->second.flags!=ordered[tied.size()].flags) return false;
            tied.push_back(it->second);
            byId.erase(it);
        }
        ordered.swap(tied);
        return true;
    }
    bool Matches(std::span<const u64> actual) const {
        return std::ranges::equal(ordered,actual,{},&SunCaster::object);
    }
};

// A missing detail list falls back to the base primitives. An existing list
// of length zero is different and must suppress the object in BuildBatches.
inline std::optional<u32> DetailIndex(u32 bits,u32 mask,u32 lists) {
    if(!(bits&mask) || mask<2 || !std::has_single_bit(mask)) return {};
    const auto index=u32(std::popcount(bits&(mask-1)));
    if(index>=lists) return {};
    return index;
}

inline std::optional<SunList> PlanSun(shadow::live::ViewFacts facts,u32 category) {
    if(category || facts.cached || !facts.frame) return {};
    // CullRange pass 2 has all of pass 1's exclusions plus 0x8000.
    // Filter before importing, so excluded meshes need no bounds or pose.
    static_assert((shadow::policy::PassOneExclude | 0x8000u)==0x109200u);
    SunList list;
    list.excluded=static_cast<unsigned>(std::erase_if(facts.objects,
        [](const auto& o){return (o.flags&0x8000u)!=0;}));
    shadow::live::Scene s;
    if(shadow::live::Import(facts,s)) return {};
    auto result=shadow::Select(s.snap,shadow::live::RequestOf(facts,s));
    const auto* chosen=std::get_if<shadow::Selection>(&result);
    if(!chosen) return {};
    list.forceOnce=static_cast<unsigned>(chosen->force_once_consumed.size());
    std::vector<bool> selected(facts.objects.size());
    for(const auto key:chosen->casters) selected.at(s.ObjectOf(key))=true;
    // ByPriority at 01e0d0a0 uses descending object flags. Resolve ties by
    // publication order. A different order remains a veto at the handoff.
    for(size_t i=0;i<selected.size();++i) if(selected[i]) {
        const auto& o=facts.objects[i];
        if(!o.id) return {};
        list.ordered.push_back({o.id,o.flags});
        list.details+=o.detail_lists;
        list.sources+=o.source;
    }
    std::stable_sort(list.ordered.begin(),list.ordered.end(),
        [](const auto& a,const auto& b){return a.flags>b.flags;});
    return list;
}
} // namespace frame_passes
