// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "submission.h"

namespace render {
// The producer has closed the frame, including the final compute kick.
// Preflight without consuming anything. Only an entirely ready list can
// leave, and only the graphics queue can get authority from this boundary.
struct FrameSeal {
    enum class Stop : unsigned { Ready, Gate, Previous, Engine, Label, Query,
                                 Unsupported, MissingPass, Injected, Observe, Count };
    SubmissionPlan order;
    unsigned spots{}, cameras{}, graphics{}, external{}, markers{}, queries{};
    Stop stop{Stop::Ready};

    bool Add(unsigned queue, unsigned mark, std::uint64_t label, bool published,
             unsigned tag, int query, bool unsupported) {
        if (stop!=Stop::Ready) return false;
        using Kind=SubmissionPlan::Kind;
        using Result=SubmissionPlan::Result;
        if (queue>64 || (!queue && published) || (queue && !published))
            stop=Stop::Engine;
        else if (unsupported || tag>2 || (tag && (queue || mark || query)) || (mark && query))
            stop=Stop::Unsupported;
        else if (mark>2 || order.Add(queue,Kind(mark),label,!queue || published)
                            !=(mark ? Result::Consume : Result::Send))
            stop=Stop::Label;
        else if (query && ((query!=1 && query!=-1) || (query==1 ? queries!=0 : queries!=1)))
            stop=Stop::Query;
        if (stop!=Stop::Ready) return false;
        if (query) queries=query==1;
        if (mark) ++markers;
        else if (queue) ++external;
        else ++graphics;
        spots+=tag==1;
        cameras+=tag==2;
        return true;
    }
    Stop Finish() const {
        if (stop!=Stop::Ready) return stop;
        if (queries) return Stop::Query;
        if (spots!=2 || cameras!=1 || graphics<=3) return Stop::MissingPass;
        return Stop::Ready;
    }
};
}
