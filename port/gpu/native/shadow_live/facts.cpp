// SPDX-License-Identifier: GPL-2.0-or-later
#include "shadow_live/facts.h"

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

std::optional<Refusal> Import(const ViewFacts& v, Scene& out) {
    const FrameStamp stamp{1, v.frame, v.frame};
    out.table = ResourceTable{stamp};
    std::optional<Refusal> bad;
    const auto make = [&](auto record) {
        auto k = out.store.Create(std::move(record));
        if (ok(k)) return std::get<Key>(k);
        if (!bad) bad = std::get<Refusal>(k);
        return Key{};
    };
    const auto publish = [&](Key k, u64 allocation, u64 base, u64 bytes, bool image) {
        out.table.Set({k, 1, 1, std::make_shared<const Backing>(Backing{allocation, base, bytes, 1}), Readiness::Ready, 0, image, Provenance::EngineImport});
    };
    // one resource per distinct range; the game's memory is one allocation
    std::map<std::pair<u64, u64>, Key> made;
    const auto buffer = [&](const BufferFact& b) {
        if (b.address == 0 || b.bytes == 0) return Key{};
        const auto [it, fresh] = made.try_emplace({b.address, b.bytes});
        if (fresh) {
            it->second = make(ResourceRec{b.bytes, Provenance::EngineImport});
            publish(it->second, 2, b.address, b.bytes, false), out.buffers[it->second] = b;
        }
        return it->second;
    };
    std::map<u64, Key> textures, materials, groups;
    u64 next_image = 3;
    const auto texture = [&](u64 view) {
        if (view == 0) return Key{};
        const auto [it, fresh] = textures.try_emplace(view);
        if (fresh) {
            it->second = make(ResourceRec{1, Provenance::EngineImport});
            publish(it->second, next_image++, 0, 1, true), out.textures[it->second] = view;
        }
        return it->second;
    };
    for (const auto& [id, m] : v.materials) materials[id] = make(Convert(m, v, texture(m.texture))), out.materials[materials[id]] = id;
    for (const auto& [id, g] : v.groups) {
        GroupRec r;
        r.instances = g.instances, r.records = buffer(g.records), r.list = buffer(g.list), r.args = buffer(g.args);
        r.rule = g.cull == 0 ? GroupRule::Sphere : g.cull == 53 ? GroupRule::SphereFacing : GroupRule::Unknown;
        r.shape = g.cull == 0 ? GroupShape::Blend : g.cull == 53 ? GroupShape::Rigid : GroupShape::Unknown; // (measured together; the comparison checks the program)
        r.list_frame = v.frame, r.pass = v.pass, r.provenance = Provenance::EngineImport;
        groups[id] = make(r);
    }
    for (std::size_t i = 0; i < v.objects.size(); ++i) {
        const ObjectFact& o = v.objects[i];
        MeshRec mesh; // (one per object: the section list is the object's)
        mesh.provenance = Provenance::EngineImport, mesh.skinned = o.path == 1, mesh.pose_frame = v.frame;
        if (const auto it = v.models.find(o.model); it != v.models.end()) {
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
        }
        for (const SectionFact& s : o.sections) {
            const auto mat = materials.find(s.material);
            mesh.sections.push_back({Topology::TriangleList, s.first, s.triangles * 3, static_cast<std::int32_t>(o.base_vertex), mat != materials.end() ? mat->second : Key{}});
        }
        InstanceRec r;
        r.mesh = make(std::move(mesh));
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
        if (const auto g = groups.find(o.group); g != groups.end()) r.group = g->second;
        out.objects[make(r)] = i;
    }
    LightRec l;
    l.eye = v.eye, l.clip_from_world = v.clip_from_world, l.camera = v.camera, l.cached = v.cached, l.provenance = Provenance::EngineImport;
    out.light = make(l);
    constexpr u32 size = 2048;
    constexpr u64 bytes = u64{size} * size * 4;
    out.atlas = make(ResourceRec{bytes, Provenance::PassOutput});
    publish(out.atlas, 1, 0, bytes, true); // (our own image: nothing of the game's is written)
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
ViewRequest RequestOf(const ViewFacts& v, const Scene& s) {
    return {.light = s.light, .category = 0, .scheduled = true, .occluders_supplied = true, .occluders = v.occluders};
}
} // namespace shadow::live
