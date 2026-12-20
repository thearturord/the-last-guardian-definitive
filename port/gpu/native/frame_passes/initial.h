// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <vector>

namespace frame_passes {
struct Initial {
    std::uint64_t size;
    std::uint32_t usage, cpu, misc;
    bool ordinary;
    // One vkCmdUpdateBuffer. Only internal allocations before the caller
    // receives the buffer. Exclude readback, external storage and staging.
    constexpr bool eligible() const {
        return ordinary && size && size <= 65536 && !(size & 3) &&
               usage <= 2 && !(cpu & 0x20000) && !(misc & 0x80000);
    }
    template<class Read>
    std::vector<std::uint32_t> capture(Read read) const {
        if (!eligible()) return {};
        std::vector<std::uint32_t> data(size / 4), check(size / 4);
        // A disagreement vetoes publication. Agreement alone cannot make
        // a shared source safe, hence the ownership test above.
        if (!read(data.data(),size) || !read(check.data(),size) || data != check) return {};
        return data;
    }
};
}
