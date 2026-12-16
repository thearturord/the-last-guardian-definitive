// SPDX-License-Identifier: GPL-2.0-or-later
// pass: what a geometry pass draws, frozen: packets over tables of bindings and the constant bytes it owns, and the typed commands they become.
// A material's program is content: this file knows which slots a program reads, never what it computes.
#pragma once
#include <string>
#include <vector>
#include "render_core/graph.h"
#include "render_core/record.h"
#include "render_core/scene.h"

namespace geometry {
using namespace render;

/// The G-buffer's targets, in attachment order
enum class Target : u8 { Surface, Normal, MaterialA, MaterialB, Velocity, Count };
constexpr u32 Colours = static_cast<u32>(Target::Count);

/// What a program's stage reads. Slots are the engine's material interface (b0.., t0.., s0..): part of the programs, like their names
enum class BufferKind : u8 { Constants, Stream, Unused };
struct BufferSlot { BufferKind kind{}; u32 slot{}; };
struct StageInputs {
    std::vector<BufferSlot> buffers;
    std::vector<u32> images, samplers;
};
struct ProgramRec {
    StageInputs vertex, pixel;
    bool has_pixel{};
    bool instanced{}; ///< draws a group's kept instances by the GPU's arguments
};

/// One buffer binding: a resource, constant bytes of this pass, or nothing (an input the program declares and never reads)
struct Bound {
    enum class From : u8 { Nothing, Resource, Block };
    From from{From::Nothing};
    Key resource{};
    u32 block{};
    bool operator==(const Bound&) const = default;
};
enum class Cull : u8 { None, Back };
struct RasterState {
    Cull cull{Cull::Back};
    u8 stencil_reference{}, stencil_write{0xff};
    bool operator==(const RasterState&) const = default;
};
struct Packet {
    Key instance{};
    u32 section{};
    u32 program{}; ///< the backend's number
    RasterState raster;
    u32 buffers_at{}, buffer_count{}, images_at{}, image_count{}, samplers_at{}, sampler_count{}; ///< into the pass's tables: vertex stage first, then pixel
    Key indices{};
    u32 first_index{}, index_count{};
    Key args{};        ///< valid: indirect
    u64 args_offset{};
};
struct Pass {
    FrameStamp stamp{};
    std::array<Key, Colours> colour{}; ///< all invalid: depth only
    Key depth{};
    u32 width{}, height{};
    std::vector<Packet> packets;
    std::vector<Bound> buffers;
    std::vector<Key> images;
    std::vector<u32> samplers;
    struct Block { u32 at{}, bytes{}; };
    std::vector<Block> blocks;
    std::vector<u8> constants; ///< the blocks' bytes
    [[nodiscard]] std::span<const u8> Bytes(u32 block) const { return {constants.data() + blocks[block].at, blocks[block].bytes}; }
    u32 Add(std::span<const u8> bytes);
    [[nodiscard]] bool Coloured() const { return colour[0].valid(); }
};

struct Span { u32 first{}, count{}; };
struct ScheduleData {
    Pass pass;
    u32 node{};
    std::vector<Use> uses;
    std::vector<u32> waits;
    std::vector<Span> spans;
};
using Schedule = std::shared_ptr<const ScheduleData>;
constexpr u32 IndirectBytes = 20;
/// Every use checked (render_core/graph.h), then split into spans of at most `span` packets
Result<Schedule> Compile(Pass pass, const ResourceTable& table, u32 node, std::span<const Node> others, u32 span = 128);

namespace cmd {
struct Wait { u32 node{}; bool operator==(const Wait&) const = default; };
struct Access { Key resource{}; u64 content{}, storage{}, offset{}, bytes{}; Stage stage{}; bool write{}; bool operator==(const Access&) const = default; };
struct Begin { std::array<Key, Colours> colour{}; Key depth{}; u32 width{}, height{}; FrameStamp stamp{}; bool operator==(const Begin&) const = default; };
struct Program { u32 program{}; bool operator==(const Program&) const = default; };
struct Raster { RasterState state; bool operator==(const Raster&) const = default; };
struct Buffers { std::vector<Bound> bound; bool operator==(const Buffers&) const = default; };
struct Images { std::vector<Key> views; std::vector<u32> samplers; bool operator==(const Images&) const = default; };
struct Indices { Key buffer{}; bool operator==(const Indices&) const = default; };
struct Draw { Key instance{}; u32 section{}, first{}, count{}; bool operator==(const Draw&) const = default; };
struct DrawIndirect { Key instance{}; u32 section{}; Key args{}; u64 offset{}; bool operator==(const DrawIndirect&) const = default; };
struct End { bool operator==(const End&) const = default; };
struct Signal { u32 node{}; bool operator==(const Signal&) const = default; };
} // namespace cmd
using Command = std::variant<cmd::Wait, cmd::Access, cmd::Begin, cmd::Program, cmd::Raster, cmd::Buffers, cmd::Images, cmd::Indices, cmd::Draw, cmd::DrawIndirect, cmd::End, cmd::Signal>;
using CommandSink = Sink<Command>;
using Chunk = SpanChunk<Schedule, Command>;
Result<Chunk> RecordSpan(const Schedule& s, u32 span);
/// What is true at commit: a pass made for another world or other targets must not reach the sink
struct Live { u64 load{}; Key depth{}; };
class Unit : public SpanUnit<Schedule, Command> {
public:
    explicit Unit(Schedule s) : SpanUnit(s, s->spans.size()) {}
    std::optional<Refusal> Commit(CommandSink& sink, const Live& live);
};
} // namespace geometry
