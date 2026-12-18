// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "pieces.h"
#include <cstdlib>
#include <memory>
#include <tuple>

namespace replay::uploads {
// Diagnostic only. Never use recording order as submission authorization.
// A matching GPU readback is still required. Observe only the two transfer
// sizes under investigation, and distinguish allocations by Vulkan handle.
inline bool Enabled() {
    static const bool on=[] {
        const auto* e=std::getenv("TLG_SCENE_UPLOAD_VERSIONS");
        return e && e[0]=='1' && std::getenv("TLG_SCENE_CAPTURE");
    }();
    return on;
}
using Slot=std::tuple<u64,u64,u64>;
struct Sample {
    u64 address{}, serial{};
    Name published{}, recorded{};
    bool frozen{};
};
struct Registry {
    std::mutex lock;
    std::map<Slot,Sample> entries;
    u64 counter{};
};
inline Registry& Data() { static Registry r; return r; }
inline Sample Publish(u64 address, const u8* host, u64 n) {
    if (!host || (n!=16384 && n!=94208)) return {};
    auto name=NameOf({host,n});
    auto& r=Data();
    std::scoped_lock l{r.lock};
    return {address,++r.counter,name,{}};
}
inline void Record(Slot slot, Sample sample, const u8* host) {
    auto n=std::get<2>(slot);
    if (!sample.serial || !host || (n!=16384 && n!=94208)) return;
    sample.recorded=NameOf({host,n});
    auto& r=Data();
    std::scoped_lock l{r.lock};
    r.entries[slot]=sample;
}
inline Sample Lookup(Slot slot, u64 address) {
    auto& r=Data();
    std::scoped_lock l{r.lock};
    auto it=r.entries.find(slot);
    return it==r.entries.end() || it->second.address!=address ? Sample{} : it->second;
}
} // namespace replay::uploads
