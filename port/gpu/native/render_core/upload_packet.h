// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>

namespace render::publication {
// The whole physical packet must consist of immutable transfers. Once
// contaminated, even an eligible final job cannot authorize the packet.
class UploadPacket {
public:
    bool Add(std::uint64_t stamp, std::uint64_t frozen, bool safe) {
        if (stamp != value) {
            value=stamp;
            blocked=false;
            bytes=count=0;
        }
        if (!stamp || !frozen || !safe || (frozen&3) || frozen>MaxBytes-bytes) blocked=true;
        if (blocked) return false;
        ++count;
        bytes+=frozen;
        // A batching policy, never a proof of ownership by length.
        return frozen==1920 || bytes>=512*1024 || count>=8;
    }
    std::uint64_t Bytes() const { return bytes; }
    unsigned Count() const { return count; }
private:
    static constexpr std::uint64_t MaxBytes=1024*1024;
    std::uint64_t value{},bytes{};
    unsigned count{};
    bool blocked{};
};
constexpr bool PrefixSize(std::uint64_t bytes) {
    return bytes==65536 || bytes==491520 || bytes==6400;
}
} // namespace render::publication
