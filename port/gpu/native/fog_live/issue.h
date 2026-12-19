// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "native/native_vkb_compute.h"
#include "native/native_vkb_stream.h"

namespace Core::FogOwn {
// The game may issue this command only after a private attempt has been discarded.
// In particular DispatchResult::Issued includes drops. Never retry a published job.
template<class Record, class Effects>
[[nodiscard]] const char* IssuePrivate(u32 queue, Record record, Effects effects) {
    namespace S = Vkb::Stream;
    using Vkb::Graphics::DrawOutcome;
    if (!queue || queue > 64) return "unknown_queue";
    if (S::Staging()) return "nested_stage";
    Vkb::Graphics::FlushBatch(); // never roll back an earlier draw with this command
    if (!S::StageBegin()) return "stage_unavailable";
    const auto result = record();
    const auto discard = [](const char* reason) {
        S::StageDiscard();
        return reason;
    };
    if (result.outcome == DrawOutcome::Dropped) return discard("dropped");
    if (result.outcome != DrawOutcome::Recorded) return discard("refused_at_dispatch");
    if (result.killed) return discard("killed");
    if (!S::StagedDispatch(queue)) return discard("invalid_stage");
    S::StageCommit();
    effects();
    return nullptr;
}
} // namespace Core::FogOwn
