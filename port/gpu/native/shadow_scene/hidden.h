// SPDX-License-Identifier: GPL-2.0-or-later
// hidden: which still sections add nothing to the light's depth map, from our own measurement. No engine visibility answer is read.
//   Measuring frame: the still opaque sections are drawn first; then every still section is drawn again, tested but not written, inside an occlusion query;
//   then the rest. The image is the one of an ordinary frame.
//   Later frames: a section none of whose samples passed is left out while it, the light and every section seen in front (the witnesses) are unchanged.
// Why that is exact: the test is less-or-equal and the same pipeline draws both times, so a section that holds the nearest depth anywhere passes there. A
// section without a passing sample is everywhere behind the witnesses' depth, and they are still drawn. New and moving sections only bring depth nearer.
// What the packets cannot show (vertices rewritten in place) is bounded by measuring again after `again` frames.
#pragma once
#include <span>
#include <unordered_map>
#include <vector>
#include "shadow_scene/depth_planner.h"

namespace shadow {
class HiddenSections {
public:
    struct Options {
        u32 still{30};   ///< frames a section must be the same before it is measured, and the pause after a witness changed
        u32 again{120};  ///< frames after which everything is measured anew
        u32 growth{8};   ///< this many still sections not measured yet: measure sooner
        u32 probes{2048}; ///< queries per measurement
    };
    HiddenSections() = default;
    explicit HiddenSections(const Options& o) : o_(o) {}
    struct Outcome {
        u64 measure{};  ///< not 0: this pass measures; deliver its answers under this number
        u32 probes{};
        u32 left_out{}; ///< sections
        u64 left_out_indices{};
        bool again{}; ///< a witness changed while instances rested: the pass is not whole. Describe it with nothing resting and call again
    };
    /// The instances all of whose sections are hidden: while such a one is the same (the caller's check: transform, sections, materials) and cast by the
    /// view, it need not be described. Empty when the next pass has to be whole (a measurement is due).
    [[nodiscard]] const std::unordered_map<u32, Key>& Resting() const;
    /// Takes the hidden sections out of the pass, or turns it into a measuring one (only when `can_measure`: a set of queries is free). Once per frame.
    /// `resting`: casters of the view left out of `pass`, from Resting()
    Outcome Apply(Pass& pass, bool can_measure, std::span<const Key> resting = {});
    /// samples[i] != 0: probe i + 1 had a sample that passed
    void Deliver(u64 measure, std::span<const u32> samples);
    /// The caller lost track of what changed: nothing is left out until it is measured again
    void Forget() { Break(); }
    /// The measurement was never drawn
    void Drop(u64 measure);
    struct Counts {
        u64 measured{}, delivered{}, dropped{}, broken{}; ///< broken: a witness changed
        u32 still{}, hidden{}, witnesses{};               ///< now
        bool holds{};
    };
    [[nodiscard]] const Counts& Now() const { return n_; }

private:
    struct Section {
        Packet packet{};
        u64 since{}, seen{}; ///< the frame it became what it is; the last frame it was in
        u64 asked{};         ///< its `since` when it was last measured
        bool hidden{};
    };
    struct Measured {
        u64 number{}, frame{};
        std::vector<u64> sections; ///< by probe
        std::vector<bool> opaque;
    };
    void Break();
    [[nodiscard]] bool Due(u32 still, u32 fresh) const;
    std::unordered_map<u32, Key> resting_;                  ///< by instance index
    std::unordered_map<u32, std::vector<u64>> resting_sections_;
    Options o_{};
    std::unordered_map<u64, Section> sections_;
    std::vector<u64> witnesses_;
    Measured open_{};
    Viewport viewport_{};
    Key light_{};
    u64 frame_{}, measured_at_{}, held_from_{}, broken_at_{}, number_{};
    bool want_whole_{};
    Counts n_{};
};
} // namespace shadow
