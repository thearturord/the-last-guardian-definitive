// SPDX-License-Identifier: GPL-2.0-or-later
// Offline replay of captured light views (census_to_fixture.py) through the shadow scene core. No engine type, address or Vulkan here.
// The engine's own output list ("out" lines) is only the oracle: it is never an input of the selection.
// Usage: replay FIXTURE_DIR
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include "shadow_scene/depth_planner.h"

using namespace shadow;
namespace {
struct Obj {
    u32 lo{}, hi{}, f{}, d{}, d21c{}, d24{}, grp{}, go_inst{}, go_views{}, o18c{}, o188{}, src{}, matov{}, model_rd{}, o34{}, lods{}, base{}, grp40{}, grp_cull{}, o3a{};
    std::array<float, 8> box{};
    std::array<float, 16> world{};
    struct Prim { int mat{}; u32 first{}, tris{}, sub{}, vs{}, ps{}; };
    std::vector<Prim> prims;
};
struct Mat { u32 code{}, sub{}, flags{}, ro{}, own{}, c28{}, wd0{}; };
struct Drawn { int obj{}, sec{}, mat{}; u32 first{}, tris{}, cull{}, vs{}, ps{}, kind{}, args_offset{}, instances{}; };
struct View {
    std::string name;
    int owner40{-1000}, a40{-1};
    Vec3 eye{};
    Mat44 clip{};
    std::array<float, 24> planes{};
    std::vector<OccluderVolume> occ;
    std::map<int, Obj> objs;
    std::map<int, Mat> mats;
    std::vector<std::pair<int, float>> out;
    std::vector<Drawn> draws;
    u32 occ_unknown{}, index{};
};
float F(std::istringstream& s) { // (strtof: the exact float32 the 9 digits name)
    std::string t;
    if (!(s >> t)) { std::fprintf(stderr, "short line\n"); std::exit(2); }
    return std::strtof(t.c_str(), nullptr);
}
std::vector<Plane> Planes(std::istringstream& s, u32 n) {
    std::vector<Plane> v(n);
    for (Plane& p : v) p.n[0] = F(s), p.n[1] = F(s), p.n[2] = F(s), p.d = F(s);
    return v;
}
View Load(const std::filesystem::path& path) {
    View v;
    v.name = path.stem().string();
    std::ifstream in(path);
    std::string line, word, key;
    while (std::getline(in, line)) {
        std::istringstream s(line);
        s >> word;
        if (word == "view") s >> key >> key >> v.index;
        else if (word == "batches") s >> key >> v.owner40 >> key >> v.a40;
        else if (word == "eye") for (float& x : v.eye) x = F(s);
        else if (word == "clip") for (float& x : v.clip) x = F(s);
        else if (word == "planes") for (float& x : v.planes) x = F(s);
        else if (word == "occ") { u32 k, n; s >> k >> n; v.occ.push_back({Planes(s, n), {}}); }
        else if (word == "open") { u32 k, n; s >> k >> n; v.occ.at(k).openings.push_back(Planes(s, n)); }
        else if (word == "obj") {
            int id; s >> id;
            Obj& o = v.objs[id];
            const std::map<std::string, u32*> f{{"lo", &o.lo}, {"hi", &o.hi}, {"f", &o.f}, {"d", &o.d}, {"d21c", &o.d21c}, {"d24", &o.d24}, {"grp", &o.grp},
                {"go_inst", &o.go_inst}, {"go_views", &o.go_views}, {"o18c", &o.o18c}, {"o188", &o.o188}, {"src", &o.src}, {"matov", &o.matov},
                {"model_rd", &o.model_rd}, {"o34", &o.o34}, {"lods", &o.lods}, {"base", &o.base}, {"grp40", &o.grp40}, {"grp_cull", &o.grp_cull}, {"o3a", &o.o3a}};
            while (s >> key) {
                if (key == "box") for (float& x : o.box) x = F(s);
                else if (key == "world") for (float& x : o.world) x = F(s);
                else s >> *f.at(key);
            }
        }
        else if (word == "prim") { int id; Obj::Prim p; s >> id >> p.mat >> p.first >> p.tris >> p.sub >> p.vs >> p.ps; v.objs.at(id).prims.push_back(p); }
        else if (word == "mat") { int id; s >> id; Mat& m = v.mats[id]; s >> key >> m.code >> key >> m.sub >> key >> m.flags >> key >> m.ro >> key >> m.own >> key >> m.c28 >> key >> m.wd0; }
        else if (word == "occ_unknown") s >> v.occ_unknown;
        else if (word == "draw") { Drawn d; s >> d.obj >> d.sec >> d.mat >> d.first >> d.tris >> d.cull >> d.vs >> d.ps >> d.kind >> d.args_offset >> d.instances; v.draws.push_back(d); }
        else if (word == "out") { int id; s >> id; v.out.emplace_back(id, F(s)); }
    }
    return v;
}
/// Strict: captured facts only. The census reads no buffer contents, texture or shader constant, so every section misses some. Inputs: the same facts, and
/// the live inputs a section names are there (buffers, textures, alpha constants, this frame's pose and the facing cull's list). No rule is assumed.
/// NotPacked: Inputs and one named assumption: a mesh the run never drew is not a packed one when its object may be skipped by occlusion queries (true for
/// every mesh it did draw). The live importer reads the mesh's own word instead (mesh + 0x78), which the census did not record.
enum class Layer { Strict, Inputs, NotPacked };
/// The engine's depth programs (hash of the PS4 program) as measured: SOURCES.md
namespace program {
constexpr u32 Plain = 0x1368e5e0, Alpha = 0xf2a5da62, AlphaUv1 = 0x88d4f2fa, Packed = 0xea6c07aa, GroupRigid = 0xe8d59226, GroupBlend = 0x10494634;
constexpr u32 OwnA = 0xfa5b2213, OwnB = 0xcf160a2c, OwnC = 0x068633c9, OwnCells = 0x5c9208f2; // materials' own: the shared position
constexpr u32 PsNone = 0x26c53528, PsAlpha = 0x268b7235, PsFloor = 0x678e1591, PsDither = 0x8fd8eb89, PsDitherC = 0x6f14820b;
} // namespace program
struct Totals {
    u32 views{}, refused{}, exact_set{}, exact_order{}, missing{}, extra{}, selected{}, engine{}, ties{}, order_diff{};
    u32 sib_views{}, sib_missing{}, sib_extra{}, sib_engine{}, sib_exact{};
    u32 pol_views{}, pol_equal{}, pol_ours{}, pol_engine{}, pol_order{}, pol_cull{}, pol_program{}, pol_group{}, pol_groups{}, pol_query{}, pol_extra{}, pol_absent{}, packed_query{};
    std::map<std::string, u32> pol_variant;
    double plane_max{}, order_rel{};
    std::map<std::string, u32> verdicts, missing_why;
    struct Blocked { std::map<std::string, std::pair<u32, u32>> why; u32 views{}, complete{}, planned{}; } strict, inputs, not_packed;
};
struct Scene {
    SceneStore store{1};
    Key light, atlas;
    std::map<Key, int> ids, mats;
    Snapshot snap;
};
void Import(const View& v, Layer layer, Scene& sc) {
    const FrameStamp stamp{1, 1, 1};
    SceneStore& store = sc.store;
    const auto key = [](auto r) { return std::get<Key>(std::move(r)); };
    const bool all = layer != Layer::Strict;
    const Key resource = all ? key(store.Create(ResourceRec{1u << 30, Provenance::Fixture})) : Key{}; // (stands for a buffer or texture the capture did not name)
    std::map<int, Key> mats;
    std::map<int, std::pair<u32, u32>> drawn_with; // material -> the programs its primitives are drawn with (the live importer reads the engine's variant)
    for (const auto& [id, o] : v.objs) {
        for (const auto& p : o.prims) if (p.vs != 0) drawn_with[p.mat] = {p.vs, p.ps};
    }
    constexpr float unknown = std::numeric_limits<float>::quiet_NaN();
    for (const auto& [id, m] : v.mats) {
        MaterialRec r;
        const bool own = (m.c28 & 1) != 0 || (m.flags & 0x100) != 0; // (346,715 of 346,715 described draws)
        const auto it = drawn_with.find(id);
        const u32 vs = it != drawn_with.end() ? it->second.first : 0, ps = it != drawn_with.end() ? it->second.second : 0;
        const float value = all ? 0.5f : unknown;
        r.alpha = own || (m.flags & 1) != 0 ? AlphaMode::Cutout : AlphaMode::Opaque;
        r.surface_code = m.code, r.surface_sub = m.sub, r.flags = m.flags, r.provenance = Provenance::EngineImport;
        r.alpha_texture = resource;
        r.alpha_test.reference = value, r.alpha_test.uv_transform = {value, value, value, value}, r.alpha_test.sampler = all ? 1 : 0;
        if (!own) {
            r.program = VertexProgram::SharedDepth;
            r.alpha_test.uv = (m.wd0 & 1) != 0 ? UvSet::Second : UvSet::First;
        } else {
            const bool same_position = vs == program::OwnA || vs == program::OwnB || vs == program::OwnC || vs == program::OwnCells;
            r.program = vs == 0 ? VertexProgram::Unknown : same_position ? VertexProgram::SharedDepth : VertexProgram::Custom;
            if (vs != program::OwnC) r.alpha_test.uv_transform = {1, 1, 0, 0};
            r.alpha_test.dither = ps == program::PsDither || ps == program::PsDitherC;
            if (r.alpha_test.dither || ps == program::PsFloor) r.alpha_test.floor = value;
            if (vs == program::OwnCells) r.alpha_test.cells = 4, r.cell_table = resource; // (the count is a constant the census does not have)
        }
        mats[id] = key(store.Create(r));
        sc.mats[mats[id]] = id;
    }
    for (const auto& [id, o] : v.objs) {
        MeshRec mesh;
        mesh.skinned = o.o34 == 1, mesh.render_data = o.model_rd != 0, mesh.provenance = Provenance::EngineImport;
        mesh.pose_frame = all ? stamp.frame : 0;
        u32 mesh_program = 0; // (all primitives of a mesh share the fetch; a mesh the run never drew stays unknown)
        for (const auto& p : o.prims) mesh_program = p.vs != 0 ? p.vs : mesh_program;
        mesh.fetch = mesh_program == 0 ? (layer == Layer::NotPacked && (o.o3a & 1) != 0 ? VertexFetch::Plain : VertexFetch::Unknown) : mesh_program == program::Packed ? VertexFetch::Packed : VertexFetch::Plain;
        mesh.packed_ids = mesh.packed_matrices = mesh.uv1_buffer = mesh.blend_weights = mesh.cell_ids = resource;
        // the shared depth shader's fetch (position at 0, uv at 24, 32-byte vertices, 16-bit indices); it holds for sections drawn with that shader
        mesh.vertex_stride = 32, mesh.position_offset = 0, mesh.uv_offset = 24, mesh.position = PositionFormat::Float3, mesh.index_bytes = 2;
        mesh.index_buffer = mesh.vertex_buffer = resource;
        for (const auto& p : o.prims) mesh.sections.push_back({Topology::TriangleList, p.first, p.tris * 3, static_cast<std::int32_t>(o.base), p.mat >= 0 ? mats.at(p.mat) : Key{}});
        InstanceRec r;
        r.mesh = key(store.Create(mesh));
        for (std::size_t c = 0; c < 3; ++c) { // rows of the engine's row-vector matrix -> columns
            for (std::size_t row = 0; row < 4; ++row) r.world[4 * c + row] = o.world[4 * row + c];
        }
        r.bounds = {{o.box[0], o.box[1], o.box[2]}, {o.box[4], o.box[5], o.box[6]}};
        r.bounds_from = Provenance::EngineImport, r.bounds_frame = stamp.frame; // (read after the engine's own refresh in the same cull)
        r.occluder_w = o.box[7];
        r.categories = 1, r.state_low = o.lo, r.state_high = o.hi, r.flags = o.f;
        r.component_present = o.d != 0, r.component_active = o.d21c != 0, r.component_bypass = (o.d24 & 0x10) != 0;
        r.instance_group = o.grp != 0, r.skin_bounds_ready = o.o18c != 0, r.skin_force_once = (o.o188 >> 31) != 0;
        r.has_instance_source = o.src != 0, r.material_override = o.matov != 0, r.provenance = Provenance::EngineImport;
        if (o.grp != 0) {
            GroupRec g;
            g.instances = o.go_inst, g.provenance = Provenance::EngineImport;
            g.rule = o.grp_cull == 0 ? GroupRule::Sphere : o.grp_cull == 53 ? GroupRule::SphereFacing : GroupRule::Unknown; // (the cull's shader table index)
            g.shape = mesh_program == program::GroupRigid ? GroupShape::Rigid : mesh_program == program::GroupBlend ? GroupShape::Blend : GroupShape::Unknown;
            g.records = g.list = g.args = resource, g.list_frame = all ? stamp.frame : 0, g.pass = v.index + 1;
            r.group = key(store.Create(g));
        }
        sc.ids[key(store.Create(r))] = id;
    }
    LightRec l;
    l.eye = v.eye, l.clip_from_world = v.clip, l.provenance = Provenance::EngineImport;
    sc.light = key(store.Create(l));
    sc.atlas = key(store.Create(ResourceRec{2048ull * 2048 * 4, Provenance::EngineImport}));
    sc.snap = std::get<Snapshot>(store.Seal(stamp));
}
TargetLease Target(const View& v, const Scene& sc) {
    TargetLease t;
    t.stamp = sc.snap.Stamp(), t.light = sc.light, t.atlas = sc.atlas, t.slot = 0, t.size = 2048, t.provenance = Provenance::EngineImport;
    // the device state as measured (device.txt): LESS_OR_EQUAL, write, no bias; raster 0 = back-face culling, raster 1 (material flags 0x2e) = none
    t.depth.compare = CompareOp::LessEqual, t.depth.provenance = Provenance::EngineImport;
    t.depth.front = FrontFace::Clockwise; // (both measured states, with the flipped viewport)
    t.depth.raster = {RasterState{CullMode::Back, 0, 0}, RasterState{CullMode::None, 0, 0}};
    t.lists = v.owner40 == -1000 ? ListMode::Unknown : v.owner40 > 1 ? ListMode::Single : ListMode::Split;
    if (v.a40 >= 0) t.view_bits = static_cast<u8>(v.a40);
    return t;
}
void CountBlockers(const View& v, Layer layer, Totals::Blocked& b) {
    Scene sc;
    Import(v, layer, sc);
    const auto sel = Select(sc.snap, {.light = sc.light, .scheduled = true, .occluders_supplied = true, .occluders = v.occ});
    const auto audit = ok(sel) ? AuditView(sc.snap, std::get<Selection>(sel), Target(v, sc)) : Result<Audit>{std::get<Refusal>(sel)};
    if (!ok(audit)) {
        std::printf("%s: refused: %s\n", v.name.c_str(), std::get<Refusal>(audit).detail.c_str());
        return;
    }
    const Audit& a = std::get<Audit>(audit);
    std::set<std::string> kinds;
    for (const Refusal& r : a.blockers) {
        const std::string n = std::string(CodeName(r.code)) + ": " + r.detail;
        ++b.why[n].first, kinds.insert(n);
    }
    for (const auto& n : kinds) ++b.why[n].second;
    ++b.views, b.complete += a.blockers.empty(), b.planned += u32(a.planned.size());
}
/// The engine's program for a planned section, from the planner's own choice (own = the material's own program: named by its vertex stage only)
bool Matches(const Packet& p, const Drawn& d) {
    using namespace program;
    const bool own = d.vs == OwnA || d.vs == OwnB || d.vs == OwnC || d.vs == OwnCells;
    switch (p.variant) {
    case DepthVariant::RigidOpaque: return d.vs == Plain && d.ps == PsNone;
    case DepthVariant::Cutout:
        if (own) return d.vs != OwnCells && p.alpha_test.dither == (d.ps == PsDither || d.ps == PsDitherC) && (p.alpha_test.floor != 0.f) == (d.ps == PsDither || d.ps == PsDitherC || d.ps == PsFloor);
        return d.vs == (p.uv1_buffer.valid() ? AlphaUv1 : Alpha) && d.ps == PsAlpha;
    case DepthVariant::CutoutCells: return d.vs == OwnCells && d.ps == PsFloor;
    case DepthVariant::PackedOpaque: return d.vs == program::Packed && d.ps == PsNone;
    case DepthVariant::GroupCutout: return d.vs == GroupRigid && d.ps == PsAlpha;
    case DepthVariant::GroupBlendCutout: return d.vs == GroupBlend && d.ps == PsAlpha;
    default: return false;
    }
}
void ComparePolicy(const View& v, Totals& t) {
    if (v.draws.empty()) return;
    Scene sc;
    Import(v, Layer::NotPacked, sc);
    const auto sel = Select(sc.snap, {.light = sc.light, .scheduled = true, .occluders_supplied = true, .occluders = v.occ});
    const auto pass = AuditView(sc.snap, std::get<Selection>(sel), Target(v, sc)); // (what is blocked is counted apart)
    ++t.pol_views;
    if (!ok(pass)) return;
    using Id = std::array<int, 2>; // object, section
    std::multiset<Id> a, b;
    std::vector<Id> oa, ob;
    std::map<Id, const Packet*> how;
    for (const Packet& p : std::get<Audit>(pass).planned) oa.push_back({sc.ids.at(p.instance), int(p.section)}), how[oa.back()] = &p;
    for (const Drawn& d : v.draws) ob.push_back({d.obj, d.sec});
    a.insert(oa.begin(), oa.end()), b.insert(ob.begin(), ob.end());
    t.pol_ours += u32(oa.size()), t.pol_engine += u32(ob.size()), t.pol_equal += a == b, t.pol_order += oa == ob;
    for (const Drawn& d : v.draws) {
        const auto it = how.find({d.obj, d.sec});
        if (it == how.end()) continue;
        const Packet& p = *it->second;
        t.pol_cull += (p.raster == 1) != (d.cull == 0);
        t.pol_program += !Matches(p, d) || sc.mats.at(p.material) != d.mat || p.first_index != d.first || p.index_count != d.tris * 3;
        ++t.pol_variant[std::to_string(int(p.variant))];
        if (d.kind != 2) t.pol_group += p.source != DrawSource::Single;
        else ++t.pol_groups, t.pol_group += p.source == DrawSource::Single || p.instances != d.instances || (p.source == DrawSource::ProducerList && p.args_offset != d.args_offset);
    }
    // The engine also skips a section its earlier occlusion query found hidden, only when bit 0 of object + 0x3a is set (batch flag 8). Such a section is
    // planned here (it cannot change the nearest depth). Any other difference is an error.
    u32 query = 0, extra = 0, absent = 0;
    for (const Id& i : a) {
        if (b.count(i) == 0) ++((v.objs.at(i[0]).o3a & 1) != 0 ? query : extra);
    }
    for (const Id& i : b) absent += a.count(i) == 0;
    for (const auto& [i, p] : how) t.packed_query += p->variant == DepthVariant::PackedOpaque && (v.objs.at(i[0]).o3a & 1) != 0;
    t.pol_query += query, t.pol_extra += extra, t.pol_absent += absent;
    if (extra + absent != 0) std::printf("%s: sections ours %zu engine %zu, unexplained extra %u, absent %u\n", v.name.c_str(), oa.size(), ob.size(), extra, absent);
}
void Run(const View& v, Totals& t) {
    const bool sibling = v.name.ends_with("s");
    Scene sc;
    Import(v, Layer::Strict, sc);
    std::array<Plane, 6> mine{};
    if (policy::Frustum(v.clip, mine)) {
        for (std::size_t i = 0; i < 6; ++i) {
            for (std::size_t c = 0; c < 3; ++c) t.plane_max = std::max(t.plane_max, double(std::fabs(mine[i].n[c] - v.planes[4 * i + c])));
            t.plane_max = std::max(t.plane_max, double(std::fabs(mine[i].d - v.planes[4 * i + 3])) / std::max(1.0, double(std::fabs(v.planes[4 * i + 3]))));
        }
    }
    const auto sel = Select(sc.snap, {.light = sc.light, .scheduled = true, .occluders_supplied = true, .occluders = v.occ});
    if (!ok(sel)) {
        ++t.refused;
        std::printf("%s: selection refused: %s %s\n", v.name.c_str(), CodeName(std::get<Refusal>(sel).code), std::get<Refusal>(sel).detail.c_str());
        return;
    }
    const Selection& s = std::get<Selection>(sel);
    std::map<int, std::string> why;
    for (const Decision& d : s.decisions) why[sc.ids.at(d.instance)] = VerdictName(d.verdict), t.verdicts[VerdictName(d.verdict)] += sibling ? 0 : 1;
    std::vector<int> ours, theirs;
    for (const Key k : s.casters) ours.push_back(sc.ids.at(k));
    for (const auto& [id, k] : v.out) theirs.push_back(id);
    const std::set<int> a(ours.begin(), ours.end()), b(theirs.begin(), theirs.end());
    u32 missing = 0, extra = 0;
    for (const int id : b) if (!a.count(id)) ++missing, ++t.missing_why[id < 0 ? "not_a_member" : why[id]];
    for (const int id : a) extra += b.count(id) ? 0 : 1;
    if (sibling) {
        ++t.sib_views, t.sib_missing += missing, t.sib_extra += extra, t.sib_engine += u32(theirs.size()), t.sib_exact += missing + extra == 0;
    } else {
        ++t.views, t.missing += missing, t.extra += extra, t.selected += u32(ours.size()), t.engine += u32(theirs.size()), t.ties += s.exact_ties;
        const bool same = missing == 0 && extra == 0;
        t.exact_set += same, t.exact_order += same && ours == theirs;
        if (same && ours != theirs) { // an order difference is explained only where the engine's own keys are equal
            std::map<int, float> key_of(v.out.begin(), v.out.end());
            for (std::size_t i = 0; i < ours.size(); ++i) {
                const float x = key_of[ours[i]], y = key_of[theirs[i]];
                if (x != y) ++t.order_diff, t.order_rel = std::max(t.order_rel, double(std::fabs(x - y)) / std::fabs(double(y)));
            }
        }
        if (!same) std::printf("%s: engine %zu, ours %zu, missing %u, extra %u\n", v.name.c_str(), theirs.size(), ours.size(), missing, extra);
        ComparePolicy(v, t);
    }
    CountBlockers(v, Layer::Strict, t.strict);
    CountBlockers(v, Layer::Inputs, t.inputs);
    CountBlockers(v, Layer::NotPacked, t.not_packed);
}
void Print(const char* title, const Totals::Blocked& b) {
    std::printf("%s: %u views, complete %u, sections planned %u\n", title, b.views, b.complete, b.planned);
    for (const auto& [n, c] : b.why) std::printf("  %6u sections in %2u views  %s\n", c.first, c.second, n.c_str());
}
} // namespace
int main(int argc, char** argv) {
    if (argc != 2) return std::fprintf(stderr, "usage: replay FIXTURE_DIR\n"), 2;
    std::vector<std::filesystem::path> files;
    for (const auto& e : std::filesystem::directory_iterator(argv[1])) if (e.path().filename().string().starts_with("view_")) files.push_back(e.path());
    std::sort(files.begin(), files.end());
    Totals t;
    for (const auto& f : files) Run(Load(f), t);
    std::printf("\nSELECTION views %u, refused %u, same set %u, same order %u | engine casters %u, ours %u, missing %u, extra %u | exact ties %u, order differences not covered by equal engine keys %u (largest key difference, relative: %.3g)\n",
                t.views, t.refused, t.exact_set, t.exact_order, t.engine, t.selected, t.missing, t.extra, t.ties, t.order_diff, t.order_rel);
    std::printf("SIBLING LIGHT (occluder planes not captured: ours may have more, never fewer) views %u, same set %u | engine casters %u, missing %u, extra %u\n",
                t.sib_views, t.sib_exact, t.sib_engine, t.sib_missing, t.sib_extra);
    std::printf("PLANES derived against the engine's: largest difference %.3g (normals absolute, distance relative)\n", t.plane_max);
    for (const auto& [n, c] : t.verdicts) std::printf("  verdict %-24s %u\n", n.c_str(), c);
    for (const auto& [n, c] : t.missing_why) std::printf("  engine-only, our verdict %-24s %u\n", n.c_str(), c);
    std::printf("SECTION POLICY against the described draws: views %u, same sections %u, same order %u | sections engine %u, ours %u | culling differs %u, program or range differs %u | group draws %u, differing %u\n",
                t.pol_views, t.pol_equal, t.pol_order, t.pol_engine, t.pol_ours, t.pol_cull, t.pol_program, t.pol_groups, t.pol_group);
    std::printf("  ours only: %u skipped by the engine's occlusion queries (the object allows it), %u unexplained | engine only: %u | packed meshes that allow queries: %u\n",
                t.pol_query, t.pol_extra, t.pol_absent, t.packed_query);
    for (const auto& [n, c] : t.pol_variant) std::printf("  variant %s: %u sections compared\n", n.c_str(), c);
    Print("STRICT (captured or proven facts only)", t.strict);
    Print("INPUTS (the same facts; the live inputs a section names are present)", t.inputs);
    Print("INPUTS + named assumption (never drawn and query-skippable: not a packed mesh)", t.not_packed);
    return t.missing + t.extra + t.refused + t.sib_missing + t.order_diff == 0 && t.pol_extra + t.pol_absent + t.packed_query == 0 && t.pol_cull + t.pol_program + t.pol_group == 0 ? 0 : 1;
}
