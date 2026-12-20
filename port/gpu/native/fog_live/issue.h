// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "native/frame_passes/private_issue.h"

namespace Core::FogOwn {
// Fog always uses an async game queue. Queue zero is valid only for graphics callers.
template<class Record, class Effects>
[[nodiscard]] const char* IssuePrivate(u32 queue, Record record, Effects effects, bool exercise = false) {
    if (!queue || queue > 64) return "unknown_queue";
    return FramePasses::IssuePrivate<Vkb::Stream::Work::Dispatch>(queue, record, effects, exercise);
}
} // namespace Core::FogOwn
