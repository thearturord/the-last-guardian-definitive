// SPDX-License-Identifier: GPL-2.0-or-later
#include "geometry_live/facts.h"
#include <algorithm>
#include <cstring>

namespace geometry::live {
namespace {
template <class T>
bool Bits(const T& a, const T& b) {
    static_assert(std::is_trivially_copyable_v<T>);
    return std::memcmp(&a, &b, sizeof a) == 0;
}
bool Same(const SurfaceFact& a, const SurfaceFact& b) {
    const SurfaceRec &x = a.values, &y = b.values;
    return x.code == y.code && x.sub == y.sub && x.flags == y.flags && x.has_set == y.has_set && x.set_stages == y.set_stages && x.constants == y.constants && x.second == y.second && Bits(x.parameters, y.parameters) &&
           a.textures == b.textures && a.more == b.more && a.vertex_textures == b.vertex_textures && a.extra == b.extra && a.set == b.set;
}
/// What every pass knows of a body. The model and the group are keys, set by the caller
InstanceRec Placed(const ObjectFact& o, u64 frame) {
    InstanceRec i;
    i.categories = 1, i.state_low = o.state_low, i.state_high = o.state_high, i.flags = o.flags;
    i.component_present = o.component, i.component_active = o.component_active, i.component_bypass = o.component_bypass, i.skin_bounds_ready = o.skin_ready, i.skin_force_once = o.skin_force;
    i.bounds = {{o.box[0], o.box[1], o.box[2]}, {o.box[4], o.box[5], o.box[6]}}, i.occluder_w = o.box[7], i.bounds_from = Provenance::EngineImport, i.bounds_frame = frame;
    i.instance_group = o.group != 0, i.has_instance_source = o.source, i.material_override = o.material_override, i.detail_lists = o.detail_lists, i.provenance = Provenance::EngineImport;
    return i;
}
bool SamePlaced(const ObjectFact& a, const ObjectFact& b) {
    return a.state_low == b.state_low && a.state_high == b.state_high && a.flags == b.flags && a.component == b.component && a.component_active == b.component_active && a.component_bypass == b.component_bypass &&
           a.skin_ready == b.skin_ready && a.skin_force == b.skin_force && Bits(a.box, b.box) && a.source == b.source && a.material_override == b.material_override && a.detail_lists == b.detail_lists && a.group == b.group;
}
/// ... and what only the geometry passes know of it
bool SameDrawn(const BodyFact& a, const BodyFact& b) {
    return Bits(a.object.world, b.object.world) && Bits(a.previous_world, b.previous_world) && a.object.base_vertex == b.object.base_vertex && a.object.path == b.object.path && a.shade == b.shade && Bits(a.tag, b.tag) && a.mark == b.mark;
}
bool SameSections(const ObjectFact& a, const ObjectFact& b) {
    return a.group == b.group && std::equal(a.sections.begin(), a.sections.end(), b.sections.begin(), b.sections.end(), [](const auto& x, const auto& y) { return x.material == y.material && x.first == y.first && x.triangles == y.triangles; });
}
} // namespace

std::optional<Refusal> MarkSeen(Facts& f, u32& seen) {
    seen = 0;
    const auto eye = Eye::Of(f.camera);
    if (!eye) return Refusal{code::NoCamera, {}, "no usable view"};
    for (BodyFact& b : f.bodies) {
        const char* why = nullptr;
        const Verdict v = eye->Judge(Placed(b.object, f.frame), why);
        if (v == Verdict::Count) return Refusal{Code::InvalidRecord, {}, why};
        b.object.detailed = v == Verdict::Selected, seen += b.object.detailed;
    }
    return std::nullopt;
}

std::optional<Refusal> Mirror::Sync(const Facts& f, const Catalogue& programs, u32 width, u32 height) {
    edits_ = {};
    if (f.list_owner && *f.list_owner > 1) return Refusal{Code::UnprovenFeature, {}, "a view whose batches are not split by surface"};
    // names are only ever added while the scene lives (what nobody reads any more costs a record): it starts again before that grows large
    if (scene_ != nullptr && (names_.Buffers() > 16384 || names_.Images() > 8192 || surfaces_.size() > 8192 || clusters_.size() > 4096)) scene_.reset(), edits_.resets = 1;
    if (scene_ == nullptr) scene_ = std::make_unique<Scene>(), bodies_.clear(), order_.clear(), surfaces_.clear(), clusters_.clear(), names_ = {}, next_rank_ = 1;
    scene_->frame = {}; // (the last frame's pages are written in place once nobody else holds them)
    const auto bad = Edit(f, programs, width, height, {1, f.frame, f.frame});
    if (bad) scene_.reset(); // (nothing half edited survives)
    return bad;
}
std::optional<Refusal> Mirror::Edit(const Facts& f, const Catalogue& programs, u32 width, u32 height, FrameStamp stamp) {
    Scene& out = *scene_;
    out.table.Restamp(stamp);
    Editor edit{out.store, Provenance::EngineImport};
    bool fresh = false;
    const auto buffer = [&](const BufferFact& b) {
        const Key k = names_.Buffer(edit, out.table, b.address, b.bytes, fresh);
        if (fresh) out.buffers[k] = b, ++edits_.resources;
        return k;
    };
    const auto image = [&](u64 view) {
        const Key k = names_.Image(edit, out.table, view, fresh);
        if (fresh) out.textures[k] = view, ++edits_.resources;
        return k;
    };
    if (!out.targets.depth.valid()) {
        for (Key& k : out.targets.colour) k = names_.Target(edit, out.table);
        out.targets.depth = names_.Target(edit, out.table);
    }
    out.targets.width = width, out.targets.height = height;

    for (const auto& [id, s] : f.surfaces) {
        Surface& e = surfaces_[id];
        if (e.key.valid() && Same(e.fact, s)) continue;
        SurfaceRec r = s.values;
        std::transform(s.textures.begin(), s.textures.end(), r.textures.begin(), image), std::transform(s.more.begin(), s.more.end(), r.more.begin(), image), std::transform(s.set.begin(), s.set.end(), r.set.begin(), image);
        for (const u64 v : s.vertex_textures) r.vertex_textures.push_back(image(v));
        for (const u64 v : s.extra) r.extra.push_back(image(v));
        edit.Put(e.key, std::move(r));
        e.fact = s, out.surfaces[e.key] = id, ++edits_.surfaces;
    }
    // a ring is a resource of its own: where it lies is this frame's fact
    const auto ring = [&](Key& k, const BufferFact& now, const BufferFact& then) {
        if (now.address == 0 || now.bytes == 0) return Key{};
        if (k.valid() && now == then) return k;
        u64 storage = 1;
        if (!k.valid()) k = edit.Make(ResourceRec{now.bytes, {}});
        else if (const ResourceState* s = out.table.Find(k); s != nullptr) storage = s->storage + 1;
        out.table.Set({k, 1, storage, std::make_shared<const Backing>(Backing{ResourceNames::Memory, now.address, now.bytes, storage}), Readiness::Ready, 0, false, Provenance::EngineImport});
        out.buffers[k] = now, ++edits_.resources;
        return k;
    };
    for (const auto& [id, c] : f.clusters) {
        Cluster& e = clusters_[id];
        if (e.key.valid() && e.fact == c) continue;
        ClusterRec r;
        r.instances = c.instances, r.kept = buffer(c.kept), r.args = buffer(c.args), r.args_step = 9 * 0x18, r.parameters = c.parameters;
        r.records = ring(e.ring.records, c.records, e.fact.records), r.previous_records = ring(e.ring.previous, c.previous_records, e.fact.previous_records);
        for (const BufferFact& v : c.views) r.views.push_back(buffer(v));
        edit.Put(e.key, std::move(r));
        e.fact = c, ++edits_.clusters;
    }
    order_.resize(f.bodies.size());
    for (std::size_t n = 0; n < f.bodies.size(); ++n) {
        const BodyFact& b = f.bodies[n];
        const ObjectFact& o = b.object;
        Body* known = order_[n];
        if (known == nullptr || known->fact.object.id != o.id) known = order_[n] = &bodies_[o.id];
        Body& e = *known;
        if (e.seen == f.frame) return Refusal{Code::InvalidRecord, e.key, "a body twice in the list"};
        e.seen = f.frame;
        const bool first = !e.key.valid(), was_drawn = e.fact.object.detailed && !first;
        if (first) e.rank = next_rank_++;
        bool moved = first || !SamePlaced(e.fact.object, o) || was_drawn != o.detailed;
        if (o.detailed) {
            const auto it = f.models.find(o.model);
            const bool has = it != f.models.end() && it->second.render_data;
            if (!e.model.valid() || (e.edition != ~0ull && e.edition != programs.edition) || has != e.has_model || !SameSections(e.fact.object, o) || e.fact.programs != b.programs || (has && !(e.made_of == it->second))) {
                ModelRec m;
                if (has) {
                    const ModelFact& x = it->second;
                    m.vertices = buffer(x.vertices), m.indices = buffer(x.indices);
                    std::transform(x.streams.begin(), x.streams.end(), m.streams.begin(), buffer);
                    e.made_of = x;
                }
                e.edition = ~0ull;
                m.sections.reserve(o.sections.size());
                for (std::size_t i = 0; i < o.sections.size(); ++i) {
                    const auto& s = o.sections[i];
                    const auto surface = s.material != 0 ? surfaces_.find(s.material) : surfaces_.end();
                    const SectionExtra p = i < b.programs.size() ? b.programs[i] : SectionExtra{};
                    m.sections.push_back({s.first, s.triangles * 3, surface != surfaces_.end() ? surface->second.key : Key{}, programs.number(p.colour, o.group != 0, true), programs.number(p.depth, o.group != 0, false)});
                    if (m.sections.back().colour == NoProgram || m.sections.back().depth == NoProgram) e.edition = programs.edition; // (asked for again when there are more)
                }
                edit.Put(e.model, std::move(m)), e.has_model = has, ++edits_.models;
            }
            const auto pose = b.previous_pose != 0 ? f.models.find(b.previous_pose) : f.models.end();
            const Key previous_pose = pose != f.models.end() ? buffer(pose->second.vertices) : Key{};
            moved = moved || !SameDrawn(e.fact, b) || !(previous_pose == e.previous_pose);
            e.previous_pose = previous_pose;
        }
        if (!moved) {
            if (o.detailed) e.fact = b;
            continue;
        }
        BodyRec r;
        r.placed = Placed(o, f.frame), r.rank = e.rank;
        if (o.detailed) { // (without its details it has no model: it must not be drawn with an older frame's)
            r.placed.mesh = e.model;
            if (o.group != 0) if (const auto it = clusters_.find(o.group); it != clusters_.end()) r.placed.group = it->second.key;
            r.world = o.world, r.previous_world = b.previous_world, r.placement = o.base_vertex, r.shade = o.path == 1 ? b.shade : 0, r.tag = b.tag, r.marked = b.mark == 2 || b.mark == 3, r.special = o.source;
            r.previous_pose = e.previous_pose;
            e.fact = b;
        } else { // (what its model was made from stays known)
            auto sections = std::move(e.fact.object.sections);
            e.fact.object = o, e.fact.object.sections = std::move(sections);
        }
        edit.Put(e.key, std::move(r)), ++edits_.bodies;
        if (first) out.bodies[e.key] = o.id;
    }
    if (bodies_.size() != f.bodies.size()) { // the list is complete: what is not in it any more is gone
        for (auto it = bodies_.begin(); it != bodies_.end();) {
            Body& e = it->second;
            if (e.seen == f.frame) { ++it; continue; }
            out.bodies.erase(e.key), edit.template Drop<BodyRec>(e.key);
            if (e.model.valid()) edit.template Drop<ModelRec>(e.model);
            it = bodies_.erase(it), ++edits_.removed;
        }
    }
    if (edit.Bad()) return edit.Bad();
    auto sealed = out.store.Seal(stamp);
    if (!ok(sealed)) return std::get<Refusal>(sealed);
    out.frame = std::move(std::get<SceneFrame>(sealed));
    return std::nullopt;
}
const Mirror::Ring* Mirror::RingOf(u64 cluster) const {
    const auto it = clusters_.find(cluster);
    return it != clusters_.end() ? &it->second.ring : nullptr;
}
std::optional<Refusal> Import(const Facts& f, const Catalogue& programs, u32 width, u32 height, Scene& out) {
    Mirror once;
    if (const auto bad = once.Sync(f, programs, width, height)) return bad;
    out = std::move(once.Get());
    return std::nullopt;
}
} // namespace geometry::live
