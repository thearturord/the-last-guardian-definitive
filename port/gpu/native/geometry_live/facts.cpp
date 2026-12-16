// SPDX-License-Identifier: GPL-2.0-or-later
#include "geometry_live/facts.h"
#include <algorithm>

namespace geometry::live {
std::optional<Refusal> Import(const Facts& f, const Catalogue& number, u32 width, u32 height, Scene& out) {
    if (f.list_owner && *f.list_owner > 1) return Refusal{Code::UnprovenFeature, {}, "a view whose batches are not split by surface"};
    const FrameStamp stamp{1, f.frame, f.frame};
    out.table.Restamp(stamp);
    std::optional<Refusal> bad;
    const auto make = [&](auto record) {
        record.provenance = Provenance::EngineImport;
        auto k = out.store.Create(std::move(record));
        if (ok(k)) return std::get<Key>(k);
        if (!bad) bad = std::get<Refusal>(k);
        return Key{};
    };
    u64 allocations = 3;
    const auto publish = [&](u64 allocation, u64 base, u64 bytes, bool image) {
        const Key k = make(ResourceRec{bytes, {}});
        out.table.Set({k, 1, 1, std::make_shared<const Backing>(Backing{allocation, base, bytes, 1}), Readiness::Ready, 0, image, Provenance::EngineImport});
        return k;
    };
    std::map<std::pair<u64, u64>, Key> ranges;
    const auto buffer = [&](const BufferFact& b) {
        if (b.address == 0 || b.bytes == 0) return Key{};
        auto& k = ranges[{b.address, b.bytes}];
        if (!k.valid()) k = publish(2, b.address, b.bytes, false), out.buffers[k] = b; // (the game's memory is one allocation)
        return k;
    };
    std::map<u64, Key> views;
    const auto image = [&](u64 view) {
        if (view == 0) return Key{};
        auto& k = views[view];
        if (!k.valid()) k = publish(allocations++, 0, 1, true), out.textures[k] = view;
        return k;
    };
    for (Key& k : out.targets.colour) k = publish(allocations++, 0, 1, true);
    out.targets.depth = publish(allocations++, 0, 1, true), out.targets.width = width, out.targets.height = height;

    std::map<u64, Key> surfaces, clusters;
    for (const auto& [id, s] : f.surfaces) {
        SurfaceRec r = s.values;
        std::transform(s.textures.begin(), s.textures.end(), r.textures.begin(), image), std::transform(s.more.begin(), s.more.end(), r.more.begin(), image), std::transform(s.set.begin(), s.set.end(), r.set.begin(), image);
        for (const u64 v : s.vertex_textures) r.vertex_textures.push_back(image(v));
        for (const u64 v : s.extra) r.extra.push_back(image(v));
        out.surfaces[surfaces[id] = make(std::move(r))] = id;
    }
    for (const auto& [id, c] : f.clusters) {
        ClusterRec r;
        r.instances = c.instances, r.kept = buffer(c.kept), r.records = buffer(c.records), r.previous_records = buffer(c.previous_records), r.args = buffer(c.args), r.args_step = 9 * 0x18, r.parameters = c.parameters;
        for (const BufferFact& v : c.views) r.views.push_back(buffer(v));
        clusters[id] = make(std::move(r));
    }
    for (const BodyFact& b : f.bodies) {
        const ObjectFact& o = b.object;
        ModelRec m;
        if (const auto it = f.models.find(o.model); it != f.models.end() && it->second.render_data) {
            const ModelFact& x = it->second;
            m.vertices = buffer(x.vertices), m.indices = buffer(x.indices);
            std::transform(x.streams.begin(), x.streams.end(), m.streams.begin(), buffer);
        }
        for (std::size_t i = 0; i < o.sections.size(); ++i) {
            const auto& s = o.sections[i];
            const SectionExtra& p = b.programs[i];
            m.sections.push_back({s.first, s.triangles * 3, s.material != 0 ? surfaces.at(s.material) : Key{}, number(p.colour, o.group != 0, true), number(p.depth, o.group != 0, false)});
        }
        BodyRec r;
        InstanceRec& i = r.placed;
        i.mesh = make(std::move(m)), i.categories = 1, i.state_low = o.state_low, i.state_high = o.state_high, i.flags = o.flags;
        i.component_present = o.component, i.component_active = o.component_active, i.component_bypass = o.component_bypass, i.skin_bounds_ready = o.skin_ready, i.skin_force_once = o.skin_force;
        i.bounds = {{o.box[0], o.box[1], o.box[2]}, {o.box[4], o.box[5], o.box[6]}}, i.occluder_w = o.box[7], i.bounds_from = Provenance::EngineImport, i.bounds_frame = f.frame;
        i.instance_group = o.group != 0, i.has_instance_source = o.source, i.material_override = o.material_override, i.detail_lists = o.detail_lists, i.provenance = Provenance::EngineImport;
        if (o.group != 0) if (const auto it = clusters.find(o.group); it != clusters.end()) i.group = it->second;
        r.world = o.world, r.previous_world = b.previous_world, r.placement = o.base_vertex, r.shade = o.path == 1 ? b.shade : 0, r.tag = b.tag, r.marked = b.mark == 2 || b.mark == 3, r.special = o.source;
        if (const auto it = f.models.find(b.previous_pose); it != f.models.end()) r.previous_pose = buffer(it->second.vertices);
        out.bodies[make(std::move(r))] = o.id;
    }
    if (bad) return bad;
    auto sealed = out.store.Seal(stamp);
    if (!ok(sealed)) return std::get<Refusal>(sealed);
    out.frame = std::move(std::get<SceneFrame>(sealed));
    return std::nullopt;
}
} // namespace geometry::live
