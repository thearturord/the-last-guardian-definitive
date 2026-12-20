// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "native/native_vkb.h"
#include "native/native_vkb_compute.h"
#include "native/native_vkb_stream.h"

namespace Core::FramePasses {
// A caller may hand back the current command only while it is still private.
// Issued() includes drops. Check the actual staged job before publishing any effects.
template<Vkb::Stream::Work Kind, class Record, class Effects>
[[nodiscard]] const char* IssuePrivate(u32 queue, Record record, Effects effects, bool exercise = false) {
    namespace S = Vkb::Stream;
    using Vkb::Graphics::DrawOutcome;
    constexpr bool draw = Kind == S::Work::Draw;
    static_assert(draw || Kind == S::Work::Dispatch);
    if (queue > 64 || (draw && queue != Vkb::GraphicsQueue)) return "unknown_queue";
    if (S::Staging()) return "nested_stage";
    Vkb::Graphics::FlushBatch(); // keep previous draws out of the rollback
    if (!S::StageBegin()) return "stage_unavailable";
    const auto result = record();
    if constexpr (draw) Vkb::Graphics::FlushBatch(); // also on failure, before discarding
    const auto discard = [](const char* reason) {
        S::StageDiscard();
        return reason;
    };
    if (result.outcome == DrawOutcome::Dropped) return discard("dropped");
    if (result.outcome != DrawOutcome::Recorded) return discard(draw ? "refused_at_draw" : "refused_at_dispatch");
    if constexpr (!draw) {
        if (result.killed) return discard("killed");
    }
    if (!S::StagedCommand(Kind, queue)) return discard("invalid_stage");
    if (exercise) return discard("exercise_discard");
    S::StageCommit();
    effects();
    return nullptr;
}
} // namespace Core::FramePasses
