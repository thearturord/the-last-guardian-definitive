// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "slot_replay.h"
#include <array>

namespace slot_replay {
// A hint is just an offset. Never retain the binding, pointer or generation.
// The authoritative list is sorted. Also check the previous entry so a
// duplicate cannot change the first-match policy.
class Index {
    std::array<unsigned short, 2*4*128> offsets{};
public:
    template<class T> const T* get(const std::vector<T>& slots, Key k) {
        if(k.stage>=2 || k.kind<1 || k.kind>4 || k.slot>=128)
            return lookup(slots,k);
        auto& i=offsets[(k.stage*4+k.kind-1)*128+k.slot];
        if(i<slots.size() && key(slots[i])==k && (i==0 || key(slots[i-1])!=k))
            return &slots[i];
        const auto* hit=lookup(slots,k);
        if(hit && hit-slots.data()<=65535)i=static_cast<unsigned short>(hit-slots.data());
        return hit;
    }
};
}
