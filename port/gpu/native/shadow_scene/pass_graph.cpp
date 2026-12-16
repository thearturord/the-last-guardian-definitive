// SPDX-License-Identifier: GPL-2.0-or-later
#include "shadow_scene/pass_graph.h"
#include <algorithm>

namespace shadow {
Result<Schedule> Compile(Pass pass, const ResourceTable& table, const CompileOptions& opt) {
    if (table.Stamp() != pass.stamp) return Refusal{Code::Stale, {}, "resource facts of another frame"};
    if (opt.node == 0 || opt.packets_per_span == 0) return Refusal{Code::InvalidRecord, {}, "graph node or span size"};
    UseCollector uses{table, opt.node, opt.others, 1 + 4 * pass.packets.size()};
    if (auto bad = uses.Image(pass.target.atlas, Stage::DepthTarget, true)) return *bad;
    for (const Packet& p : pass.packets) {
        if (auto bad = uses.Buffer(p.index_buffer, Stage::Index, u64{p.first_index} * p.index_bytes, u64{p.index_count} * p.index_bytes)) return *bad;
        // (which vertices the indices name is not known here: the whole buffer)
        if (auto bad = uses.WholeBuffer(p.vertex_buffer, Stage::Vertex)) return *bad;
        for (const Key& k : {p.uv1_buffer, p.packed_ids, p.packed_matrices, p.blend_weights, p.cell_ids, p.cell_table}) {
            if (!k.valid()) continue;
            if (auto bad = uses.WholeBuffer(k, Stage::Vertex)) return *bad;
        }
        if (p.source != DrawSource::Single) {
            if (auto bad = uses.Buffer(p.records, Stage::Vertex, 0, u64{p.instances} * GroupRec::RecordBytes)) return *bad;
        }
        if (p.source == DrawSource::ProducerList) {
            if (auto bad = uses.Buffer(p.list, Stage::Vertex, 0, u64{p.instances} * 4)) return *bad;
            if (auto bad = uses.Buffer(p.args, Stage::Indirect, p.args_offset, 20)) return *bad;
        }
        if (p.alpha_texture.valid()) {
            if (auto bad = uses.Image(p.alpha_texture, Stage::Pixel)) return *bad;
        }
    }
    auto found = uses.Finish();
    if (!ok(found)) return std::get<Refusal>(std::move(found));
    auto out = std::make_shared<ScheduleData>();
    static_cast<Dependencies&>(*out) = std::get<Dependencies>(std::move(found));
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
