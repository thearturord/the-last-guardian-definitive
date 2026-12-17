// SPDX-License-Identifier: GPL-2.0-or-later
// lighting_programs: the compute programs that light a frame (M3). One list for the capture that asks for them and for the replay that has to find all of them again
#pragma once
#include <array>
#include "common/types.h"

namespace Core::SceneCapture {
struct LightingProgram { u64 hash; const char* what; };
inline constexpr std::array<LightingProgram, 6> LightingPrograms{{{0xd3bcee20, "tile cull"}, {0xc7bc26c4, "deferred, first"}, {0xf3d1253d, "deferred, indirect"}, {0x775d0654, "deferred, ambient"}, {0x1930bb5e, "occlusion"}, {0x572b61b9, "fog volume"}}};
} // namespace Core::SceneCapture
