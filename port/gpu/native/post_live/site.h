// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>

namespace Core::PostOwn {
// The cave uses S25's internal HDR route even when AA and the desktop HDR
// output are off. The checkerboard path uses different resources.
constexpr bool SupportedSite(bool hdr, bool checkerboard) {
    return hdr && !checkerboard;
}

// At S23 publish the view that EnvPingPong will put in +0x3b0 for S5.
// The dispatch must also verify the actual input against this publication.
template <class ReadPointer>
std::uint64_t PublishedDepth(std::uint64_t device, ReadPointer read) {
    auto depth = read(device + 0x3a8);
    auto image = depth ? read(depth + 0x50) : 0;
    return image ? read(image + 0x48) : 0;
}
} // namespace Core::PostOwn
