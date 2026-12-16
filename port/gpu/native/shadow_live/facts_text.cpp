// SPDX-License-Identifier: GPL-2.0-or-later
#include "shadow_live/facts_text.h"
#include <bit>
#include <charconv>
#include <string_view>

namespace shadow::live {
namespace {
struct Out {
    std::string s;
    Out& W(std::string_view w) {
        s += w;
        return *this;
    }
    Out& H(u64 v) {
        char b[17];
        const auto r = std::to_chars(b, b + sizeof b, v, 16);
        s += ' ', s.append(b, r.ptr);
        return *this;
    }
    Out& F(float f) { return H(std::bit_cast<u32>(f)); }
    template <class T>
    Out& Fs(const T& list) {
        for (const float f : list) F(f);
        return *this;
    }
    Out& B(const BufferFact& b) { return H(b.address).H(b.bytes).H(b.stride); }
    void End() { s += '\n'; }
};
} // namespace
std::string FactsText(const ViewFacts& v) {
    Out o;
    o.s.reserve(1 << 20);
    o.W("view").H(v.slot).H(v.pass).H(v.cached).Fs(v.eye).Fs(v.clip_from_world).H(v.list_owner ? static_cast<u32>(*v.list_owner) : ~0ull).H(v.view_bits ? *v.view_bits : ~0ull).F(v.second_reference).H(v.sampler).End();
    if (v.camera) o.W("camera").Fs(v.camera->view).Fs(v.camera->projection).Fs(v.camera->eye).Fs(v.camera->view_projection).End();
    for (const OccluderVolume& x : v.occluders) {
        o.W("occluder");
        for (const Plane& p : x.planes) o.Fs(p.n).F(p.d);
        for (const auto& hole : x.openings) {
            o.W(" opening");
            for (const Plane& p : hole) o.Fs(p.n).F(p.d);
        }
        o.End();
    }
    for (const ObjectFact& x : v.objects) {
        o.W("object").H(x.id).H(x.state_low).H(x.state_high).H(x.flags).H(x.path).H(u32{x.component} | u32{x.component_active} << 1 | u32{x.component_bypass} << 2 | u32{x.skin_ready} << 3 | u32{x.skin_force} << 4 |
                                                                                 u32{x.source} << 5 | u32{x.material_override} << 6 | u32{x.detail_lists} << 7 | u32{x.may_skip} << 8 | u32{x.detailed} << 9);
        o.Fs(x.box).Fs(x.world).H(x.base_vertex).H(x.model).H(x.group).H(x.section_list).H(x.section_count);
        for (const SectionFact& s : x.sections) o.W(" |").H(s.id).H(s.material).H(s.first).H(s.triangles);
        o.End();
    }
    for (const auto& [id, m] : v.models) {
        o.W("model").H(id).H(u32{m.render_data} | u32{m.streams_known} << 1).B(m.vertices).B(m.indices);
        for (const BufferFact& b : m.streams) o.B(b);
        o.End();
    }
    for (const auto& [id, m] : v.materials) {
        o.W("material").H(id).H(m.surface_code).H(m.surface_sub).H(m.flags).H(m.word_d0).H(m.own_word).H(m.constants_from).H(m.texture).H(m.own_vertex_program);
        if (m.columns) o.W(" columns").F(*m.columns);
        if (m.constants) o.W(" constants").Fs(*m.constants);
        o.End();
    }
    for (const auto& [id, g] : v.groups) o.W("group").H(id).H(g.instances).H(static_cast<u32>(g.cull)).B(g.records).B(g.list).B(g.args).End();
    return o.s;
}
std::string CommandsText(std::span<const Command> unit) {
    std::string s;
    for (const Command& c : unit) s += ToText(c), s += '\n';
    return s;
}
FirstDifference CompareTexts(const std::string& a, const std::string& b) {
    if (a == b) return {};
    std::size_t line = 1, start = 0;
    for (std::size_t i = 0; i < std::min(a.size(), b.size()) && a[i] == b[i]; ++i) if (a[i] == '\n') ++line, start = i + 1;
    const auto at = [&](const std::string& t) { return start < t.size() ? t.substr(start, t.find('\n', start) - start) : std::string{"(ends here)"}; };
    return {line, at(a), at(b), false};
}
} // namespace shadow::live
