// SPDX-License-Identifier: GPL-2.0-or-later
// hidden: which still sections add nothing to the light's depth map, from our own measurement. No engine visibility answer is read.
//   Measuring frame: the still opaque sections are drawn first; then every still section is drawn again, tested but not written, inside an occlusion query;
//   then the rest. The image is the one of an ordinary frame.
//   Later frames: a section none of whose samples passed is left out while it, the light and every section seen in front (the witnesses) are unchanged.
// Why that is exact: the test is less-or-equal and the same pipeline draws both times, so a section that holds the nearest depth anywhere passes there. A
// section without a passing sample is everywhere behind the witnesses' depth, and they are still drawn. New and moving sections only bring depth nearer.
// What a packet does not show is the contents behind its names. The caller says them (Contents): a section whose vertices, indices or texture were written
// since is another section, hidden or witness. Launch two3 measured while buffers of a level just loaded were still being written, and left out for 120 frames
// what was visible once they were there (tests/scene_replay/live reproduces it).
// A section is left out after two measurements, `confirm` frames apart, that saw nothing of it. Should a measurement see one that the last did not while nothing
// the rule knows of changed, the rule does not hold here: nothing is left out of this light's view any more, and the report says so (contradicted).
#pragma once
#include <functional>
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
        u32 confirm{10};  ///< frames until a measurement that saw nothing of a section for the first time is made again; 0: one is enough
    };
    /// For every packet a number that is another one once something it reads has been written; 0: not to be told (never still). Empty: contents never change
    using Contents = std::function<void(std::span<const Packet* const>, std::span<u64>)>;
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
    Outcome Apply(Pass& pass, bool can_measure, std::span<const Key> resting = {}, const Contents& contents = {});
    /// samples[i] != 0: probe i + 1 had a sample that passed
    void Deliver(u64 measure, std::span<const u32> samples);
    /// The caller lost track of what changed: nothing is left out until it is measured again
    void Forget() { Break(); }
    /// Forget, and keep nothing to look at again: for one that is not used
    void Leave() {
        if (!sections_.empty() || n_.holds) Break(), sections_.clear(), open_ = {};
    }
    /// The measurement was never drawn
    void Drop(u64 measure);
    struct Counts {
        u64 measured{}, delivered{}, dropped{}, broken{}; ///< broken: a witness changed
        u64 rewritten{};     ///< still sections whose contents were written
        u64 contradicted{};  ///< sections measured as hidden and then seen, with nothing changed
        Key contradiction{}; ///< the first one's instance
        u32 still{}, hidden{}, witnesses{};               ///< now
        bool holds{};
    };
    [[nodiscard]] const Counts& Now() const { return n_; }

private:
    struct Section {
        Packet packet{};
        u64 since{}, seen{}; ///< the frame it became what it is; the last frame it was in
        u64 asked{};         ///< its `since` when it was last measured
        u64 content{};
        u32 unseen{}; ///< measurements in a row that saw nothing of it, all against witnesses that are still the same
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
    bool want_whole_{}, unsure_{}; ///< unsure: a section was not seen once and is to be measured again soon
    std::vector<const Packet*> asked_;
    std::vector<u64> answers_;
    Counts n_{};
};
} // namespace shadow
