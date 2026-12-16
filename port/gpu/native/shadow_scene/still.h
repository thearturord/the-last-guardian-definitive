// SPDX-License-Identifier: GPL-2.0-or-later
// still: the part of the light's depth map that does not change, kept in an image of our own (the layer). A frame copies it into the slot and draws the rest
// over it. The depth test is less-or-equal and every draw writes its own depth, so the order of the draws does not matter: the image is the whole pass's.
//   StillLayer (planner): which sections are in the layer. A member that moves, changes or goes makes a new layer at once, without it.
//   LayerBook (stream order): may this frame copy the layer, or must the layer's own sections be drawn again? They are drawn again whenever the bytes behind
//   them may have changed: vertices, indices, textures. The planner need not know: the same commands over new bytes are right.
#pragma once
#include <array>
#include <functional>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>
#include "shadow_scene/depth_planner.h"

namespace shadow {
/// What every packet depends on and a section that is not described (resting) cannot show
struct PassFacts {
    std::optional<LightCamera> camera{};
    Mat44 clip_from_world{};
    float second_reference{};
    u64 sampler{};
    DepthState depth{};
    Key atlas{};
    u32 size{};
};
class StillLayer {
public:
    struct Options {
        u32 still{30};  ///< frames a section must be the same before it may join
        u32 pause{20};  ///< frames between two layers, unless a member was lost
        u32 growth{10}; ///< per cent of the layer's indices that wait to join: a new layer
        u32 least{30};  ///< per cent of the pass's indices a layer must hold (less: a copy costs more than it saves)
        u32 late{300};  ///< so many frames after the last layer one per cent is enough (what was sent away and has settled comes back)
        u64 worth{0};   ///< indices a layer must hold at least: the copy costs the same whatever it holds (measured by the caller)
        u32 shun{60};   ///< after Reject: frames until the bytes behind the section are looked at, and between two looks. It may join again once two looks in a
                        ///< row found the same (a matter of cost alone: what is shown is decided by LayerBook)
        u32 retry{8};   ///< after `may_join` said no (its buffers may not be where they will stay yet); doubled each time, up to `shun`
    };
    StillLayer() = default;
    explicit StillLayer(const Options& o) : o_(o) {}
    struct Outcome {
        u64 layer{}; ///< not 0: `pass` is what is left to draw over layer number `layer`
        bool made{}; ///< a new layer: `still` draws it whole
        Pass still;
        u32 left_out{}; ///< sections in the layer
        u64 left_out_indices{};
        bool again{}; ///< what was left resting cannot be known to be the same: describe the pass with nothing resting and call again
    };
    /// Instances all of whose sections are in the layer: while such a one is the same (the caller's check: transform, sections, materials) and cast by the
    /// view, it need not be described
    [[nodiscard]] const std::unordered_map<u32, Key>& Resting() const { return resting_; }
    /// May the bytes behind a section be watched for changes, and which are they: equal `content` twice: nothing was written between
    struct Admission {
        bool ok{};
        u64 content{};
        Admission(bool o, u64 c = 0) : ok(o), content(c) {} // NOLINT(google-explicit-constructor)
    };
    /// Once per frame. `resting`: casters of the view left out of `pass`, from Resting()
    Outcome Apply(Pass& pass, const PassFacts& facts, std::span<const Key> resting, const std::function<Admission(const Packet&)>& may_join);
    /// These sections' bytes change again and again: out until they have settled. Another generation of the instance is another section
    struct Name {
        Key instance{};
        u32 section{};
        bool operator==(const Name&) const = default;
    };
    void Reject(std::span<const Name> sections);
    void Forget();
    [[nodiscard]] static u64 NameOf(const Packet& p) { return u64{p.instance.index} << 32 | p.section; }
    static constexpr std::size_t PassFactCount = 7, ChangeCount = 6, StateCount = 6;
    struct Counts {
        u64 made{}, lost_members{}, grown{}, forgotten{}, too_small{}; ///< too_small: a layer not worth its copy
        u32 members{};
        u64 indices{};
        bool holds{};
        // why (nothing below decides anything)
        u64 frames{}, tries{}, refused{}; ///< tries: layers attempted; refused: sections `may_join` said no to
        std::array<u64, PassFactCount> resets{}; ///< every section's history ended, by the pass fact that differed (the first frame counts as all)
        std::array<u64, ChangeCount> changed{}, changed_members{}; ///< sections that could be still and were another packet than the frame before
        u64 gone{}, rejected{};  ///< members not in the pass any more; members Reject took
        u64 alpha_changes{}, settled{}, unworthy{}; ///< only the cutout sections' history ended; sections that settled after Reject; layers not tried: too few indices
        struct Share { u32 sections{}; u64 indices{}; };
        std::array<Share, StateCount> now{}; ///< the last pass by what its sections are
    };
    enum PassFact : u8 { FactCamera, FactMatrix, FactSecondReference, FactSampler, FactDepthState, FactAtlas, FactSize };
    enum Change : u8 { ChangeNew, ChangeGeneration, ChangeMatrix, ChangeAlpha, ChangeBuffers, ChangeOther };
    enum State : u8 { Held, Waiting, Young, Refused, Proving, NeverStill }; ///< Refused: `may_join` said no; Proving: Reject took it
    static constexpr std::array<const char*, PassFactCount> FactNames{"camera", "matrix", "second_alpha_reference", "sampler", "depth_state", "atlas", "size"};
    static constexpr std::array<const char*, ChangeCount> ChangeNames{"new_or_was_away", "another_generation", "matrix", "alpha", "buffers", "other"};
    static constexpr std::array<const char*, StateCount> StateNames{"held", "waiting", "young", "refused", "proving", "never_still"};
    [[nodiscard]] const Counts& Now() const { return n_; }

private:
    struct Section {
        Packet packet{};
        u64 since{}, seen{}, shunned{}; ///< the frame it became what it is; the last frame it was in; out until this frame
        u32 order{};
        bool member{};
        u32 refusals{};             ///< by `may_join`, in a row
        bool proving{}, looked{};   ///< sent away by Reject; `content` is what the last look found
        u64 content{};
    };
    void Drop();
    Options o_{};
    PassFacts facts_{};
    std::unordered_map<u64, Section> sections_;
    std::vector<u64> members_;
    std::unordered_map<u32, Key> resting_; ///< by instance index
    std::unordered_map<u32, std::vector<u64>> resting_sections_;
    u64 frame_{}, made_at_{}, number_{};
    bool lost_{};
    Counts n_{};
};

/// What the layer's image holds. Asked once per job, in the order of the stream. `label`: ContentClock::Label taken before the job's place in the stream was
/// opened: every write it covers is in front of the job.
class LayerBook {
public:
    enum class Use : u8 {
        Copy, ///< the image holds the layer and nothing behind it was written since
        Make, ///< draw the layer's sections, then keep them in the image
        Draw, ///< draw them, keep nothing
    };
    /// `unchanged(label)`: no write to anything the layer read has been announced since `label`. `watched()`: everything can be watched (asked only if needed)
    template <class Unchanged, class Watched>
    Use Decide(u64 serial, u64 layer, u64 label, Unchanged&& unchanged, Watched&& watched) {
        if (serial <= serial_) return Use::Draw; // (out of order: the image belongs to the later job)
        serial_ = serial;
        if (holds_ == layer && layer != 0 && unchanged(label_)) return Use::Copy;
        rewritten_ += holds_ == layer && layer != 0;
        if (!watched()) {
            holds_ = 0;
            return Use::Draw;
        }
        holds_ = layer, label_ = label;
        return Use::Make;
    }
    void Forget() { holds_ = 0; }
    [[nodiscard]] u64 Holds() const { return holds_; }
    [[nodiscard]] u64 Rewritten() const { return rewritten_; } ///< times the same layer was drawn again because of its contents

private:
    u64 serial_{}, holds_{}, label_{}, rewritten_{};
};
} // namespace shadow
