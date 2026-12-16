// SPDX-License-Identifier: GPL-2.0-or-later
// resources: logical resources -> this frame's version, backing lease and producer. Content changes (a new version in the same storage) are kept apart from
// storage replacement (a rename): a lease names the storage it holds, and holding it keeps that storage alive until the last user lets go.
#pragma once
#include <map>
#include <memory>
#include <vector>
#include "shadow_scene/scene_store.h"

namespace shadow {

/// One allocation. Two resources with the same `allocation` alias where their ranges meet.
struct Backing {
    u64 allocation{}; ///< backend identity (never a guest address)
    u64 base{}, bytes{};
    u64 storage{};    ///< storage generation of the resource this backing was made for
};
enum class Readiness : u8 { Ready, Pending };
struct ResourceState {
    Key resource{};
    u64 content{}, storage{};              ///< current content version and storage generation
    std::shared_ptr<const Backing> lease;  ///< the storage held for this frame
    Readiness ready{Readiness::Ready};
    u32 writer{};                          ///< the graph node that writes this version (0: written before this frame's graph)
    bool image{};
    Provenance provenance{Provenance::Unknown};
};
/// A frame's resource facts, sealed with the same stamp as the scene snapshot
class ResourceTable {
public:
    explicit ResourceTable(FrameStamp s) : stamp_(s) {}
    void Set(ResourceState s) { states_[s.resource] = std::move(s); }
    [[nodiscard]] const ResourceState* Find(const Key& k) const {
        const auto it = states_.find(k);
        return it != states_.end() ? &it->second : nullptr;
    }
    [[nodiscard]] const std::map<Key, ResourceState>& All() const { return states_; }
    [[nodiscard]] const FrameStamp& Stamp() const { return stamp_; }

private:
    FrameStamp stamp_;
    std::map<Key, ResourceState> states_;
};
} // namespace shadow
