// SPDX-License-Identifier: GPL-2.0-or-later
// programs: the recompiled material programs as they are made while the game runs, each with the slots it reads and a pipeline of our own. Any thread may add;
// a plan takes the shelf of its moment and draws with programs that were on it.
#pragma once
#include <mutex>
#include "geometry_live/gpu.h"
#include "geometry_live/plan.h"

namespace geometry::live {
class Programs {
public:
    void Open(vk::Device device, bool subgroup64) { (void)gpu_.Make(device, subgroup64); }
    /// Null: it is there (a pair of programs that is known already stays the one it was). Otherwise why this one cannot be used
    const char* Add(const ProgramName& name, const ProgramRec& reads, const ProgramCode& code);
    [[nodiscard]] std::shared_ptr<const Shelf> Now() const;
    [[nodiscard]] const Gpu& Backend() const { return gpu_; }

private:
    mutable std::mutex m_;
    std::shared_ptr<const Shelf> shelf_ = std::make_shared<const Shelf>();
    Gpu gpu_;
};
} // namespace geometry::live
