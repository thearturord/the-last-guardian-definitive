// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <cstdint>
#include <unordered_set>

namespace render {
// One walk of a sealed, ordered list. Edges point forward only. A label
// identifies a set of earlier signals, not necessarily just the newest.
// Rebuild at every publication, so retiring a signal cannot satisfy a later
// use of the same address. No speculative execution past a mutable input.
class SubmissionPlan {
public:
    enum class Kind : std::uint8_t { Work, Signal, Wait };
    enum class Result { Send, Consume, Defer, Blocked, Invalid };

    Result Add(unsigned queue, Kind kind, std::uint64_t label, bool published) {
        if (queue >= stopped.size() || kind > Kind::Wait || (kind != Kind::Work && !label))
            return Result::Invalid;
        auto& blocked = stopped[queue];
        if (!published || blocked) {
            blocked = true;
            if (kind == Kind::Signal) pending.insert(label);
            return Result::Defer;
        }
        if (kind == Kind::Wait && pending.contains(label)) {
            blocked = true;
            return Result::Blocked;
        }
        return kind == Kind::Work ? Result::Send : Result::Consume;
    }

    // Only the two large, individually recorded native passes are boundaries.
    // The following packet uses the stream's normal new-command-buffer barrier.
    static bool EndPacket(unsigned tag, bool ordinary, bool insideQuery,
                          bool sideQueue, bool sharedTask) {
        return (tag == 1 || tag == 2) && ordinary && !insideQuery && !sideQueue && !sharedTask;
    }

private:
    std::array<bool,65> stopped{};
    std::unordered_set<std::uint64_t> pending;
};
} // namespace render
