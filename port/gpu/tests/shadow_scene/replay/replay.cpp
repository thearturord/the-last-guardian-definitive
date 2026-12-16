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
#include "shadow_live/facts.h"

using namespace shadow;
using namespace shadow::live;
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
struct Totals {
    u32 views{}, refused{}, exact_set{}, exact_order{}, missing{}, extra{}, selected{}, engine{}, ties{}, order_diff{};
    u32 sib_views{}, sib_missing{}, sib_extra{}, sib_engine{}, sib_exact{};
    u32 pol_views{}, pol_equal{}, pol_ours{}, pol_engine{}, pol_order{}, pol_cull{}, pol_program{}, pol_group{}, pol_groups{}, pol_query{}, pol_extra{}, pol_absent{}, packed_query{};
    std::map<std::string, u32> pol_variant;
    double plane_max{}, order_rel{};
    std::map<std::string, u32> verdicts, missing_why;
    struct Blocked { std::map<std::string, std::pair<u32, u32>> why; u32 views{}, complete{}, planned{}; } strict, inputs, not_packed;
};
struct Replayed {
    ViewFacts facts;
    live::Scene s;
    std::map<Key, int> ids, mats;
    const Snapshot& snap = s.snap;
    const Key& light = s.light;
};
/// The captured facts as the live reader would hand them over, through the live conversion (shadow_live/facts.cpp)
void Import(const View& v, Layer layer, Replayed& sc) {
    const bool all = layer != Layer::Strict;
    const BufferFact any = all ? BufferFact{0x1000, 1u << 30, 32} : BufferFact{}; // (stands for a buffer the capture did not name)
    const float value = all ? 0.5f : std::numeric_limits<float>::quiet_NaN();
    ViewFacts& f = sc.facts;
    std::map<int, u32> own_program; // material -> its own vertex program (the live side learns it the same way: from a described draw)
    for (const auto& [id, o] : v.objs) {
        for (const auto& p : o.prims) if (p.vs != 0) own_program[p.mat] = p.vs;
    }
    for (const auto& [id, m] : v.mats) {
        MaterialFact& r = f.materials[u64(id) + 1];
        r.surface_code = m.code, r.surface_sub = m.sub, r.flags = m.flags, r.word_d0 = m.wd0, r.own_word = m.c28;
        r.texture = all ? 1 : 0;
        if (const auto it = own_program.find(id); it != own_program.end()) r.own_vertex_program = it->second;
        if (all) {
            r.constants.emplace().fill(0.5f);
            if (r.own_vertex_program == program::OwnCells) r.columns = 4; // (the count is a constant the census does not have)
        }
    }
    for (const auto& [id, o] : v.objs) {
        u32 mesh_program = 0; // (all primitives of a mesh share the fetch; a mesh the run never drew stays unknown)
        for (const auto& p : o.prims) mesh_program = p.vs != 0 ? p.vs : mesh_program;
        ModelFact& m = f.models[u64(id) + 1];
        m.render_data = o.model_rd != 0, m.vertices = any, m.indices = any, m.vertices.stride = 4;
        m.streams_known = mesh_program != 0 || (layer == Layer::NotPacked && (o.o3a & 1) != 0);
        m.streams.fill(any);
        m.At(Stream::PackedMatrices) = mesh_program == program::Packed ? BufferFact{0x1000, 1u << 30, 64} : BufferFact{};
        ObjectFact r;
        r.id = u64(id) + 1, r.model = r.id;
        r.state_low = o.lo, r.state_high = o.hi, r.flags = o.f, r.path = o.o34;
        r.component = o.d != 0, r.component_active = o.d21c != 0, r.component_bypass = (o.d24 & 0x10) != 0;
        std::copy(o.box.begin(), o.box.end(), r.box.begin()), std::copy(o.world.begin(), o.world.end(), r.world.begin());
        r.skin_ready = o.o18c != 0, r.skin_force = (o.o188 >> 31) != 0, r.source = o.src != 0, r.material_override = o.matov != 0;
        r.may_skip = (o.o3a & 1) != 0, r.base_vertex = o.base;
        for (const auto& p : o.prims) r.sections.push_back({0, p.mat >= 0 ? u64(p.mat) + 1 : 0, p.first, p.tris});
        if (o.grp != 0) {
            r.group = r.id;
            f.groups[r.group] = {o.go_inst, int(o.grp_cull), any, any, any};
        }
        f.objects.push_back(std::move(r));
    }
    f.eye = v.eye, f.clip_from_world = v.clip, f.slot = 0, f.pass = v.index + 1, f.occluders = v.occ;
    f.second_reference = value, f.sampler = all ? 1 : 0;
    if (v.owner40 != -1000) f.list_owner = v.owner40;
    if (v.a40 >= 0) f.view_bits = static_cast<u8>(v.a40);
    if (const auto bad = live::Import(f, sc.s)) std::fprintf(stderr, "%s: import refused: %s %s\n", v.name.c_str(), CodeName(bad->code), bad->detail.c_str()), std::exit(2);
    sc.snap.ForEach<InstanceRec>([&](Key k, const InstanceRec&) { sc.ids[k] = int(f.objects[sc.s.ObjectOf(k)].id) - 1; });
    for (const auto& [k, id] : sc.s.materials) sc.mats[k] = int(id) - 1;
}
const TargetLease& Target(const View&, const Replayed& sc) { return sc.s.target; }
void CountBlockers(const View& v, Layer layer, Totals::Blocked& b) {
    Replayed sc;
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
/// The engine's programs for a planned section, from the planner's own choice (own = the material's own program: which of the plain three is inherited)
bool Matches(const Packet& p, const Drawn& d, u32 material_flags) {
    using namespace program;
    const bool own = d.vs == OwnA || d.vs == OwnB || d.vs == OwnC || d.vs == OwnCells;
    switch (p.variant) {
    case DepthVariant::RigidOpaque: return d.vs == Plain && d.ps == PsNone;
    case DepthVariant::Cutout:
    case DepthVariant::CutoutCells:
        if (own) {
            const bool tested = (material_flags & 1) != 0;
            const bool ps = p.alpha_test.dither ? d.ps == PsDither || d.ps == PsDitherC : tested ? d.ps == PsFloor : d.ps == PsFloorOnlyA || d.ps == PsFloorOnlyB;
            return ps && (d.vs == OwnCells) == (p.variant == DepthVariant::CutoutCells) && (tested || p.alpha_test.reference == 0.f);
        }
        return p.variant == DepthVariant::Cutout && d.vs == (p.uv1_buffer.valid() ? AlphaUv1 : Alpha) && d.ps == PsAlpha;
    case DepthVariant::PackedOpaque: return d.vs == program::Packed && d.ps == PsNone;
    case DepthVariant::GroupCutout: return d.vs == GroupRigid && d.ps == PsAlpha;
    case DepthVariant::GroupBlendCutout: return d.vs == GroupBlend && d.ps == PsAlpha;
    default: return false;
    }
}
void ComparePolicy(const View& v, Totals& t) {
    if (v.draws.empty()) return;
    Replayed sc;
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
        t.pol_program += !Matches(p, d, sc.facts.materials.at(u64(d.mat) + 1).flags) || sc.mats.at(p.material) != d.mat || p.first_index != d.first || p.index_count != d.tris * 3;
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
    Replayed sc;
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
