// SPDX-License-Identifier: GPL-2.0-or-later
// Every rule's source: SOURCES.md (draw policy).
#include "shadow_scene/depth_planner.h"

namespace shadow {
const char* SkipName(Skip s) {
    static constexpr const char* n[] = {"other_list", "material_override", "surface_kind", "material_never_drawn", "material_not_in_light_views"};
    static_assert(std::size(n) == static_cast<std::size_t>(Skip::Count));
    return s < Skip::Count ? n[static_cast<std::size_t>(s)] : "?";
}
namespace policy {
u32 SurfaceKind(u32 code, u32 sub) {
    switch (code) {
    case 1: return 3;
    case 2: return sub != 0 ? 2 : 1;
    case 3: return 4;
    case 4: return 5;
    default: return 0;
    }
}
bool InstanceOutside(const std::array<Plane, 6>& planes, const Vec3& c, float radius) {
    for (const Plane& p : planes) {
        if ((p.n[2] * c[2] + (p.n[1] * c[1] + (p.n[0] * c[0] + p.d))) > 1.f + radius) return true;
    }
    return false;
}
std::array<float, 16> ClipFromObject(const Mat44& c, const Mat34& w) {
    std::array<float, 16> out{};
    for (std::size_t row = 0; row < 4; ++row) {
        for (std::size_t col = 0; col < 4; ++col) {
            float v = (c[row] * w[col] + c[4 + row] * w[4 + col]) + c[8 + row] * w[8 + col];
            if (col == 3) v += c[12 + row];
            out[4 * row + col] = v;
        }
    }
    return out;
}
std::array<float, 16> ClipFromObject(const LightCamera& cam, const Mat34& w, const std::array<float, 4>& ww) {
    std::array<float, 16> out{};
    for (std::size_t col = 0; col < 4; ++col) { // (a column here is a row of the engine's matrices)
        const bool last = col == 3;
        const float x = last ? w[col] - cam.eye[0] : w[col], y = last ? w[4 + col] - cam.eye[1] : w[4 + col], z = last ? w[8 + col] - cam.eye[2] : w[8 + col];
        std::array<float, 4> t{};
        for (std::size_t c = 0; c < 4; ++c) {
            const float unit = c == 3 ? 1.f : 0.f; // (the engine's constant 0x069b1730)
            t[c] = ((cam.view[4 + c] * y) + (cam.view[c] * x)) + ((cam.view[8 + c] * z) + (unit * ww[col]));
        }
        for (std::size_t row = 0; row < 4; ++row) {
            const Mat44& p = cam.projection;
            out[4 * row + col] = ((p[4 + row] * t[1]) + (p[row] * t[0])) + ((p[8 + row] * t[2]) + (p[12 + row] * t[3]));
        }
    }
    return out;
}
} // namespace policy

namespace {
float Determinant(const Mat34& m) {
    return (m[0] * (m[5] * m[10] - m[6] * m[9]) - m[1] * (m[4] * m[10] - m[6] * m[8])) + m[2] * (m[4] * m[9] - m[5] * m[8]);
}
std::optional<Refusal> CheckTarget(const Snapshot& snap, const Selection& sel, const TargetLease& t, const LightRec& light) {
    if (t.provenance == Provenance::Unknown || !t.atlas.valid() || t.atlas.kind != Kind::Resource) return Refusal{Code::NoTarget, t.atlas, "no slot lease"};
    if (t.stamp != snap.Stamp() || t.light != sel.light) return Refusal{Code::TargetMismatch, t.atlas, "lease of another frame or light"};
    if (snap.Get<ResourceRec>(t.atlas) == nullptr) return Refusal{Code::TargetMismatch, t.atlas, "the slot view was replaced (atlas generation)"};
    if (t.slot >= AtlasSlots) return Refusal{Code::NoSuchSlot, t.atlas, {}};
    if (t.cached) return Refusal{Code::CachedLight, t.atlas, "the slot holds a cached shadow: neither cleared nor drawn"};
    if (t.size == 0 || light.viewport_scale != 1.f) return Refusal{Code::InvalidRecord, t.atlas, "slot size or viewport scale"};
    // nearest depth wins with a clear of 1 and near = 0: only these compares agree with the light's matrix
    if (t.depth.provenance == Provenance::Unknown || !t.depth.write || (t.depth.compare != CompareOp::Less && t.depth.compare != CompareOp::LessEqual)) {
        return Refusal{Code::UnprovenFeature, t.atlas, "depth test not imported, or not nearest-wins"};
    }
    for (const RasterState& r : t.depth.raster) {
        if (r.cull == CullMode::Unknown || !Finite(r.bias_constant) || !Finite(r.bias_slope)) return Refusal{Code::UnprovenFeature, t.atlas, "raster state not imported"};
        if (r.cull != CullMode::None && t.depth.front == FrontFace::Unknown) return Refusal{Code::UnprovenFeature, t.atlas, "culling without a known front face"};
    }
    if (t.lists == ListMode::Unknown) return Refusal{Code::UnprovenFeature, t.atlas, "which primitives the view files into its shadow list is not known"};
    return std::nullopt;
}
} // namespace

namespace {
/// One casting section's packet, or why it cannot be drawn (everything it needs must be known)
Result<Packet> SectionPacket(const Snapshot& snap, const InstanceRec& o, Key k, const MeshRec& mesh, u32 s, const MaterialRec& mat, const LightRec& light, const TargetLease& target) {
    const Section& sec = mesh.sections[s];
    const auto refuse = [&](const render::Code& c, const char* what) { return Refusal{c, k, what}; };
    if (mat.program == VertexProgram::Unknown) return refuse(Code::UnprovenFeature, "which vertex program the material uses is not known");
    if (mat.program == VertexProgram::Custom) return refuse(Code::CustomShaderUnimplemented, "the material's own depth shader, not proven to keep the shared position");
    const bool cutout = mat.alpha == AlphaMode::Cutout;
    if (!cutout && mat.alpha != AlphaMode::Opaque) return refuse(Code::UnknownMaterialMode, "section neither opaque nor cutout");
    if ((o.state_high == 1) != mesh.skinned) return refuse(Code::PoseUnpublished, "a skinned object without a pose, or a pose on an object that has none");
    if (mesh.skinned && mesh.pose_frame != snap.Stamp().frame) return refuse(Code::PoseUnpublished, "no pose published for this frame");
    if (!mesh.render_data) return refuse(Code::MissingMesh, "render data not made yet");
    if (!mesh.index_buffer.valid() || !mesh.vertex_buffer.valid()) return refuse(Code::MissingMesh, "index or vertex buffer not known");
    if (mesh.fetch == VertexFetch::Unknown) return refuse(Code::UnprovenFeature, "whether the mesh is a packed one is not known");
    if (mesh.position != PositionFormat::Float3 || mesh.index_bytes != 2 || sec.topology != Topology::TriangleList) {
        return refuse(Code::UnprovenFeature, "vertex format, index size or topology");
    }
    if (mesh.vertex_stride < 12 || mesh.position_offset > mesh.vertex_stride - 12) return refuse(Code::InvalidRange, "position outside the vertex");
    if (sec.index_count == 0 || sec.index_count % 3 != 0 || sec.first_index > UINT32_MAX - sec.index_count) return refuse(Code::InvalidRange, "index range");
    Packet p;
    p.instance = k, p.mesh = o.mesh, p.material = sec.material, p.section = s;
    p.raster = (mat.flags & 0x2e) != 0 ? 1 : 0, p.posed = mesh.skinned;
    const float det = Determinant(o.world);
    if (!Finite(o.world) || !Finite(det) || det == 0.f) return refuse(Code::InvalidRecord, "singular or non-finite transform");
    p.topology = sec.topology, p.first_index = sec.first_index, p.index_count = sec.index_count, p.base_vertex = sec.base_vertex;
    p.index_buffer = mesh.index_buffer, p.vertex_buffer = mesh.vertex_buffer;
    p.index_bytes = mesh.index_bytes, p.vertex_stride = mesh.vertex_stride, p.position_offset = mesh.position_offset, p.position = mesh.position;
    if (o.detail_lists) return refuse(Code::UnprovenFeature, "primitive lists by level of detail");
    if ((o.flags & 0x9e) != 0) return refuse(Code::UnprovenFeature, "object flags that give it constants of another kind"); // (BatchConstants: 0x10 and the billboards)
    if (!Finite(o.world_w)) return refuse(Code::InvalidRecord, "non-finite transform");
    if (o.instance_group) { // (the instances stand in the world: the object's own transform is not applied)
        const Mat44& c = light.camera ? light.camera->view_projection : light.clip_from_world;
        for (std::size_t row = 0; row < 4; ++row) for (std::size_t col = 0; col < 4; ++col) p.clip_from_object[4 * row + col] = c[4 * col + row];
    } else p.clip_from_object = light.camera ? policy::ClipFromObject(*light.camera, o.world, o.world_w) : policy::ClipFromObject(light.clip_from_world, o.world);
    if (!Finite(p.clip_from_object)) return refuse(Code::InvalidRecord, "non-finite constants");
    if (cutout) {
        const AlphaTest& a = mat.alpha_test;
        if (!mat.alpha_texture.valid() || a.sampler == 0 || !Finite(a.reference) || !Finite(a.floor) || !Finite(a.uv_transform)) return refuse(Code::CutoutInputMissing, "alpha texture, sampler, reference or uv transform");
        if (a.uv == UvSet::Second) {
            if (!mesh.uv1_buffer.valid()) return refuse(Code::CutoutInputMissing, "second uv stream");
            p.uv_offset = 0, p.uv1_buffer = mesh.uv1_buffer;
        } else {
            if (mesh.uv_offset == ~0u || mesh.vertex_stride < 8 || mesh.uv_offset > mesh.vertex_stride - 8) return refuse(Code::CutoutInputMissing, "uv stream");
            p.uv_offset = mesh.uv_offset;
        }
        p.alpha_texture = mat.alpha_texture, p.alpha_test = a;
    }
    p.variant = cutout ? DepthVariant::Cutout : DepthVariant::RigidOpaque;
    if (cutout && mat.alpha_test.cells != 0) {
        if (o.instance_group || mat.alpha_test.uv != UvSet::First || sec.base_vertex != 0) return refuse(Code::UnprovenFeature, "texture cells with instances, the second uv set or a base vertex");
        if (!mesh.cell_ids.valid() || !mesh.cell_table.valid()) return refuse(Code::CutoutInputMissing, "cell ids or cell table");
        p.variant = DepthVariant::CutoutCells, p.cell_ids = mesh.cell_ids, p.cell_table = mesh.cell_table;
    }
    if (mesh.fetch == VertexFetch::Packed) {
        if (cutout || mesh.skinned || o.instance_group) return refuse(Code::UnprovenFeature, "a packed mesh with alpha test, a pose or instances");
        if (!mesh.packed_ids.valid() || !mesh.packed_matrices.valid()) return refuse(Code::MissingMesh, "packed ids or matrices");
        p.variant = DepthVariant::PackedOpaque, p.packed_ids = mesh.packed_ids, p.packed_matrices = mesh.packed_matrices;
    }
    if (o.instance_group) {
        const GroupRec* g = snap.Get<GroupRec>(o.group);
        if (g == nullptr) return refuse(Code::MissingGroup, "the group's instances are not in this frame");
        if (g->rule == GroupRule::Unknown) return refuse(Code::GroupRuleUnproven, "which instances the engine keeps is not known");
        if (sec.base_vertex != 0) return refuse(Code::UnprovenFeature, "instances with a base vertex"); // (the engine's arguments do not hold it)
        if (g->shape == GroupShape::Unknown) return refuse(Code::GroupRuleUnproven, "whether its vertices are bent is not known");
        if (cutout && mat.alpha_test.uv != UvSet::First) return refuse(Code::UnprovenFeature, "instances with the second uv set");
        if (mesh.sections.size() > 1 && g->rule == GroupRule::Sphere && !g->sections_share_instances) return refuse(Code::GroupRuleUnproven, "how many instances each further section draws is not known");
        if (!g->records.valid()) return refuse(Code::MissingGroup, "no instance records");
        p.variant = cutout ? DepthVariant::GroupCutout : DepthVariant::GroupOpaque;
        if (g->shape == GroupShape::Blend) {
            if (!cutout) return refuse(Code::GroupShapeUnimplemented, "blended instances without alpha test");
            if (!mesh.blend_weights.valid()) return refuse(Code::MissingMesh, "blend weights");
            p.variant = DepthVariant::GroupBlendCutout, p.blend_weights = mesh.blend_weights;
        }
        p.instances = g->instances, p.records = g->records;
        // The sphere cull is optional. Only consume the kept list for a
        // single-section blended mesh with this view's current arguments.
        const bool current = g->list.valid() && g->args.valid() && g->pass <= 8 && g->list_frame == snap.Stamp().frame;
        const bool visible = target.prefer_visible_groups && current && g->pass == target.slot + 1 && g->shape == GroupShape::Blend && mesh.sections.size() == 1;
        if (g->rule == GroupRule::Sphere && !visible) {
            p.source = DrawSource::AllInstances;
        } else {
            if (!current) {
                return refuse(Code::GroupListUnpublished, "the facing cull's list for this pass and frame");
            }
            p.source = DrawSource::ProducerList, p.list = g->list, p.args = g->args;
            p.args_offset = (u64{s} * 9 + g->pass) * 0x18;
        }
    }
    return p;
}
/// The one implementation. `collect` null: the first refusal ends the view (Describe). Set: each refusal is appended and the planner goes on with
/// the next section (section refusals) or the next object (object refusals).
Result<Pass> DescribeImpl(const Snapshot& snap, const Selection& sel, const TargetLease& target, std::vector<Refusal>* collect) {
    if (sel.stamp != snap.Stamp()) return Refusal{Code::Stale, sel.light, "selection of another frame"};
    const LightRec* light = snap.Get<LightRec>(sel.light);
    if (light == nullptr) return Refusal{Code::Stale, sel.light, "light"};
    if (auto bad = CheckTarget(snap, sel, target, *light)) return *bad;
    Pass out;
    out.stamp = snap.Stamp(), out.light = sel.light, out.target = target;
    out.viewport = {0.f, 0.f, static_cast<float>(target.size), static_cast<float>(target.size)};
    out.packets.reserve(sel.casters.size() * 2);
    const bool split = target.lists == ListMode::Split;
    std::optional<Refusal> first;
    // false: stop (Describe's first refusal is in `first`)
    const auto refused = [&](Refusal r) {
        if (collect == nullptr) {
            first = std::move(r);
            return false;
        }
        collect->push_back(std::move(r));
        return true;
    };
    for (const Key k : sel.casters) {
        const InstanceRec* o = snap.Get<InstanceRec>(k);
        if (o == nullptr) return Refusal{Code::Stale, k, "caster"};
        if ((o->flags & 0x20) != 0) {
            out.skipped.push_back({k, ~0u, Skip::OtherList});
            continue;
        }
        if (o->material_override) {
            if (!split) {
                if (!refused(Refusal{Code::UnprovenFeature, k, "material override in a single-list view"})) return *first;
                continue;
            }
            out.skipped.push_back({k, ~0u, Skip::MaterialOverride});
            continue;
        }
        if (o->has_instance_source) {
            if (!refused(Refusal{Code::InstanceSourceUnimplemented, k, "its primitives come from virtual calls of object + 0x98"})) return *first;
            continue;
        }
        const MeshRec* mesh = snap.Get<MeshRec>(o->mesh);
        if (mesh == nullptr) {
            if (!refused(Refusal{Code::MissingMesh, k, "mesh not in this frame"})) return *first;
            continue;
        }
        for (u32 s = 0; s < mesh->sections.size(); ++s) {
            const MaterialRec* mat = snap.Get<MaterialRec>(mesh->sections[s].material);
            if (mat == nullptr) { // (the engine draws these with the previous shaders)
                if (!refused(Refusal{Code::MissingMaterial, k, "section material not in this frame"})) return *first;
                continue;
            }
            if ((mat->flags & 0x200) != 0) {
                out.skipped.push_back({k, s, Skip::MaterialNeverDrawn});
                continue;
            }
            if ((mat->flags & 0x800) != 0 && !target.view_bits) {
                if (!refused(Refusal{Code::UnprovenFeature, k, "a 0x800 material in a view whose byte + 0xa40 is not known"})) return *first;
                continue;
            }
            if ((mat->flags & 0x800) != 0 && (*target.view_bits & 0xc) != 0) {
                out.skipped.push_back({k, s, Skip::MaterialNotInLightViews});
                continue;
            }
            if (split && policy::SurfaceKind(mat->surface_code, mat->surface_sub) != 0) {
                out.skipped.push_back({k, s, Skip::SurfaceKind});
                continue;
            }
            auto packet = SectionPacket(snap, *o, k, *mesh, s, *mat, *light, target);
            if (!ok(packet)) {
                if (!refused(std::get<Refusal>(std::move(packet)))) return *first;
                continue;
            }
            if (const Packet& p = std::get<Packet>(packet); p.source == DrawSource::AllInstances && p.instances == 0) continue; // (an empty group draws nothing)
            out.packets.push_back(std::get<Packet>(std::move(packet)));
        }
    }
    return out;
}
} // namespace
Result<Pass> Describe(const Snapshot& snap, const Selection& sel, const TargetLease& target) {
    return DescribeImpl(snap, sel, target, nullptr);
}
Result<Audit> AuditView(const Snapshot& snap, const Selection& sel, const TargetLease& target) {
    Audit a;
    auto pass = DescribeImpl(snap, sel, target, &a.blockers);
    if (!ok(pass)) return std::get<Refusal>(std::move(pass));
    a.skipped = std::get<Pass>(pass).skipped.size();
    a.planned = std::move(std::get<Pass>(pass).packets);
    return a;
}
} // namespace shadow
