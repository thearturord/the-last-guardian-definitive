// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "common/types.h"
#include <vector>

namespace Core::ShadowOwn {
// Only active on the render thread around the complete engine entry.
// Keep the original argument order, object constants and both CB2 slots.
struct SerialBinding {
    u64 object, vertex, pixel;
    u32 count, first;
};
inline thread_local std::vector<SerialBinding>* serialBindings{};
bool BothStarted();
}
