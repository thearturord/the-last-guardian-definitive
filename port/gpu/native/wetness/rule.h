// SPDX-License-Identifier: GPL-2.0-or-later
// When the wetness pass's force step (Water_SimulateCompute 0x0199bf00, its third phase; programs 08d09057 and 3cc5f11c) cannot change anything.
// The programs walk the frame's force list (FrameData + 0x31ed0, 64 byte records, flags at + 60) and look only at records with (flags & 0x11) != 0 and (flags & 0x180) != 0. With none,
// the first writes clamp(w + 0, 0, 1): the wetness it read, bit for bit, for every w the pass's programs can have written; the second the same, and nothing into its paint buffer.
// Decided from this frame's list alone: nothing is put off, no history and no visibility enter. (tests/scene_replay/wet_force.cpp runs the programs themselves.)
#pragma once
#include <cstdint>
#include <cstring>
namespace Core::WetRule {
constexpr std::uint32_t RecordBytes = 64, FlagsAt = 60, MostRecords = 128;
inline bool Acts(std::uint32_t flags) { return (flags & 0x11u) != 0 && (flags & 0x180u) != 0; }
/// `count` as the program gets it (an unsigned number of records). A list that is no list: false, the step runs
inline bool NoForceActs(const void* records, std::uint32_t count) {
    if (count > MostRecords || (records == nullptr && count != 0)) return false;
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t flags;
        std::memcpy(&flags, static_cast<const std::uint8_t*>(records) + std::size_t{RecordBytes} * i + FlagsAt, 4);
        if (Acts(flags)) return false;
    }
    return true;
}
} // namespace Core::WetRule
