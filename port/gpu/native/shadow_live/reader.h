// SPDX-License-Identifier: GPL-2.0-or-later
// reader: the game's objects -> shadow_live/facts.h. Read only; every call must run under NativeDraw::GuardedCall. The one place of the shadow scene that
// follows engine pointers. The layouts: shadow_scene/SOURCES.md, "live reader".
#pragma once
#include <functional>
#include "common/types.h"
#include "shadow_live/facts.h"

namespace replay {
class TracedMemory;
}

namespace Core::ShadowLive {
/// What the game's preparation of an object depends on: while it is the same, ours can draw it as it did before
struct Signature {
    u64 component{}, model{}, group{}, source{}, material{}, sections{};
    u32 path{}, flags{}, base_vertex{}, count{}, details{};
    bool operator==(const Signature&) const = default;
};
#include "shadow_live/reader_functions.inc"
namespace traced { ///< the same code (reader.cpp compiled again, reader_traced.cpp) reading through this thread's TracedMemory
#include "shadow_live/reader_functions.inc"
struct Through { ///< while alive, this thread's traced readers read through `memory`
    explicit Through(replay::TracedMemory& memory);
    Through(const Through&) = delete;
    Through& operator=(const Through&) = delete;
    ~Through();
};
} // namespace traced
} // namespace Core::ShadowLive
