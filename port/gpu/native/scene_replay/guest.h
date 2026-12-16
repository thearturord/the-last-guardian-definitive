// SPDX-License-Identifier: GPL-2.0-or-later
// guest: the few names the readers use, outside of the game: the memory is a capture's, mapped where it was (memory.h: Mapped)
#pragma once
#include <cstring>
#include "common/types.h"

namespace Core::NativeGuest {
inline u64 g_image_base = 0; ///< of the capture
template <class T>
inline T R(u64 address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}
inline u64 Global(u64 ghidra) {
    return g_image_base + (ghidra - 0x1000000);
}
constexpr u64 App = 0x069a1b40;
} // namespace Core::NativeGuest
