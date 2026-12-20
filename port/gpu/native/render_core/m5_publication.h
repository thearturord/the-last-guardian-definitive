// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "upload_packet.h"
#include <cstdint>
#include <span>
#include <vector>

namespace render::publication {
// The size filter only bounds the trial. Source identity, the kind of
// update and the authority to read bytes must be checked independently.
constexpr bool Candidate(std::uint64_t n) { return n==448 || n==1920; }
constexpr bool Eligible(std::uint64_t n, std::uint64_t destinationSize,
                        std::uint64_t offset, std::uint64_t generation,
                        bool deviceWriter, unsigned source, bool inPlace, bool prefix=false) {
    return (Candidate(n) || (prefix && PrefixSize(n))) && destinationSize==n && !offset && generation &&
           !deviceWriter && (source==0 || source==1) && inPlace;
}
struct Frozen {
    std::vector<std::uint8_t> bytes;
    explicit Frozen(std::span<const std::uint8_t> src):bytes(src.begin(),src.end()) {}
    // Evidence only. The command consumes the owned bytes, never this tag.
    std::uint64_t Tag() const {
        std::uint64_t h=14695981039346656037ull;
        for (auto v:bytes) h=(h^v)*1099511628211ull;
        return h;
    }
};
constexpr bool PlainCombine(bool aa, bool fg, bool pending) {
    return !aa && !fg && !pending;
}
} // namespace render::publication
