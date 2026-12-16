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
} // namespace policy

namespace {
float Determinant(const Mat34& m) {
    return (m[0] * (m[5] * m[10] - m[6] * m[9]) - m[1] * (m[4] * m[10] - m[6] * m[8])) + m[2] * (m[4] * m[9] - m[5] * m[8]);
}
std::optional<Refusal> CheckTarget(const Snapshot& snap, const Selection& sel, const TargetLease& t, const LightRec& light) {
    if (t.provenance == Provenance::Unknown || !t.atlas.valid() || t.atlas.kind != Kind::Resource) return Refusal{Code::NoTarget, t.atlas, "no slot lease"};
    if (t.stamp != snap.Stamp() || t.light != sel.light) return Refusal{Code::TargetMismatch, t.atlas, "lease of another frame or light"};
    if (snap.Get<ResourceRec>(t.atlas) == nullptr) return Refusal{Code::TargetMismatch, t.atlas, "the slot view was replaced (atlas generation)"};
    if (t.slot != 0) return Refusal{Code::NotSlotZero, t.atlas, {}};
    if (t.cached) return Refusal{Code::CachedLight, t.atlas, "the slot holds a cached shadow: neither cleared nor drawn"};
    if (t.size == 0 || light.viewport_scale != 1.f) return Refusal{Code::InvalidRecord, t.atlas, "slot size or viewport scale"};
    // nearest depth wins with a clear of 1 and near = 0: only these compares agree with the light's matrix
    if (t.depth.provenance == Provenance::Unknown || !t.depth.write || (t.depth.compare != CompareOp::Less && t.depth.compare != CompareOp::LessEqual)) {
        return Refusal{Code::UnprovenFeature, t.atlas, "depth test not imported, or not nearest-wins"};
    }
    for (const RasterState& r : t.depth.raster) {
        if (r.cull == CullMode::Unknown || !Finite(r.bias_constant) || !Finite(r.bias_slope)) return Refusal{Code::UnprovenFeature, t.atlas, "raster state not imported"};
    }
    if (t.lists == ListMode::Unknown) return Refusal{Code::UnprovenFeature, t.atlas, "which primitives the view files into its shadow list is not known"};
    return std::nullopt;
}
} // namespace

namespace {
/// One casting section's packet, or why it cannot be drawn (everything it needs must be known)
Result<Packet> SectionPacket(const InstanceRec& o, Key k, const MeshRec& mesh, u32 s, const MaterialRec& mat, const TargetLease& target, const LightRec& light) {
    const Section& sec = mesh.sections[s];
    const auto refuse = [&](Code c, const char* what) { return Refusal{c, k, what}; };
    if (o.instance_group) return refuse(Code::IndirectUnimplemented, "instance group (GPU-made arguments)");
    if (o.state_high == 1 || mesh.skinned) return refuse(Code::SkinnedUnimplemented, "posed vertices come from a compute pass");
    if (mat.alpha == AlphaMode::Cutout) return refuse(Code::CutoutUnimplemented, "alpha-tested section");
    if (mat.alpha != AlphaMode::Opaque) return refuse(Code::UnknownMaterialMode, "section neither opaque nor cutout");
    if (!mesh.render_data) return refuse(Code::MissingMesh, "render data not made yet");
    if (mesh.position != PositionFormat::Float3 || mesh.index_bytes != 2 || sec.topology != Topology::TriangleList) {
        return refuse(Code::UnprovenFeature, "vertex format, index size or topology");
    }
    if (mesh.vertex_stride < 12 || mesh.position_offset > mesh.vertex_stride - 12) return refuse(Code::InvalidRange, "position outside the vertex");
    if (sec.index_count == 0 || sec.index_count % 3 != 0 || sec.first_index > UINT32_MAX - sec.index_count) return refuse(Code::InvalidRange, "index range");
    Packet p;
    p.instance = k, p.mesh = o.mesh, p.material = sec.material, p.section = s;
    p.raster = (mat.flags & 0x2e) != 0 ? 1 : 0;
    const float det = Determinant(o.world);
    if (!Finite(o.world) || !Finite(det) || det == 0.f) return refuse(Code::InvalidRecord, "singular or non-finite transform");
    if (det < 0.f && target.depth.raster[p.raster].cull != CullMode::None) {
        return refuse(Code::UnprovenFeature, "mirrored transform with face culling (the winding rule is not proven)");
    }
    p.topology = sec.topology, p.first_index = sec.first_index, p.index_count = sec.index_count, p.base_vertex = sec.base_vertex;
    p.index_buffer = mesh.index_buffer, p.vertex_buffer = mesh.vertex_buffer;
    p.index_bytes = mesh.index_bytes, p.vertex_stride = mesh.vertex_stride, p.position_offset = mesh.position_offset, p.position = mesh.position;
    p.clip_from_object = policy::ClipFromObject(light.clip_from_world, o.world);
    if (!Finite(p.clip_from_object)) return refuse(Code::InvalidRecord, "non-finite constants");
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
            if ((mat->flags & 0x800) != 0) {
                out.skipped.push_back({k, s, Skip::MaterialNotInLightViews});
                continue;
            }
            if (split && policy::SurfaceKind(mat->surface_code, mat->surface_sub) != 0) {
                out.skipped.push_back({k, s, Skip::SurfaceKind});
                continue;
            }
            auto packet = SectionPacket(*o, k, *mesh, s, *mat, target, *light);
            if (!ok(packet)) {
                if (!refused(std::get<Refusal>(std::move(packet)))) return *first;
                continue;
            }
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
    a.packets = std::get<Pass>(pass).packets.size();
    a.skipped = std::get<Pass>(pass).skipped.size();
    return a;
}
} // namespace shadow
