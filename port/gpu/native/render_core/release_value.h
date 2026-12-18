// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <memory>
#include "render_core/flights.h"

namespace render {
// One reservation per stream submission. Pass this callback to
// Stream::WhenValue during recording. It may run immediately or be held
// until the game releases a prerecorded job. Destroying the last copy
// without invoking it is valid only when the job was discarded unsent.
// The Flights owner must outlive the stream and all queue completions.
[[nodiscard]] inline std::function<void(u64)> AtRelease(Flights::Going ticket, Lane lane) {
    auto keep = std::make_shared<Flights::Going>(std::move(ticket));
    return [keep = std::move(keep), lane](u64 value) {
        // Zero cannot prove a submission. Quarantine until teardown.
        keep->Submitted(lane, value ? value : ~u64{});
        keep->Done();
    };
}
} // namespace render
