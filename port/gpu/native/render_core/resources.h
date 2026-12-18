// SPDX-License-Identifier: GPL-2.0-or-later
// resources: logical resources -> this frame's version, backing lease and producer. Content changes (a new version in the same storage) are kept apart from
// storage replacement (a rename): a lease names the storage it holds, and holding it keeps that storage alive until the last user lets go.
#pragma once
#include <memory>
#include <vector>
#include "render_core/store.h"

namespace render {

/// One allocation. Two resources with the same `allocation` alias where their ranges meet.
struct Backing {
    u64 allocation{}; ///< backend identity (never a guest address)
    u64 base{}, bytes{};
    u64 storage{};    ///< storage generation of the resource this backing was made for
};
enum class Readiness : u8 { Ready, Pending };
/// Whose storage it is
enum class Owner : u8 {
    Borrowed,   ///< the game's: it is never freed, reused or given other contents by us
    Persistent, ///< ours, and its contents are read by later frames (history, caches)
    Scratch,    ///< ours, for one frame
};
struct ResourceState {
    Key resource{};
    u64 content{}, storage{};              ///< current content version and storage generation
    std::shared_ptr<const Backing> lease;  ///< the storage held for this frame
    Readiness ready{Readiness::Ready};
    u32 writer{};                          ///< the graph node that writes this version (0: written before this frame's graph)
    bool image{};
    Provenance provenance{Provenance::Unknown};
    Owner owner{Owner::Borrowed};
    u32 width{}, height{}, format{}; ///< an image's; `format`: the backend's number (0: not said)
    u32 mips{}, layers{}; ///< an image's extent (0: not said; then "all of it" is only covered by a write of "all of it")
};
/// A frame's resource facts, sealed with the same stamp as the scene snapshot
class ResourceTable {
public:
    explicit ResourceTable(FrameStamp s) : stamp_(s) {}
    void Set(ResourceState s) {
        if (s.resource.index >= at_.size()) at_.resize(std::size_t{s.resource.index} + 1, None);
        u32& i = at_[s.resource.index];
        if (i == None) i = static_cast<u32>(states_.size()), states_.emplace_back();
        states_[i] = std::move(s); // (an index names one live resource: a reused one replaces the facts of the generation before)
    }
    [[nodiscard]] const ResourceState* Find(const Key& k) const {
        const u32 i = k.index < at_.size() ? at_[k.index] : None;
        return i != None && states_[i].resource == k ? &states_[i] : nullptr;
    }
    [[nodiscard]] const std::vector<ResourceState>& All() const { return states_; }
    [[nodiscard]] const FrameStamp& Stamp() const { return stamp_; }
    /// The same facts hold for another frame (a persistent importer, which sets again what changed)
    void Restamp(FrameStamp s) { stamp_ = s; }

private:
    static constexpr u32 None = ~0u;
    FrameStamp stamp_;
    std::vector<u32> at_; ///< resource index -> states_
    std::vector<ResourceState> states_;
};
} // namespace render
