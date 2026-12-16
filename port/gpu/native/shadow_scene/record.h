// SPDX-License-Identifier: GPL-2.0-or-later
// record: a frozen Schedule -> the depth pass's typed commands, span by span.
#pragma once
#include <string>
#include <vector>
#include "render_core/record.h"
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

using CommandSink = Sink<Command>;
using Chunk = SpanChunk<Schedule, Command>;
/// The pipeline a packet binds (a backend makes them ahead of the recording)
cmd::Pipeline PipelineOf(const Pass& pass, const Packet& p);
Result<Chunk> RecordSpan(const Schedule& s, u32 span);

/// What is true now, at commit: a unit made for another world or another atlas must not reach the sink
struct Live {
    u64 load{};
    Key atlas{};
};
/// The depth pass as one unit (render_core/record.h)
class Unit : public SpanUnit<Schedule, Command> {
public:
    explicit Unit(Schedule s) : SpanUnit(s, s->spans.size()) {}
    std::optional<Refusal> Commit(CommandSink& sink, const Live& live);
};
} // namespace shadow
