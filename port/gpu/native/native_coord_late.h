// COORD-1212-bazzite C6a (D6 / D16): the late-write audit, independent of the declarations.
//
// Buffers the GPU reads in place are guest memory (the host import's backing view): a CPU write to them after our submission and before the GPU has
// finished with the unit changes what the GPU may read. Neither the barrier tracker nor the declarations can see that (they record which ranges are used,
// not when the game writes them). The audit hashes the in-place bytes every submitted unit reads when it is submitted and again when the GPU has completed
// it (on its own thread); a difference is a CPU write while the unit was in flight. Units are classed by how they were submitted (held and released at the
// game's submit, the open stream, issued ahead by the scheduler, routed to compute) so a coordination feature that raises the rate stands out against the
// feature-off baseline. Off by default: /coord?late_audit=1 (TLG_COORD_LATE_AUDIT). It reads memory only; the game is not changed.
#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"
#include "native/native_coord.h"

namespace Core::Vkb::Coord::LateWrite {

[[nodiscard]] bool On();
void SetOn(bool on);
[[nodiscard]] bool EnvDefault();

/// How a unit was submitted (bits)
enum Class : u8 { Held = 1, Stream = 2, Routed = 4, Graph = 8 };
/// The bytes under a footprint range when it is a read of an in-place buffer (null: not in place); set by the stream at Init
using BytesFn = const u8* (*)(u64 handle, u64 begin, u64 bytes);
/// The value the GPU has completed (all queues); set by the stream at Init
using DoneFn = u64 (*)();
void Init(BytesFn bytes, DoneFn done);
/// Unit `value` goes to the queue with these recorded uses: the in-place reads are hashed now
void AtSubmit(u64 value, const Footprint& recorded, u8 cls);

/// The audit's own controls (/coord_selftest late_write): a private buffer registered as a unit the GPU never completes is written: the change must be
/// counted (positive); one registered as already completed is written: it must not be (negative). Needs the audit on.
[[nodiscard]] nlohmann::json Probe();

[[nodiscard]] nlohmann::json Report();

} // namespace Core::Vkb::Coord::LateWrite
