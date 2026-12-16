// SPDX-License-Identifier: GPL-2.0-or-later
#include "shadow_live/facts.h"
#include <algorithm>
#include <cstring>

namespace shadow::live {
BufferFact DecodeBuffer(const std::array<u32, 4>& v) {
    const u32 stride = (v[1] >> 16) & 0x3fffu;
    return {u64{v[0]} | u64{v[1] & 0xfffu} << 32, u64{v[2]} * (stride != 0 ? stride : 1u), stride};
}
DepthState MeasuredDepthState() {
    DepthState d;
    d.compare = CompareOp::LessEqual, d.front = FrontFace::Clockwise, d.provenance = Provenance::EngineImport;
    d.raster = {RasterState{CullMode::Back, 0, 0}, RasterState{CullMode::None, 0, 0}}; // (0: one-sided, 1: material flags 0x2e)
    return d;
}

namespace {
/// Material constants: + 0x10 scale xy, + 0x18 offset xy, + 0x34 the alpha reference (the cell program's number of columns is a parameter of the material)
MaterialRec Convert(const MaterialFact& m, const ViewFacts& v, Key texture) {
    constexpr float unknown = std::numeric_limits<float>::quiet_NaN();
    const auto c = [&](u32 byte) { return m.constants ? (*m.constants)[byte / 4] : unknown; };
    MaterialRec r;
    r.surface_code = m.surface_code, r.surface_sub = m.surface_sub, r.flags = m.flags, r.provenance = Provenance::EngineImport;
    const bool own = m.Own(), tested = (m.flags & 1) != 0;
    r.alpha = own || tested ? AlphaMode::Cutout : AlphaMode::Opaque;
    r.alpha_texture = texture;
    AlphaTest& a = r.alpha_test;
    a.sampler = v.sampler;
    a.uv_transform = {c(0x10), c(0x14), c(0x18), c(0x1c)};
    if (!own) {
        r.program = VertexProgram::SharedDepth;
        a.reference = c(0x34);
        a.uv = (m.word_d0 & 1) != 0 ? UvSet::Second : UvSet::First;
        return r;
    }
    // an own program: the view's reference always, the material's with flag 1, that one dithered with flag 0x10
    a.floor = v.second_reference, a.reference = tested ? c(0x34) : 0.f, a.dither = tested && (m.flags & 0x10) != 0;
    switch (m.own_vertex_program) {
    case 0: r.program = VertexProgram::Unknown; break;
    case program::OwnC: r.program = VertexProgram::SharedDepth; break;
    case program::OwnA:
    case program::OwnB: r.program = VertexProgram::SharedDepth, a.uv_transform = {1, 1, 0, 0}; break;
    case program::OwnCells: {
        const float n = m.columns.value_or(unknown);
        // (a count that is no whole number of columns is a misread or an unknown use: refused as missing)
        const bool whole = Finite(n) && n >= 1.f && n <= 4096.f && n == std::floor(n);
        r.program = VertexProgram::SharedDepth, a.cells = whole ? static_cast<u32>(n) : 1;
        a.uv_transform = {whole ? 1.f : unknown, 1, 0, 0};
        break;
    }
    default: r.program = VertexProgram::Custom; break;
    }
    return r;
}
} // namespace

namespace {
template <class T>
bool Bits(const T& a, const T& b) {
    static_assert(std::is_trivially_copyable_v<T>);
    return std::memcmp(&a, &b, sizeof a) == 0;
}
bool Same(const BufferFact& a, const BufferFact& b) {
    return a == b;
}
bool Same(const ModelFact& a, const ModelFact& b) {
    return a.render_data == b.render_data && a.streams_known == b.streams_known && Same(a.vertices, b.vertices) && Same(a.indices, b.indices) && a.streams == b.streams;
}
bool SameBits(const std::optional<float>& a, const std::optional<float>& b) {
    return a.has_value() == b.has_value() && (!a || Bits(*a, *b));
}
bool Same(const MaterialFact& a, const MaterialFact& b, bool program = true) {
    return a.surface_code == b.surface_code && a.surface_sub == b.surface_sub && a.flags == b.flags && a.word_d0 == b.word_d0 && a.own_word == b.own_word && a.texture == b.texture &&
           (!program || a.own_vertex_program == b.own_vertex_program) && SameBits(a.columns, b.columns) && a.constants.has_value() == b.constants.has_value() && (!a.constants || Bits(*a.constants, *b.constants));
}
/// What an instance record is made of
bool SameInstance(const ObjectFact& a, const ObjectFact& b) {
    return Bits(a.world, b.world) && Bits(a.box, b.box) && a.state_low == b.state_low && a.state_high == b.state_high && a.flags == b.flags && a.component == b.component &&
           a.component_active == b.component_active && a.component_bypass == b.component_bypass && a.skin_ready == b.skin_ready && a.skin_force == b.skin_force && a.source == b.source &&
           a.material_override == b.material_override && a.detail_lists == b.detail_lists && a.group == b.group;
}
/// ... and, with its model, a mesh record
bool SameMesh(const ObjectFact& a, const ObjectFact& b) {
    return a.path == b.path && a.base_vertex == b.base_vertex && a.model == b.model &&
           std::equal(a.sections.begin(), a.sections.end(), b.sections.begin(), b.sections.end(), [](const SectionFact& x, const SectionFact& y) { return x.material == y.material && x.first == y.first && x.triangles == y.triangles; });
}
} // namespace

std::optional<Refusal> Mirror::Sync(const ViewFacts& v) {
    edits_ = {};
    // names are only ever added while the scene lives (a buffer or texture nobody reads any more costs a record): it starts again before that grows large
    if (scene_ != nullptr && (ranges_.size() > 16384 || textures_.size() > 8192 || materials_.size() > 8192 || groups_.size() > 4096)) scene_.reset(), edits_.resets = 1;
    const FrameStamp stamp{1, v.frame, v.frame};
    if (scene_ == nullptr) {
        scene_ = std::make_unique<shadow::live::Scene>();
        objects_.clear(), order_.clear(), materials_.clear(), groups_.clear(), textures_.clear(), ranges_.clear();
    }
    scene_->snap = {}; // (the last frame's pages are written in place once nobody else holds them)
    const auto bad = Edit(v, stamp);
    if (bad) scene_.reset(); // (nothing half edited survives)
    return bad;
}
std::optional<Refusal> Mirror::Edit(const ViewFacts& v, FrameStamp stamp) {
    shadow::live::Scene& out = *scene_;
    out.table.Restamp(stamp);
    std::optional<Refusal> bad;
    const auto make = [&](auto record) {
        auto k = out.store.Create(std::move(record));
        if (ok(k)) return std::get<Key>(k);
        if (!bad) bad = std::get<Refusal>(k);
        return Key{};
    };
    const auto put = [&](Key& k, auto record) { // created once, edited after
        if (!k.valid()) k = make(std::move(record));
        else if (auto no = out.store.Update(k, std::move(record)); no && !bad) bad = *no;
    };
    const auto publish = [&](Key k, u64 allocation, u64 base, u64 bytes, bool image) {
        ++edits_.resources;
        out.table.Set({k, 1, 1, std::make_shared<const Backing>(Backing{allocation, base, bytes, 1}), Readiness::Ready, 0, image, Provenance::EngineImport});
    };
    // one resource per distinct range; the game's memory is one allocation
    const auto buffer = [&](const BufferFact& b) {
        if (b.address == 0 || b.bytes == 0) return Key{};
        const auto [it, fresh] = ranges_.try_emplace({b.address, b.bytes});
        if (fresh) {
            it->second = make(ResourceRec{b.bytes, Provenance::EngineImport});
            publish(it->second, 2, b.address, b.bytes, false), out.buffers[it->second] = b;
        }
        return it->second;
    };
    const auto texture = [&](u64 view) {
        if (view == 0) return Key{};
        const auto [it, fresh] = textures_.try_emplace(view);
        if (fresh) {
            it->second = make(ResourceRec{1, Provenance::EngineImport});
            publish(it->second, next_image_++, 0, 1, true), out.textures[it->second] = view;
        }
        return it->second;
    };
    for (const auto& [id, m] : v.materials) {
        Material& e = materials_[id];
        if (e.key.valid() && Same(e.fact, m) && (!m.Own() || Bits(e.second_reference, v.second_reference)) && e.sampler == v.sampler) continue;
        put(e.key, Convert(m, v, texture(m.texture)));
        e.fact = m, e.second_reference = v.second_reference, e.sampler = v.sampler, out.materials[e.key] = id, ++edits_.materials;
    }
    for (const auto& [id, g] : v.groups) {
        GroupRec r;
        r.instances = g.instances, r.records = buffer(g.records), r.list = buffer(g.list), r.args = buffer(g.args);
        r.rule = g.cull == 0 ? GroupRule::Sphere : g.cull == 53 ? GroupRule::SphereFacing : GroupRule::Unknown;
        r.shape = g.cull == 0 ? GroupShape::Blend : g.cull == 53 ? GroupShape::Rigid : GroupShape::Unknown; // (measured together; the comparison checks the program)
        r.list_frame = v.frame, r.pass = v.pass, r.provenance = Provenance::EngineImport;
        put(groups_[id], r), ++edits_.groups; // (its list is this frame's: always edited)
    }
    order_.resize(v.objects.size());
    if (out.objects.size() != v.objects.size()) out.objects.clear();
    for (std::size_t i = 0; i < v.objects.size(); ++i) {
        const ObjectFact& o = v.objects[i];
        if (i + 6 < order_.size() && order_[i + 6] != nullptr) { // (a thousand records of which a few changed: the time goes into fetching them)
            const auto* at = reinterpret_cast<const char*>(order_[i + 6]);
            for (std::size_t line = 0; line < 5; ++line) __builtin_prefetch(at + 64 * line);
        }
        Object* known = order_[i];
        if (known == nullptr || known->fact.id != o.id) known = order_[i] = &objects_[o.id];
        Object& e = *known;
        if (e.seen == v.frame) return Refusal{Code::InvalidRecord, e.instance, "an object twice in the list"};
        e.seen = v.frame;
        const bool first = !e.instance.valid(), posed = o.path == 1 || o.state_high == 1; // (a pose and its bounds belong to one frame)
        const auto it = o.detailed ? v.models.find(o.model) : v.models.end();
        const bool has = it != v.models.end();
        const bool mesh_moved = first || (o.detailed && (posed || has != e.has_model || !SameMesh(e.fact, o) || (has && !Same(e.model, it->second))));
        const bool instance_moved = first || posed || !SameInstance(e.fact, o);
        if (mesh_moved) {
            MeshRec mesh; // (one per object: the section list is the object's)
            mesh.provenance = Provenance::EngineImport, mesh.skinned = o.path == 1, mesh.pose_frame = v.frame;
            if (has) {
                const ModelFact& m = it->second;
                mesh.render_data = m.render_data;
                mesh.vertex_buffer = buffer(m.vertices), mesh.index_buffer = buffer(m.indices);
                mesh.vertex_stride = VertexBytes, mesh.position_offset = 0, mesh.uv_offset = 24, mesh.index_bytes = 2;
                // Every depth program steps 32 bytes itself through a buffer of 4-byte elements: float3 at 0, the first uv at 24. All 386,821 captured draws have
                // that element size and a whole number of vertices; anything else is a layout not seen, and refused.
                mesh.position = m.vertices.stride == 4 && m.vertices.bytes % VertexBytes == 0 ? PositionFormat::Float3 : PositionFormat::Unknown;
                if (m.streams_known) mesh.fetch = m.At(Stream::PackedMatrices).address != 0 ? VertexFetch::Packed : VertexFetch::Plain;
                mesh.packed_matrices = buffer(m.At(Stream::PackedMatrices)), mesh.packed_ids = buffer(m.At(Stream::PackedIds));
                mesh.uv1_buffer = buffer(m.At(Stream::SecondUv)), mesh.blend_weights = buffer(m.At(Stream::BlendWeights));
                mesh.cell_table = buffer(m.At(Stream::CellTable)), mesh.cell_ids = buffer(m.At(Stream::CellIds));
                e.model = m;
            }
            mesh.sections.reserve(o.sections.size());
            for (const SectionFact& s : o.sections) {
                const auto mat = materials_.find(s.material); // (an unread material has no key: the mesh is made again when it is detailed)
                mesh.sections.push_back({Topology::TriangleList, s.first, s.triangles * 3, static_cast<std::int32_t>(o.base_vertex), mat != materials_.end() ? mat->second.key : Key{}});
            }
            put(e.mesh, std::move(mesh)), e.has_model = has, ++edits_.meshes;
        }
        if (instance_moved) {
            InstanceRec r;
            r.mesh = e.mesh;
            for (std::size_t row = 0; row < 4; ++row) { // the engine's rows are our columns
                for (std::size_t c = 0; c < 3; ++c) r.world[4 * c + row] = o.world[4 * row + c];
                r.world_w[row] = o.world[4 * row + 3];
            }
            r.bounds = {{o.box[0], o.box[1], o.box[2]}, {o.box[4], o.box[5], o.box[6]}}, r.occluder_w = o.box[7];
            r.bounds_from = Provenance::EngineImport, r.bounds_frame = v.frame;
            r.categories = 1, r.state_low = o.state_low, r.state_high = o.state_high, r.flags = o.flags;
            r.component_present = o.component, r.component_active = o.component_active, r.component_bypass = o.component_bypass;
            r.skin_bounds_ready = o.skin_ready, r.skin_force_once = o.skin_force, r.has_instance_source = o.source, r.material_override = o.material_override;
            r.detail_lists = o.detail_lists;
            r.instance_group = o.group != 0, r.provenance = Provenance::EngineImport;
            if (o.group != 0) {
                Key& g = groups_[o.group]; // (not read yet: a group that answers "unknown" until it is)
                if (!g.valid()) {
                    GroupRec unread;
                    unread.provenance = Provenance::EngineImport;
                    g = make(unread);
                }
                r.group = g;
            }
            put(e.instance, r), ++edits_.instances;
        }
        if (mesh_moved) {
            e.fact = o;
        } else if (instance_moved) { // (the mesh stays the one of the facts it was made from)
            std::vector<SectionFact> sections = std::move(e.fact.sections);
            const u32 path = e.fact.path, base = e.fact.base_vertex;
            const u64 model = e.fact.model;
            e.fact = o, e.fact.sections = std::move(sections), e.fact.path = path, e.fact.base_vertex = base, e.fact.model = model;
        }
        e.fact.section_list = o.section_list, e.fact.section_count = o.section_count;
        out.objects[e.instance.index] = i;
    }
    if (objects_.size() != v.objects.size()) { // the list is complete: what is not in it any more is gone
        for (auto it = objects_.begin(); it != objects_.end();) {
            if (it->second.seen == v.frame) {
                ++it;
                continue;
            }
            (void)out.store.Remove<InstanceRec>(it->second.instance, Provenance::EngineImport), (void)out.store.Remove<MeshRec>(it->second.mesh, Provenance::EngineImport);
            out.objects.erase(it->second.instance.index);
            it = objects_.erase(it), ++edits_.removed;
        }
    }
    LightRec l;
    l.eye = v.eye, l.clip_from_world = v.clip_from_world, l.camera = v.camera, l.cached = v.cached, l.provenance = Provenance::EngineImport;
    put(out.light, l);
    constexpr u32 size = 2048;
    if (!out.atlas.valid()) {
        constexpr u64 bytes = u64{size} * size * 4;
        out.atlas = make(ResourceRec{bytes, Provenance::PassOutput});
        publish(out.atlas, 1, 0, bytes, true); // (an allocation of its own: it shares nothing with what is read)
    }
    if (bad) return bad;
    auto sealed = out.store.Seal(stamp);
    if (!ok(sealed)) return std::get<Refusal>(sealed);
    out.snap = std::get<Snapshot>(std::move(sealed));
    TargetLease& t = out.target;
    t.stamp = stamp, t.light = out.light, t.atlas = out.atlas, t.slot = v.slot, t.size = size, t.cached = v.cached, t.provenance = Provenance::EngineImport;
    t.depth = MeasuredDepthState();
    t.lists = !v.list_owner ? ListMode::Unknown : *v.list_owner > 1 ? ListMode::Single : ListMode::Split;
    t.view_bits = v.view_bits;
    return std::nullopt;
}
Key Mirror::KeyOf(u64 object) const {
    const auto it = objects_.find(object);
    return it != objects_.end() ? it->second.instance : Key{};
}
const ObjectFact* Mirror::FactOf(u64 object) const {
    const auto it = objects_.find(object);
    return it != objects_.end() ? &it->second.fact : nullptr;
}
bool Mirror::Unchanged(const ObjectFact& o, const std::unordered_map<u64, MaterialFact>& materials) const {
    const ObjectFact* f = FactOf(o.id);
    if (f == nullptr || o.path == 1 || o.state_high == 1 || !SameInstance(*f, o) || f->path != o.path || f->base_vertex != o.base_vertex || f->model != o.model || f->section_list != o.section_list ||
        f->section_count != o.section_count) {
        return false;
    }
    return std::all_of(f->sections.begin(), f->sections.end(), [&](const SectionFact& s) {
        const auto now = materials.find(s.material);
        const auto then = materials_.find(s.material);
        if (now == materials.end() || then == materials_.end()) return false;
        return Same(then->second.fact, now->second, false); // (its own program is learned with the details, not published)
    });
}
std::optional<Refusal> Import(const ViewFacts& v, Scene& out) {
    Mirror once;
    if (const auto bad = once.Sync(v)) return bad;
    out = std::move(once.Get());
    return std::nullopt;
}
ViewRequest RequestOf(const ViewFacts& v, const Scene& s) {
    return {.light = s.light, .category = 0, .scheduled = true, .occluders_supplied = true, .occluders = v.occluders};
}
} // namespace shadow::live
