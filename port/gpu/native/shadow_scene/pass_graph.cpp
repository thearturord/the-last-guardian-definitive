// SPDX-License-Identifier: GPL-2.0-or-later
#include "shadow_scene/pass_graph.h"
#include <algorithm>
#include <array>
#include <map>
#include <set>

namespace shadow {
namespace {
bool Overlap(u64 a, u64 an, u64 b, u64 bn) {
    return a < b + bn && b < a + an;
}
} // namespace

Result<Schedule> Compile(Pass pass, const ResourceTable& table, const CompileOptions& opt) {
    if (table.Stamp() != pass.stamp) return Refusal{Code::Stale, {}, "resource facts of another frame"};
    if (opt.node == 0 || opt.packets_per_span == 0) return Refusal{Code::InvalidRecord, {}, "graph node or span size"};
    auto out = std::make_shared<ScheduleData>();
    out->uses.reserve(1 + 4 * pass.packets.size());
    std::set<u32> waits;
    // one state check per resource use: this frame's version, a lease on the current storage, a known writer, the range inside the lease
    std::array<std::pair<Key, Stage>, 256> whole{}; // (whole-buffer uses repeat from packet to packet: checked and noted once while they stay in this small table)
    const auto use = [&](const Key& k, Stage stage, u64 offset, u64 bytes, bool image) -> std::optional<Refusal> {
        if (!k.valid() || k.kind != Kind::Resource) return Refusal{Code::MissingProducer, k, "unnamed resource"};
        if (k.epoch != pass.stamp.load) return Refusal{Code::WrongEpoch, k, {}};
        const ResourceState* r = table.Find(k);
        if (r == nullptr || r->provenance == Provenance::Unknown || r->content == 0) return Refusal{Code::MissingProducer, k, "no producer published this resource"};
        if (r->image != image) return Refusal{Code::InvalidRecord, k, "image / buffer mismatch"};
        if (r->lease == nullptr || r->lease->storage != r->storage) return Refusal{Code::StorageRenamedWithoutLease, k, "its storage was replaced and the lease is of the old one"};
        if (r->ready == Readiness::Pending) {
            if (r->writer == 0) return Refusal{Code::PendingWriter, k, "being written outside the graph"};
            if (r->writer == opt.node) return Refusal{Code::Cycle, k, "the pass would wait for itself"};
            if (std::none_of(opt.others.begin(), opt.others.end(), [&](const Node& n) { return n.id == r->writer; })) return Refusal{Code::MissingWriter, k, "its writer is not in the graph"};
            waits.insert(r->writer);
        }
        if (image) offset = 0, bytes = r->lease->bytes;
        if (bytes == 0 || offset > r->lease->bytes || bytes > r->lease->bytes - offset) return Refusal{Code::RangeOutOfLease, k, "range outside the leased storage"};
        out->uses.push_back({k, r->content, r->storage, offset, bytes, stage, stage == Stage::DepthTarget, r->lease});
        return std::nullopt;
    };
    if (auto bad = use(pass.target.atlas, Stage::DepthTarget, 0, 0, true)) return *bad;
    for (const Packet& p : pass.packets) {
        if (auto bad = use(p.index_buffer, Stage::Index, u64{p.first_index} * p.index_bytes, u64{p.index_count} * p.index_bytes, false)) return *bad;
        // (which vertices the indices name is not known here: the whole buffer)
        for (const Key& k : {p.vertex_buffer, p.uv1_buffer, p.packed_ids, p.packed_matrices, p.blend_weights, p.cell_ids, p.cell_table}) { // (whole buffers, as the vertices)
            if (!k.valid() && !(k == p.vertex_buffer)) continue;
            auto& seen = whole[k.index % whole.size()];
            if (k.valid() && seen == std::pair{k, Stage::Vertex}) continue;
            const ResourceState* r = table.Find(k);
            if (auto bad = use(k, Stage::Vertex, 0, r != nullptr && r->lease != nullptr ? r->lease->bytes : 0, false)) return *bad;
            seen = {k, Stage::Vertex};
        }
        if (p.source != DrawSource::Single) {
            if (auto bad = use(p.records, Stage::Vertex, 0, u64{p.instances} * GroupRec::RecordBytes, false)) return *bad;
        }
        if (p.source == DrawSource::ProducerList) {
            if (auto bad = use(p.list, Stage::Vertex, 0, u64{p.instances} * 4, false)) return *bad;
            if (auto bad = use(p.args, Stage::Indirect, p.args_offset, 20, false)) return *bad;
        }
        if (p.alpha_texture.valid()) {
            auto& seen = whole[p.alpha_texture.index % whole.size()];
            if (seen == std::pair{p.alpha_texture, Stage::Pixel}) continue;
            if (auto bad = use(p.alpha_texture, Stage::Pixel, 0, 0, true)) return *bad;
            seen = {p.alpha_texture, Stage::Pixel};
        }
    }
    // aliasing: nothing else may share the storage the pass clears and writes (a sibling slot, or a buffer it reads)
    const Use& target = out->uses.front();
    for (const ResourceState& r : table.All()) {
        const Key& k = r.resource;
        if (k == target.resource || r.lease == nullptr || r.lease->allocation != target.hold->allocation) continue;
        if (Overlap(r.lease->base, r.lease->bytes, target.hold->base, target.hold->bytes)) {
            return Refusal{r.image ? Code::AtlasOverlap : Code::AliasConflict, k, "shares the storage this pass clears"};
        }
    }
    // cycles and missing nodes anywhere behind the waits (a loop among the others would block this pass for ever too)
    enum class Mark : u8 { Open, Done };
    std::map<u32, Mark> marks;
    std::optional<Refusal> bad_graph;
    const auto visit = [&](const auto& self, u32 id) -> void {
        if (bad_graph) return;
        const auto mark = marks.find(id);
        if (id == opt.node || (mark != marks.end() && mark->second == Mark::Open)) {
            bad_graph = Refusal{Code::Cycle, {}, id == opt.node ? "a producer waits for this pass" : "a loop among the producers"};
            return;
        }
        if (mark != marks.end()) return;
        const auto node = std::find_if(opt.others.begin(), opt.others.end(), [&](const Node& n) { return n.id == id; });
        if (node == opt.others.end()) {
            bad_graph = Refusal{Code::MissingWriter, {}, "a producer waits for a pass that is not in the graph"};
            return;
        }
        marks[id] = Mark::Open;
        for (const u32 next : node->after) self(self, next);
        marks[id] = Mark::Done;
    };
    for (const u32 id : waits) visit(visit, id);
    if (bad_graph) return *bad_graph;
    // merge: the same resource and stage, ranges that touch
    std::sort(out->uses.begin(), out->uses.end(), [](const Use& a, const Use& b) {
        if (!(a.resource == b.resource)) return a.resource < b.resource;
        if (a.stage != b.stage) return a.stage < b.stage;
        return a.offset < b.offset;
    });
    std::vector<Use> merged;
    merged.reserve(out->uses.size());
    for (Use& u : out->uses) {
        if (!merged.empty() && merged.back().resource == u.resource && merged.back().stage == u.stage && u.offset <= merged.back().offset + merged.back().bytes) {
            merged.back().bytes = std::max(merged.back().bytes, u.offset + u.bytes - merged.back().offset);
        } else {
            merged.push_back(std::move(u));
        }
    }
    out->uses = std::move(merged);
    out->waits.assign(waits.begin(), waits.end());
    const u32 n = static_cast<u32>(pass.packets.size());
    for (u32 at = 0; at < n || at == 0; at += opt.packets_per_span) {
        out->spans.push_back({at, std::min(opt.packets_per_span, n - at)});
        if (n - at <= opt.packets_per_span) break; // (no wrap near the top of the range)
    }
    out->node = opt.node;
    out->pass = std::move(pass);
    return Schedule{std::move(out)};
}
} // namespace shadow
