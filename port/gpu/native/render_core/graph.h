// SPDX-License-Identifier: GPL-2.0-or-later
// graph: what a pass touches, and what it has to wait for. UseCollector: one pass, exact ranges, all checks before anything is recorded; a refused pass has
// produced no command. FrameGraph: several passes in the order they are meant, who makes what for whom, and which of them may run side by side.
#pragma once
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>
#include "render_core/resources.h"

namespace render {

enum class Stage : u8 { Index, Vertex, DepthTarget, Indirect, Pixel, ColorTarget, Compute, Copy };
const char* StageName(Stage s);
struct Use {
    Key resource{};
    u64 content{}, storage{};
    u64 offset{}, bytes{}; ///< exact byte range (an image: its whole backing)
    Stage stage{Stage::Index};
    bool write{};
    std::shared_ptr<const Backing> hold; ///< keeps the storage alive while the schedule lives
};
/// Another pass of the frame's graph (id > 0; `after`: the nodes it waits for)
struct Node {
    u32 id{};
    std::vector<u32> after;
};
struct Dependencies {
    std::vector<Use> uses;  ///< sorted by (resource, stage, offset), merged
    std::vector<u32> waits;
};
/// One pass's uses, as it is planned. Each is checked where it is named: this frame's version, a lease on the current storage, a known writer, the range
/// inside the lease.
class UseCollector {
public:
    /// `node`: this pass's id
    UseCollector(const ResourceTable& table, u32 node, std::span<const Node> others, std::size_t expect = 0);
    std::optional<Refusal> Buffer(const Key& k, Stage stage, u64 offset, u64 bytes, bool write = false);
    /// All of it. The same buffer at the same stage again costs nothing
    std::optional<Refusal> WholeBuffer(const Key& k, Stage stage, bool write = false);
    std::optional<Refusal> Image(const Key& k, Stage stage, bool write = false);
    /// Aliasing (nothing else may share the storage this pass writes), cycles and missing nodes anywhere behind the waits, then the merged list
    Result<Dependencies> Finish();

private:
    std::optional<Refusal> Note(const Key& k, Stage stage, u64 offset, u64 bytes, bool image, bool write);
    const ResourceTable& table_;
    u32 node_;
    std::span<const Node> others_;
    std::vector<Use> uses_;
    std::vector<u32> waits_;
    std::array<std::pair<Key, Stage>, 256> whole_{}; ///< (whole resources repeat from draw to draw: noted once while they stay in this small table)
};

/// The passes of a frame, added in the order they are meant to take effect: a read sees the last write added before it. Edges only point back, so there is
/// no cycle to find; what is refused is a read nobody wrote or published, and a use a pass did not declare.
class FrameGraph {
public:
    struct Declared {
        std::string name;
        std::vector<Key> reads, writes;
    };
    /// The pass's node id (from 1 on)
    u32 Add(Declared pass);
    struct Planned {
        std::vector<Node> nodes;  ///< in the order added
        std::vector<u32> level;   ///< per node: passes of one level do not wait for each other
    };
    /// `frame`: what is known before the first pass of the frame
    [[nodiscard]] Result<Planned> Plan(const ResourceTable& frame) const;
    /// The same facts as pass `node` finds them: what an earlier pass writes is pending, with its writer and its new version
    [[nodiscard]] ResourceTable Seen(const ResourceTable& frame, u32 node) const;
    /// Everything the pass really uses was declared, the writes as writes
    [[nodiscard]] std::optional<Refusal> Covers(u32 node, const Dependencies& used) const;

private:
    std::vector<Declared> passes_;
};
} // namespace render
