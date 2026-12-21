// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "igpu.h"
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace frame_passes::shadow_extent {
constexpr std::uint32_t Supported=igpu::Standard;
constexpr bool CanShorten(std::uint32_t size, std::uint32_t active=Supported) { return size==active; }
// A newer scene may already have published a different setting. The
// previous scene still needs the target its shortened list was built for.
constexpr std::uint32_t ForFrame(std::uint32_t requested, bool shortened, std::uint32_t active=Supported) {
    return shortened ? active : requested;
}
constexpr bool InFrame(std::uint64_t view, std::uint64_t first, std::uint32_t count) {
    return view>=first && (view-first)%0xa60==0 && (view-first)/0xa60<count;
}
// Isolated exercise of the existing 2x choice. Do not write the user's
// settings. Arm only after both light paths are present and active.
inline bool Exercise() {
    static const bool test=[] {
        const auto* v=std::getenv("TLG_M4_TEST_SHADOW_RESIZE");
        return v && !std::strcmp(v,"1");
    }();
    return test;
}
inline std::atomic_uint shortened[2]{}, steps{};
inline bool ResizeStep() {
    if(shortened[0].load()<50 || shortened[1].load()<50 || steps.load()>=24) return false;
    return steps.fetch_add(1)<24;
}
}
