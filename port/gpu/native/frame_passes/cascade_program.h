// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "cascades.h"

namespace frame_passes {
// A depth restore draws a texture. It is not a cache miss followed by a Z
// pass. SetTarget is observable even if the corresponding list is empty.
enum class CascadeOp { ClearZero, ClearOne, Restore, SetTarget, Constants, ZPass, Decompress };
struct CascadeCommand {
    CascadeOp op{};
    unsigned layer{};
    bool cached{};
    constexpr bool operator==(const CascadeCommand&) const = default;
};
struct CascadeProgram {
    std::array<CascadeCommand, 4 * 5> ops{};
    unsigned size{};
    bool overflow{};
    constexpr void Add(CascadeOp op, unsigned layer, bool cached=false) {
        if (size == ops.size()) overflow = true;
        else ops[size++] = {op, layer, cached};
    }
    constexpr bool operator==(const CascadeProgram&) const = default;
};

// Also used for comparison against the original call order. This step only
// describes intent. The graph importer checks storage and actual readiness.
constexpr CascadeProgram Sequence(const Cascades& plan, unsigned populated, unsigned suppressed=0) {
    using enum Cascade::Start;
    CascadeProgram p;
    for (unsigned i=0; i<plan.size(); ++i) {
        switch (plan[i].start) {
        case ClearZero: p.Add(CascadeOp::ClearZero, i); break;
        case ClearOne: p.Add(CascadeOp::ClearOne, i); break;
        case RestoreDepth: p.Add(CascadeOp::Restore, i); break;
        default: break;
        }
    }
    for (unsigned i=0; i<plan.size(); ++i) {
        if (!plan[i].selectCasters) continue;
        p.Add(CascadeOp::SetTarget, i);
        if (!(populated & (1u<<i))) continue;
        p.Add(CascadeOp::Constants, i);
        if (!(suppressed & (1u<<i))) p.Add(CascadeOp::ZPass, i, plan[i].cacheFlag);
    }
    for (unsigned i=0; i<plan.size(); ++i)
        if (plan[i].start == ClearOne || plan[i].start == ClearZero)
            p.Add(CascadeOp::Decompress, i);
    return p;
}
} // namespace frame_passes
