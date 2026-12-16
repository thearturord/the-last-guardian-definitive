// SPDX-License-Identifier: GPL-2.0-or-later
// record: a frozen Schedule -> typed commands. Spans record independently, in any order and on any thread; the unit joins them in pass order and hands
// them to the sink once, or not at all. A recorder sees only the Schedule: the store, the snapshot and the resource table are out of reach.
#pragma once
#include <mutex>
#include <string>
#include <vector>
#include "shadow_scene/pass_graph.h"

namespace shadow {
namespace cmd {
struct Wait { u32 node{}; bool operator==(const Wait&) const = default; };
struct Access { Key resource{}; u64 content{}, storage{}, offset{}, bytes{}; Stage stage{}; bool write{}; bool operator==(const Access&) const = default; };
struct Begin { Key atlas{}; u32 slot{}, size{}; FrameStamp stamp{}; bool operator==(const Begin&) const = default; };
struct Clear { float depth{}; bool operator==(const Clear&) const = default; };
/// Instead of Clear: the pass goes on over the depth the slot holds
struct Keep { bool operator==(const Keep&) const = default; };
struct SetViewport { Viewport v{}; bool operator==(const SetViewport&) const = default; };
struct Pipeline { DepthVariant variant{}; CompareOp compare{}; CullMode cull{}; float bias_constant{}, bias_slope{}; u32 stride{}, position_offset{}, uv_offset{~0u}; FrontFace front{}; bool second_uv{}; bool operator==(const Pipeline&) const = default; };
struct Index { Key buffer{}; u32 bytes{}; bool operator==(const Index&) const = default; };
struct Vertex { Key buffer{}; bool operator==(const Vertex&) const = default; };
struct Constants { std::array<float, 16> clip_from_object{}; bool operator==(const Constants&) const = default; };
struct Draw { Key instance{}; u32 section{}, first{}, count{}; std::int32_t base{}; bool operator==(const Draw&) const = default; };
/// A group's instance records, and the list of those to draw (invalid key: record i is instance i)
struct Instances { Key records{}, list{}; bool operator==(const Instances&) const = default; };
/// What a variant reads besides the vertices. Streams are per vertex; unused keys stay invalid.
struct Streams { Key uv1{}, packed_ids{}, packed_matrices{}, blend_weights{}, cell_ids{}, cell_table{}; bool operator==(const Streams&) const = default; };
struct Alpha { Key texture{}; AlphaTest test{}; bool operator==(const Alpha&) const = default; };
struct DrawGroup { Key instance{}; u32 section{}, first{}, count{}; std::int32_t base{}; u32 instances{}; bool operator==(const DrawGroup&) const = default; };
/// (the arguments hold count, instances, first index and base vertex)
struct DrawIndirect { Key instance{}; u32 section{}; Key args{}; u64 offset{}; bool operator==(const DrawIndirect&) const = default; };
/// The next draw is tested but not written, inside occlusion query `index`
struct Probe { u32 index{}; bool operator==(const Probe&) const = default; };
struct End { bool operator==(const End&) const = default; };
struct Signal { u32 node{}; bool operator==(const Signal&) const = default; };
} // namespace cmd
using Command = std::variant<cmd::Wait, cmd::Access, cmd::Begin, cmd::Clear, cmd::SetViewport, cmd::Pipeline, cmd::Index, cmd::Vertex, cmd::Constants, cmd::Draw, cmd::End, cmd::Signal, cmd::Instances, cmd::Alpha,
                             cmd::DrawGroup, cmd::DrawIndirect, cmd::Streams, cmd::Probe, cmd::Keep>;
std::string ToText(const Command& c);

/// Where a whole unit goes, once. False: the sink took nothing (it must not keep a part).
class CommandSink {
public:
    virtual ~CommandSink() = default;
    virtual bool Submit(std::vector<Command>&& unit) = 0;
};

/// One span's private commands. Each span binds all its state: it depends on no other span having run.
struct Chunk {
    Schedule of;
    u32 span{};
    std::vector<Command> commands;
};
/// The pipeline a packet binds (a backend makes them ahead of the recording)
cmd::Pipeline PipelineOf(const Pass& pass, const Packet& p);
Result<Chunk> RecordSpan(const Schedule& s, u32 span);

/// What is true now, at commit: a unit made for another world or another atlas must not reach the sink
struct Live {
    u64 load{};
    Key atlas{};
};
/// One unit: spans in, one commit or nothing. Keeps the schedule (and the storage it holds) until Completed(). Thread safe.
class Unit {
public:
    explicit Unit(Schedule s) : schedule_(std::move(s)), chunks_(schedule_->spans.size()) {}
    std::optional<Refusal> Deliver(Chunk c);
    void Cancel();
    std::optional<Refusal> Commit(CommandSink& sink, const Live& live);
    /// The GPU finished the unit (or it was never submitted): the storage it held may go
    void Completed();

private:
    enum class State : u8 { Open, Cancelled, Committed, Failed };
    std::mutex m_;
    State state_{State::Open};
    Schedule schedule_;
    std::vector<std::optional<Chunk>> chunks_;
};
} // namespace shadow
