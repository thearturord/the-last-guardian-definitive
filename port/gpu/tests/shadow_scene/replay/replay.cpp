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
    u32 lo{}, hi{}, f{}, d{}, d21c{}, d24{}, grp{}, go_inst{}, go_views{}, o18c{}, o188{}, src{}, matov{}, model_rd{}, o34{}, lods{}, base{}, grp40{};
    std::array<float, 8> box{};
    std::array<float, 16> world{};
    struct Prim { int mat{}; u32 first{}, tris{}, sub{}; };
    std::vector<Prim> prims;
};
struct Mat { u32 code{}, sub{}, flags{}, ro{}, own{}; };
struct Drawn { int mat{}; u32 first{}, tris{}, cull{}, vs{}, ps{}; };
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
    u32 occ_unknown{};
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
        if (word == "batches") s >> key >> v.owner40 >> key >> v.a40;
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
                {"model_rd", &o.model_rd}, {"o34", &o.o34}, {"lods", &o.lods}, {"base", &o.base}, {"grp40", &o.grp40}};
            while (s >> key) {
                if (key == "box") for (float& x : o.box) x = F(s);
                else if (key == "world") for (float& x : o.world) x = F(s);
                else s >> *f.at(key);
            }
        }
        else if (word == "prim") { int id; Obj::Prim p; s >> id >> p.mat >> p.first >> p.tris >> p.sub; v.objs.at(id).prims.push_back(p); }
        else if (word == "mat") { int id; s >> id; Mat& m = v.mats[id]; s >> key >> m.code >> key >> m.sub >> key >> m.flags >> key >> m.ro >> key >> m.own; }
        else if (word == "occ_unknown") s >> v.occ_unknown;
        else if (word == "draw") { Drawn d; s >> d.mat >> d.first >> d.tris >> d.cull >> d.vs >> d.ps; v.draws.push_back(d); }
        else if (word == "out") { int id; s >> id; v.out.emplace_back(id, F(s)); }
    }
    return v;
}
/// What the importer may take as known. Strict: captured or proven facts only. Policy: every input present, so only the planner's own choices are
/// compared with the engine's draws. Assumed: named assumptions (printed with the result), to see what else would stop a view.
enum class Layer { Strict, Policy, Assumed };
struct Totals {
    u32 views{}, refused{}, exact_set{}, exact_order{}, missing{}, extra{}, selected{}, engine{}, ties{}, order_diff{};
    u32 sib_views{}, sib_missing{}, sib_extra{}, sib_engine{}, sib_exact{};
    u32 pol_views{}, pol_equal{}, pol_ours{}, pol_engine{}, pol_order{}, pol_cull{}, pol_alpha{};
    double plane_max{};
    std::map<std::string, u32> verdicts, missing_why;
    struct Blocked { std::map<std::string, std::pair<u32, u32>> why; u32 views{}, complete{}, planned{}; } strict, assumed;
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
    for (const auto& [id, m] : v.mats) {
        MaterialRec r;
        r.alpha = (m.flags & 1) != 0 ? AlphaMode::Cutout : AlphaMode::Opaque; // (40,106 of 40,106 described draws)
        r.surface_code = m.code, r.surface_sub = m.sub, r.flags = m.flags, r.provenance = Provenance::EngineImport;
        // assumption M: the shared depth shader is used unless the material has its own shader object (+ 0x48) or a flag of 0x110. Seen on 15 materials only.
        if (layer == Layer::Policy) r.program = VertexProgram::SharedDepth;
        if (layer == Layer::Assumed) r.program = m.own != 0 || (m.flags & 0x110) != 0 ? VertexProgram::Custom : VertexProgram::SharedDepth;
        if (all) r.alpha_texture = resource, r.alpha_test = {0.5f, {1, 1, 0, 0}, 1};
        mats[id] = key(store.Create(r));
        sc.mats[mats[id]] = id;
    }
    for (const auto& [id, o] : v.objs) {
        MeshRec mesh;
        mesh.skinned = o.o34 == 1, mesh.render_data = o.model_rd != 0, mesh.provenance = Provenance::EngineImport;
        mesh.pose_frame = all ? stamp.frame : 0; // assumption P: the skinning pass published this frame's pose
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
            // assumption G: groups with inputs of their own (flag 0x800002, three views) are the facing cull with bent vertices; the others the sphere cull, rigid
            const bool fur = o.go_views != 0;
            if (layer == Layer::Policy) g.rule = GroupRule::Sphere, g.shape = GroupShape::Rigid, g.sections_share_instances = true;
            if (layer == Layer::Assumed) g.rule = fur ? GroupRule::SphereFacing : GroupRule::Sphere, g.shape = fur ? GroupShape::Swing : GroupShape::Rigid;
            if (all) g.records = g.list = g.args = resource, g.list_frame = stamp.frame, g.pass = 1;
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
void ComparePolicy(const View& v, Totals& t) {
    if (v.draws.empty()) return;
    Scene sc;
    Import(v, Layer::Policy, sc);
    const auto sel = Select(sc.snap, {.light = sc.light, .scheduled = true, .occluders_supplied = true, .occluders = v.occ});
    const auto pass = Describe(sc.snap, std::get<Selection>(sel), Target(v, sc));
    ++t.pol_views;
    if (!ok(pass)) {
        std::printf("%s: policy layer refused: %s\n", v.name.c_str(), std::get<Refusal>(pass).detail.c_str());
        return;
    }
    using Id = std::array<u32, 3>;
    std::multiset<Id> a, b;
    std::vector<Id> oa, ob;
    for (const Packet& p : std::get<Pass>(pass).packets) oa.push_back({u32(sc.mats.at(p.material)), p.first_index, p.index_count / 3});
    for (const Drawn& d : v.draws) ob.push_back({u32(d.mat), d.first, d.tris});
    a.insert(oa.begin(), oa.end()), b.insert(ob.begin(), ob.end());
    t.pol_ours += u32(oa.size()), t.pol_engine += u32(ob.size()), t.pol_equal += a == b, t.pol_order += oa == ob;
    std::map<Id, std::pair<bool, bool>> how; // two-sided, cutout
    for (const Packet& p : std::get<Pass>(pass).packets) how[{u32(sc.mats.at(p.material)), p.first_index, p.index_count / 3}] = {p.raster == 1, p.variant == DepthVariant::Cutout};
    for (const Drawn& d : v.draws) {
        const auto it = how.find({u32(d.mat), d.first, d.tris});
        if (it == how.end()) continue;
        t.pol_cull += it->second.first != (d.cull == 0);
        if (d.ps == 255 || d.ps == 259) t.pol_alpha += it->second.second != (d.ps == 259); // (the shared depth shaders; the material's own ones are not named)
    }
    if (a != b) {
        u32 only_a = 0, only_b = 0;
        for (const Id& i : a) only_a += a.count(i) > b.count(i);
        for (const Id& i : b) only_b += b.count(i) > a.count(i);
        std::printf("%s: sections ours %zu engine %zu, only ours %u, only engine %u\n", v.name.c_str(), oa.size(), ob.size(), only_a, only_b);
    }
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
            for (std::size_t i = 0; i < ours.size(); ++i) t.order_diff += key_of[ours[i]] != key_of[theirs[i]] ? 1 : 0;
        }
        if (!same) std::printf("%s: engine %zu, ours %zu, missing %u, extra %u\n", v.name.c_str(), theirs.size(), ours.size(), missing, extra);
        ComparePolicy(v, t);
    }
    CountBlockers(v, Layer::Strict, t.strict);
    CountBlockers(v, Layer::Assumed, t.assumed);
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
    std::printf("\nSELECTION views %u, refused %u, same set %u, same order %u | engine casters %u, ours %u, missing %u, extra %u | exact ties %u, order differences not covered by equal engine keys %u\n",
                t.views, t.refused, t.exact_set, t.exact_order, t.engine, t.selected, t.missing, t.extra, t.ties, t.order_diff);
    std::printf("SIBLING LIGHT (occluder planes not captured: ours may have more, never fewer) views %u, same set %u | engine casters %u, missing %u, extra %u\n",
                t.sib_views, t.sib_exact, t.sib_engine, t.sib_missing, t.sib_extra);
    std::printf("PLANES derived against the engine's: largest difference %.3g (normals absolute, distance relative)\n", t.plane_max);
    for (const auto& [n, c] : t.verdicts) std::printf("  verdict %-24s %u\n", n.c_str(), c);
    for (const auto& [n, c] : t.missing_why) std::printf("  engine-only, our verdict %-24s %u\n", n.c_str(), c);
    std::printf("SECTION POLICY against the described draws: views %u, same sections %u, same order %u | sections engine %u, ours %u | culling differs %u, alpha mode differs %u\n",
                t.pol_views, t.pol_equal, t.pol_order, t.pol_engine, t.pol_ours, t.pol_cull, t.pol_alpha);
    Print("STRICT (captured or proven facts only)", t.strict);
    Print("ASSUMED (M: which shader, P: pose published, G: group classes, buffers and textures present)", t.assumed);
    return t.missing + t.extra + t.refused + t.sib_missing + t.order_diff == 0 && t.pol_equal == t.pol_views && t.pol_cull + t.pol_alpha == 0 ? 0 : 1;
}
