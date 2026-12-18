// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "common/types.h"

namespace Core::NativeDraw {
// Only detach a successful, exact, in-place map from this thread. S3 maps a
// second resource before writing either one. Finish after the producer loop.
[[nodiscard]] u64 DetachLightMap(u64 resource, u64 pointer, u64 bytes);
void FinishLightMap(u64 memory, u64 bytes);
}
namespace Core::Vkb {
void PublishLightMap(u64 memory, u64 bytes);
}
