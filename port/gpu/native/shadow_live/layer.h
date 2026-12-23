// SPDX-License-Identifier: GPL-2.0-or-later
// layer: the live side of the still layer (shadow_scene/still.h): its draws as one set of commands, its image, and the decision, in stream order, whether the
// image still shows what is behind it. Names cross the threads, never handles: every buffer is looked up where its job is resolved.
#pragma once
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>
#include "render_core/triangle_runs.h"
#include "native/native_vkb_objects.h"
#include "shadow_live/facts.h"
#include "shadow_live/gpu.h"
#include "shadow_scene/still.h"

namespace Core::ShadowOwn {
/// Where a resource is in a list, by its index in the scene
struct Places {
    std::vector<u32> at; ///< + 1; 0: not in the list
    void Put(const shadow::Key& k, std::size_t place) {
        if (at.size() <= k.index) at.resize(k.index + 1, 0);
        at[k.index] = static_cast<u32>(place) + 1;
    }
    [[nodiscard]] std::size_t Find(const shadow::Key& k) const { return k.index < at.size() && at[k.index] != 0 ? at[k.index] - 1 : ~std::size_t{0}; }
};
/// Commands and the names of what they read
struct DrawSet {
    render::runs::Visible visible; ///< (render_core/triangle_runs.h) by draw: the index ranges the light can see; empty: every draw whole
    struct Buffer {
        shadow::Key key;
        shadow::live::BufferFact at;
        u64 align{1};
        u32 packedOwner{};
    };
    struct Texture {
        shadow::Key key;
        u64 view{};
    };
    struct Member {
        shadow::StillLayer::Name name{};
        std::vector<u32> reads; ///< places in `buffers`, then (after their number) in `textures`
    };
    std::vector<shadow::Command> commands;
    std::vector<Buffer> buffers;
    std::vector<Texture> textures;
    std::vector<std::pair<shadow::live::PipelineKey, vk::Pipeline>> pipelines, marking; ///< `marking`: the same ones that also write the tile marks (none: not asked for)
    std::vector<Member> members; ///< a layer's
    struct Group { ///< (tile marks) an instance group whose mesh is known: its copies are marked by their boxes
        shadow::Key records, list, args;
        u64 args_offset{};
        shadow::live::GroupReach reach; ///< all but the buffers
    };
    std::vector<Group> groups;
    Places places;               ///< of both lists
    u32 draws{};
    s64 triangles{};
    u32 plant_lists{}, plant_direct{};
};
/// What a set's names are in the device, at one moment of the stream
struct Bound {
    std::vector<shadow::live::BufferBinding> buffers; ///< no buffer: not there (its draws are left out)
    std::vector<shadow::live::ImageBinding> textures;
    struct Found { u32 missing{}, in_place{}; };
    Found FindBuffers(const DrawSet& set); ///< where the job is resolved
    bool FindTextures(const DrawSet& set); ///< where the job is made; false: one is not there (its draws are left out, as a buffer's)
};
[[nodiscard]] shadow::live::Bindings BindingsOf(const DrawSet& set, const Bound& bound, const shadow::Key& atlas, const shadow::live::ImageBinding& slot, vk::Sampler sampler, vk::PipelineLayout layout, u64 alignment, vk::QueryPool probes);

class Layer {
public:
    shadow::live::LayerImage image;
    /// The resolver, once per job, in the order of the stream
    struct Fill { ///< the image drawn anew
        u64 number{};
        std::vector<u64> handles; ///< of what the layer read
    };
    /// `fill`: set when the answer is Make
    shadow::LayerBook::Use Decide(u64 serial, u64 number, u64 label, const DrawSet& set, Fill& fill);
    /// The recording thread, as it records that fill: from here on every write to what the layer read is looked at
    static void Watch(Fill&& fill);
    /// The planner: sections whose bytes change again and again
    [[nodiscard]] std::vector<shadow::StillLayer::Name> TakeRejected();
    void Forget() { forget_.store(true, std::memory_order_relaxed); }
    struct Counts { std::atomic<u64> copied{0}, made{0}, drawn{0}, rewritten{0}, unannounced{0}, rejected{0}, other_object{0}, moved{0}, written_buffer{0}, written_texture{0}, sent_changing{0}, sent_not_there{0}, sent_not_watchable{0}; }; ///< the last four: reads that had changed, by cause. sent_*: why members were sent away
    Counts n;

private:
    static constexpr u32 Often = 3;     ///< changes after which a member is not worth keeping
    static constexpr u64 Within = 600;  ///< jobs: what changed longer ago does not count
    struct Times { u64 id{}, last{}; u32 n{}; }; ///< of one object at that address: another one there starts anew
    void Changed(const DrawSet& set, const std::vector<u32>& which, bool at_once);
    std::mutex m_;
    shadow::LayerBook book_;
    std::vector<Core::Vkb::ContentAsk> asks_;
    std::vector<Core::Vkb::ContentFacts> held_, now_;
    u64 making_{};
    std::unordered_map<u64, Times> times_; ///< by address or view
    u64 asked_{};                          ///< the job being decided
    std::vector<shadow::StillLayer::Name> rejected_;
    std::atomic<bool> forget_{false};
};
} // namespace Core::ShadowOwn
