// SPDX-License-Identifier: GPL-2.0-or-later
// The persistent geometry scene on facts made by hand: the changes a captured cave does not show (a model replaced, a program that comes late, a ring that
// steps, a body out of sight). Against the capture: tests/scene_replay/gbuffer.cpp.
#include <cstdio>
#include <functional>
#include "geometry_live/plan.h"
#include "geometry_live/colour.h"
#include "render_core/takeover.h"

using namespace geometry;
using namespace geometry::live;
static int g_checks, g_failed;
#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_failed; std::printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

namespace {
constexpr Mat44 One{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
constexpr u64 Wall = 0x100, Crowd = 0x200, WallModel = 0x1000, OtherModel = 0x2000, Stone = 0x3000, Group = 0x4000;
struct World {
    Facts f;
    Mirror m;
    u32 known{1}; ///< programs the backend has
    Catalogue programs{[this](const ProgramName& p, bool, bool) { return p.vertex != 0 && p.vertex <= known ? p.vertex - 1 : NoProgram; }, 1};
    BodyFact Body(u64 id, u64 model, float z, u64 group = 0) {
        BodyFact b;
        ObjectFact& o = b.object;
        o.id = id, o.model = model, o.group = group, o.state_low = 1, o.component = o.component_active = true, o.box = {-1, -1, z - 1, 0, 1, 1, z + 1, 1}, o.world = One, o.world[14] = z, b.previous_world = o.world;
        o.sections = {{id + 1, Stone, 0, 4}}, b.programs = {{{1, 7}, {}}};
        return b;
    }
    World() {
        Camera& c = f.camera;
        const float n = 0.1f, far = 1000.f;
        c.projection = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, far / (far - n), 1, 0, 0, -n * far / (far - n), 0};
        c.view = One, c.clip = c.previous_clip = c.cull_clip = c.projection, c.eye = c.previous_eye = {0, 0, 0, 1};
        f.bodies = {Body(Wall, WallModel, 10), Body(Crowd, WallModel, 20, Group)};
        f.models[WallModel] = {true, {0x10000, 320, 4}, {0x20000, 24, 2}, {}}, f.models[OtherModel] = {true, {0x30000, 640, 4}, {0x40000, 48, 2}, {}};
        f.surfaces[Stone].values.constants = Published(160, 3), f.surfaces[Stone].textures[0] = 77;
        f.clusters[Group] = {5, {0x50000, 64, 4}, {0x60000, 64, 64}, {0x70000, 64, 64}, {0x80000, 216, 4}, {}, Published(64, 1)};
    }
    std::optional<Refusal> Next() { return ++f.frame, m.Sync(f, programs, 320, 180); }
    const BodyRec* Of(u64 id) const {
        for (const auto& [k, x] : m.Get().bodies) if (x == id) return m.Get().frame.Get<BodyRec>(k);
        return nullptr;
    }
    const ModelRec* ModelOf(u64 id) const { const BodyRec* b = Of(id); return b != nullptr ? m.Get().frame.Get<ModelRec>(b->placed.mesh) : nullptr; }
    u64 At(const Key& k) const { const auto it = m.Get().buffers.find(k); return it != m.Get().buffers.end() ? it->second.address : 0; }
};
void EditsOnlyWhatChanged() {
    World w;
    CHECK(!w.Next());
    const auto first = w.m.Last();
    CHECK(first.bodies == 2 && first.models == 2 && first.surfaces == 1 && first.clusters == 1);
    const SceneFrame held = w.m.Get().frame;
    CHECK(!w.Next());
    const auto& e = w.m.Last();
    CHECK(e.bodies + e.models + e.surfaces + e.clusters + e.resources + e.removed == 0);
    w.f.bodies[0].object.model = OtherModel; // another model under the same sections
    CHECK(!w.Next() && e.models == 1 && w.At(w.ModelOf(Wall)->vertices) == 0x30000);
    w.f.models[OtherModel].vertices.address = 0x31000; // ... and that one's buffer replaced
    CHECK(!w.Next() && e.models == 1 && e.bodies == 0 && w.At(w.ModelOf(Wall)->vertices) == 0x31000);
    w.f.surfaces[Stone].values.constants[9] = 4;
    CHECK(!w.Next() && e.surfaces == 1 && e.models == 0 && e.bodies == 0);
    w.f.bodies[0].object.world[12] = 1;
    CHECK(!w.Next() && e.bodies == 1 && w.Of(Wall)->world[12] == 1 && w.Of(Wall)->previous_world[12] == 0);
    w.f.bodies[0].previous_world[12] = 1; // it stands still again
    CHECK(!w.Next() && e.bodies == 1 && w.Of(Wall)->previous_world[12] == 1);
    const ModelRec* before = nullptr;
    held.ForEach<ModelRec>([&](Key, const ModelRec& r) { if (before == nullptr) before = &r; });
    CHECK(before != nullptr && w.At(before->vertices) == 0x10000); // (a frame handed out earlier never sees an edit)
}
void RingsStep() {
    World w;
    CHECK(!w.Next());
    const auto* r = w.m.RingOf(Group);
    CHECK(r != nullptr && w.At(r->records) == 0x60000 && w.At(r->previous) == 0x70000 && w.m.RingOf(1) == nullptr);
    const u64 storage = w.m.Get().table.Find(r->records)->storage;
    ClusterFact& c = w.f.clusters[Group];
    std::swap(c.records, c.previous_records);
    CHECK(!w.Next() && w.m.Last().clusters == 1 && w.At(r->records) == 0x70000 && w.At(r->previous) == 0x60000);
    const ResourceState* s = w.m.Get().table.Find(r->records);
    CHECK(s->storage == storage + 1 && s->lease->base == 0x70000); // (the same resource in another place)
}
void OutOfSight() {
    World w;
    u32 seen = 0;
    w.f.camera.occluders.clear();
    CHECK(!MarkSeen(w.f, seen) && seen == 2 && !w.Next() && w.ModelOf(Wall) != nullptr);
    w.f.bodies[0].object.box = {-1, -1, -30, 0, 1, 1, -20, 1}; // behind the camera
    CHECK(!MarkSeen(w.f, seen) && seen == 1 && !w.f.bodies[0].object.detailed && !w.Next());
    CHECK(w.Of(Wall) != nullptr && w.ModelOf(Wall) == nullptr); // (known, and impossible to draw with what it was)
    w.f.bodies[0].object.box = {-1, -1, 9, 0, 1, 1, 11, 1};
    CHECK(!MarkSeen(w.f, seen) && seen == 2 && !w.Next() && w.ModelOf(Wall) != nullptr && w.m.Last().models == 0);
    const Mat44 ahead = w.f.camera.cull_clip;
    for (const u32 i : {0u, 1u, 2u, 3u, 8u, 9u, 10u, 11u}) w.f.camera.cull_clip[i] = -ahead[i]; // the camera turns round, the bodies stay as they are (a group is the GPU's to cull)
    CHECK(!MarkSeen(w.f, seen) && seen == 1 && !w.Next() && w.ModelOf(Wall) == nullptr && w.ModelOf(Crowd) != nullptr && w.m.Last().bodies == 1);
    w.f.camera.cull_clip = ahead;
    CHECK(!MarkSeen(w.f, seen) && seen == 2 && !w.Next() && w.ModelOf(Wall) != nullptr && w.m.Last().bodies == 1);
    w.f.camera.cull_clip = {};
    const auto no = MarkSeen(w.f, seen);
    CHECK(no && std::string{CodeName(no->code)} == "no_camera");
}
void LatePrograms() {
    World w;
    w.known = 0;
    CHECK(!w.Next() && w.ModelOf(Wall)->sections[0].colour == NoProgram);
    w.known = 1;
    CHECK(!w.Next() && w.m.Last().models == 0); // (not asked again while the backend says nothing is new)
    ++w.programs.edition;
    CHECK(!w.Next() && w.m.Last().models == 2 && w.ModelOf(Wall)->sections[0].colour == 0);
}
void ComeAndGo() {
    World w;
    CHECK(!w.Next());
    const u64 wall = w.Of(Wall)->rank, crowd = w.Of(Crowd)->rank;
    CHECK(wall < crowd);
    const BodyFact gone = w.f.bodies[0];
    w.f.bodies.erase(w.f.bodies.begin());
    CHECK(!w.Next() && w.m.Last().removed == 1 && w.Of(Wall) == nullptr && w.Of(Crowd)->rank == crowd);
    w.f.bodies.push_back(w.Body(0x300, WallModel, 10)), w.f.bodies.push_back(gone);
    CHECK(!w.Next() && w.Of(0x300)->rank > crowd && w.Of(Wall)->rank > w.Of(0x300)->rank); // (a freed place in the store does not decide the order)
    w.f.bodies.push_back(gone);
    CHECK(w.Next().has_value()); // twice in the list
    w.f.bodies.pop_back();
    CHECK(!w.Next() && w.m.Last().bodies == 3); // (from nothing again)
    w.f.list_owner = 2;
    CHECK(w.Next().has_value());
    w.f.list_owner = 1;
    CHECK(!w.Next());
    --w.f.frame;
    CHECK(w.m.Sync(w.f, w.programs, 320, 180).has_value()); // a frame that is not later
}
void SortedEvidence() {
    World w;
    CHECK(!w.Next());
    Planned p;
    p.generation=w.m.Generation();
    p.sections={{10,Stone,0,3,7,Cull::None},{11,Stone,3,3,7,Cull::None},
                {12,Stone,6,3,8,Cull::Back},{13,Stone,9,3,7,Cull::None}};
    ForwardProof proof;
    proof.Observe(p);
    for (unsigned i=0;i<12;++i) {
        std::swap(p.sections[0],p.sections[1]);
        CHECK(!proof.Ready());
        proof.Observe(p);
        ++proof.equal;
    }
    proof.controls=4;
    CHECK(!proof.Ready());
    proof.controls=5;
    CHECK(proof.Ready());
    const auto original=p.sections;
    for (int i=0;i<7;++i) {
        auto& x=p.sections.front();
        if (i==0) ++x.material;
        if (i==1) ++x.program;
        if (i==2) x.cull=Cull::Back;
        if (i==3) ++x.first;
        if (i==4) ++x.count;
        if (i==5) x=p.sections[1];
        if (i==6) std::swap(x,p.sections.back()); // same material but across another program
        CHECK(!proof.Same(p));
        p.sections=original;
    }
    CHECK(!w.Next() && w.m.Generation()==p.generation);
    Planned next;
    next.generation=std::make_shared<const u8>(0);
    next.sections=p.sections;
    proof.Observe(next);
    CHECK(!proof.Ready() && !proof.Same(p) && proof.equal==0 && proof.controls==0);
}
void StartsAgain() {
    World w;
    std::shared_ptr<const u8> generation;
    for (u32 i = 0; i < 9000; ++i) {
        w.f.surfaces[Stone].textures[0] = 1000 + i;
        if (w.Next()) { CHECK(false); return; }
        if (!generation) generation=w.m.Generation();
        if (w.m.Last().resets != 0) { CHECK(generation!=w.m.Generation()); CHECK(i > 8000 && w.m.Last().bodies == 2 && w.m.Get().frame.Get<SurfaceRec>(w.ModelOf(Wall)->sections[0].surface)->textures[0].valid()); return; }
    }
    CHECK(false);
}
/// A body planned once in some shape can be planned again in it: so nothing that can refuse a plan may leave every shape as it was
void ShapesDecide() {
    World base;
    Shelf shelf;
    ProgramRec solid{}, crowd{};
    solid.has_pixel = true, solid.vertex.buffers = {{BufferKind::Constants, 0}, {BufferKind::Constants, 1}, {BufferKind::Constants, 2}, {BufferKind::Stream, 0}, {BufferKind::Stream, 40}}, solid.pixel.images = {0, 24}, solid.pixel.buffers = {{BufferKind::Constants, 12}};
    crowd = solid, crowd.instanced = true, crowd.vertex.buffers = {{BufferKind::Constants, 0}, {BufferKind::Constants, 8}, {BufferKind::Stream, 80}, {BufferKind::Stream, 81}, {BufferKind::Stream, 82}, {BufferKind::Stream, 83}}, crowd.vertex.images = {66};
    ProgramRec skinned = solid;
    skinned.vertex.buffers.push_back({BufferKind::Stream, 88}), skinned.vertex.buffers.push_back({BufferKind::Constants, 3}), skinned.pixel.images.push_back(10), skinned.pixel.images.push_back(55);
    shelf.records = {solid, crowd, skinned}, shelf.edition = 1;
    for (const bool coloured : {false, true}) shelf.numbers[{{1, 7}, false, coloured}] = 0, shelf.numbers[{{1, 7}, true, coloured}] = 1, shelf.numbers[{{2, 7}, false, coloured}] = 2;
    static constexpr u64 Man = 0x500, Skin = 0x3100, Pose = 0x1100;
    const auto whole = [&](World& w) {
        Facts& f = w.f;
        for (BodyFact& b : f.bodies) b.programs = {{{1, 7}, {1, 7}}};
        for (auto& [id, m] : f.models) m.streams[0] = {0x90000 + id, 64, 4};
        SurfaceRec& s = f.surfaces[Stone].values;
        s.has_set = true, s.set_stages = 1, f.surfaces[Stone].set.fill(88), f.surfaces[Stone].vertex_textures = {99};
        f.clusters[Group].views = {{0xa0000, 64, 4}};
        BodyFact man = w.Body(Man, WallModel, 15);
        man.object.path = man.object.state_high = 1, man.object.skin_ready = true, man.previous_pose = Pose, man.object.sections[0].material = Skin, man.programs = {{{2, 7}, {2, 7}}};
        f.bodies.push_back(man), f.models[Pose] = f.models[WallModel];
        f.surfaces[Skin] = f.surfaces[Stone], f.surfaces[Skin].values.second = Published(160, 5), f.surfaces[Skin].more[0] = 5, f.surfaces[Skin].extra = {6};
        f.camera.flags = 0;
    };
    const auto shapes = [](Facts& f) {
        std::vector<u64> all;
        for (auto& [id, s] : f.surfaces) s.shape = ShapeOf(s);
        for (const BodyFact& b : f.bodies) all.push_back(StandingOf(b, f).shape);
        return all;
    };
    const auto plan = [&](World& w) {
        Mirror m;
        Planned out;
        ++w.f.frame;
        return MakePlan(w.f, m, shelf, 320, 180, nullptr, 0, out);
    };
    whole(base);
    const auto before = shapes(base.f);
    const std::string good = plan(base);
    CHECK(good.empty());
    // An unknown program must refuse the entire view. Look up the exact
    // role again on publication, even when only the catalogue has changed.
    for (const bool cluster_depth : {false, true}) {
        World w;
        whole(w);
        Shelf online = shelf;
        const auto key = std::tuple{ProgramName{1, 7}, cluster_depth, !cluster_depth};
        CHECK(online.numbers.erase(key) == 1);
        PlanTimes times;
        Mirror mirror;
        auto step = [&]() {
            ++w.f.frame;
            Planned out;
            auto why = MakePlan(w.f, mirror, online, 320, 180, nullptr, 0, out, &times);
            if (!why.empty()) CHECK(out.ours[0].commands.empty() && out.ours[1].commands.empty());
            return why;
        };
        CHECK(step() == "no_program: section 0");
        ++online.edition; // unrelated program added
        CHECK(step() == "no_program: section 0");
        online.numbers.emplace(key, shelf.numbers.at(key));
        ++online.edition;
        CHECK(step().empty());
        auto& programs = w.f.bodies[cluster_depth ? 1 : 0].programs[0];
        auto& pair = cluster_depth ? programs.depth : programs.colour;
        pair = {};
        CHECK(step() == "no_program: section 0");
        pair = {1, 7};
        CHECK(step().empty());
    }
    u32 seen = 0;
    CHECK(!MarkSeen(base.f, seen) && seen == 3); // (all three are in the plan: a change of one nobody sees would prove nothing)
    if (!good.empty()) std::printf("  %s\n", good.c_str());
    CHECK(StandingOf(base.f.bodies[0], base.f).ours && !StandingOf(base.f.bodies[1], base.f).ours && StandingOf(base.f.bodies[2], base.f).ours); // (a group feeds other passes)
    using Change = std::function<void(Facts&)>;
    const auto body = [](u32 i, auto fn) -> Change { return [=](Facts& f) { fn(f.bodies[i]); }; };
    const auto surface = [](u64 id, auto fn) -> Change { return [=](Facts& f) { fn(f.surfaces[id]); }; };
    const std::vector<std::pair<const char*, Change>> breaks{
        {"another material kind", surface(Stone, [](SurfaceFact& s) { s.values.code = 4; })}, {"no constants", surface(Stone, [](SurfaceFact& s) { s.values.constants.clear(); })}, {"no second constants", surface(Skin, [](SurfaceFact& s) { s.values.second.clear(); })},
        {"no texture", surface(Stone, [](SurfaceFact& s) { s.textures[0] = 0; })}, {"no further texture", surface(Skin, [](SurfaceFact& s) { s.more[0] = 0; })}, {"no extra", surface(Skin, [](SurfaceFact& s) { s.extra.clear(); })},
        {"no parameter set", surface(Stone, [](SurfaceFact& s) { s.values.has_set = false; })}, {"the set at another stage", surface(Stone, [](SurfaceFact& s) { s.values.set_stages = 2; })}, {"a hole in the set", surface(Stone, [](SurfaceFact& s) { s.set[0] = 0; })},
        {"no vertex texture", surface(Stone, [](SurfaceFact& s) { s.vertex_textures = {0}; })}, {"no surface", [](Facts& f) { f.surfaces.erase(Stone); }},
        {"a program nobody has", body(0, [](BodyFact& b) { b.programs[0].colour.vertex = 9; })}, {"a depth program nobody has", body(1, [](BodyFact& b) { b.programs[0].depth.vertex = 9; })}, {"programs of another kind", body(0, [](BodyFact& b) { b.programs[0].colour.vertex = 2; })},
        {"detail lists", body(0, [](BodyFact& b) { b.object.detail_lists = true; })}, {"a special entry", body(0, [](BodyFact& b) { b.object.source = true; })}, {"no previous pose", body(2, [](BodyFact& b) { b.previous_pose = 0; })},
        {"no model", body(0, [](BodyFact& b) { b.object.model = 1; })}, {"no render data", [](Facts& f) { f.models[WallModel].render_data = false; }}, {"no vertices", [](Facts& f) { f.models[WallModel].vertices = {}; }}, {"no stream", [](Facts& f) { f.models[WallModel].streams[0] = {}; }},
        {"no indices", [](Facts& f) { f.models[WallModel].indices.bytes = 0; }}, {"no group", [](Facts& f) { f.clusters.erase(Group); }}, {"no list of the group", [](Facts& f) { f.clusters[Group].kept = {}; }}, {"no records", [](Facts& f) { f.clusters[Group].records = {}; }},
        {"no previous records", [](Facts& f) { f.clusters[Group].previous_records = {}; }}, {"no view of the group", [](Facts& f) { f.clusters[Group].views.clear(); }}, {"no parameters of the group", [](Facts& f) { f.clusters[Group].parameters.clear(); }},
        {"a group that has none", body(0, [](BodyFact& b) { b.object.group = 0x4001; })},
    };
    for (const auto& [name, change] : breaks) {
        World w;
        whole(w), change(w.f);
        const auto after = shapes(w.f);
        const std::string why = plan(w);
        if (why.empty()) std::printf("  note: \"%s\" refuses nothing\n", name);
        const bool told = after != before;
        if (!told) std::printf("  \"%s\" (%s) leaves every shape as it was\n", name, why.c_str());
        CHECK(told && !why.empty());
    }
    // what moves every frame decides nothing: the game's preparation must not come back for it
    const std::vector<Change> still{body(0, [](BodyFact& b) { b.object.world[12] = 3, b.previous_world[12] = 2, b.tag = 1, b.mark = 2; }), surface(Stone, [](SurfaceFact& s) { s.values.constants[3] = 9, s.textures[0] = 78, s.values.parameters[2] = 4; }),
                                    [](Facts& f) { f.models[Pose].vertices.address += 64, f.clusters[Group].records.address += 64; }};
    for (const Change& change : still) {
        World w;
        whole(w), change(w.f);
        CHECK(shapes(w.f) == before && plan(w).empty());
    }
    // what other passes read stays prepared
    const std::vector<Change> shared{body(0, [](BodyFact& b) { b.object.material_override = true; }), body(0, [](BodyFact& b) { b.object.flags = 0x20; }), surface(Stone, [](SurfaceFact& s) { s.values.code = 2; }), surface(Stone, [](SurfaceFact& s) { s.values.code = 1; }),
                                     surface(Stone, [](SurfaceFact& s) { s.values.code = 3; }), surface(Stone, [](SurfaceFact& s) { s.values.flags = 0x800; }), surface(Stone, [](SurfaceFact& s) { s.values.flags = 0x200; }),
                                     [](Facts& f) { // one section of glass before one of stone, and the other way round
                                         f.surfaces[0x3200] = f.surfaces[Stone], f.surfaces[0x3200].values.code = 1;
                                         auto& s = f.bodies[0].object.sections;
                                         s.insert(s.begin(), s[0]), s[0].material = 0x3200, f.bodies[0].programs.push_back(f.bodies[0].programs[0]);
                                     },
                                     [](Facts& f) {
                                         f.surfaces[0x3200] = f.surfaces[Stone], f.surfaces[0x3200].values.code = 1;
                                         auto& s = f.bodies[0].object.sections;
                                         s.push_back(s[0]), s[1].material = 0x3200, f.bodies[0].programs.push_back(f.bodies[0].programs[0]);
                                     }};
    for (const Change& change : shared) {
        World w;
        whole(w), change(w.f), shapes(w.f);
        CHECK(!StandingOf(w.f.bodies[0], w.f).ours);
    }
}
void WhoPrepares() {
    struct Known { int as; bool prepare; };
    const std::unordered_map<u64, Known> known{{1, {10, false}}, {2, {20, true}}, {3, {30, false}}, {4, {40, false}}, {5, {50, true}}};
    std::vector<u32> rest, left;
    const auto ask = [&](const std::vector<u64>& list, int off = 0) { return render::Ask(known, static_cast<u32>(list.size()), [&](u32 i) { return list[i]; }, [](u32) {}, [&](u64 id) { return static_cast<int>(id) * 10 + (id == 3 ? off : 0); }, rest, left); };
    using V = std::vector<u32>;
    CHECK(ask({1, 2, 3, 4, 5}).AllKnown() && rest == V({1, 4}) && left == V({0, 2, 3}));
    render::KeepLast(rest, left);
    CHECK(rest == V({1, 3, 4}) && left == V({0, 2})); // (the list's order is kept)
    CHECK(ask({1}).AllKnown());
    render::KeepLast(rest, left);
    CHECK(rest == V({0}) && left.empty());
    CHECK(ask({2, 5}).AllKnown());
    render::KeepLast(rest, left);
    CHECK(rest == V({0, 1}) && left.empty());
    CHECK(ask({5, 1}).AllKnown());
    render::KeepLast(rest, left);
    CHECK(rest == V({0, 1}) && left.empty());
    const auto a = ask({1, 9, 3}, 1);
    CHECK(a.fresh == 1 && a.changed == 1 && !a.AllKnown());
    CHECK(ask({}).AllKnown() && rest.empty() && left.empty());
}
void FirstColour() {
    ObjectFact o;
    SurfaceRec s;
    const ColourKey expected{15, 0x10000100, 67, 0};
    const ProgramName good{9, 12};
    ColourChoices index;
    CHECK(SolidColour(o, s, 15, 0x10043, true, false) == expected);
    CHECK(SolidColour(o, s, 15, 67, false, false) != expected);
    CHECK(SolidColour(o, s, 15, 67, true, true) != expected);
    const auto allowed = [&] { return SolidColour(o, s, 15, 67, true, false).has_value(); };
    o.group = 1; CHECK(!allowed()); o.group = 0;
    const auto posed = [&] { return SolidColour(o, s, 15, 64, false, false, 0, true); };
    CHECK(!posed());
    o.path = 1;
    CHECK(!allowed());
    const ColourKey secondary{15, 0x90000000, 64, 0};
    CHECK(posed() == secondary);
    index.See(secondary, good);
    CHECK(index.Lookup({15, 0x10000000, 64, 0}) == ProgramName{});
    o.path = 2;
    CHECK(!posed() && !allowed());
    o.path = 0;
    o.flags = 1; CHECK(!allowed()); o.flags = 0;
    o.source = true; CHECK(!allowed()); o.source = false;
    o.material_override = true; CHECK(!allowed()); o.material_override = false;
    constexpr auto named = "CustomAlphaTest_GBuffer";
    const auto hash = ColourName([&](u32 i) { return static_cast<u8>(named[i]); });
    CHECK(hash == 0x41fb8c76u);
    CHECK(!ColourName([](u32) { return 0; }));
    CHECK(!ColourName([](u32) { return 255; }));
    CHECK(!ColourName([](u32) { return 'a'; }));
    CHECK(!SolidColour(o, s, 15, 67, true, false, 1));
    s.has_set = true;
    CHECK(!allowed());
    auto named_key = expected;
    named_key[3] = 0x41fb8c76u;
    CHECK(SolidColour(o, s, 15, 67, true, false, hash.value_or(0)) == named_key);
    index.See(named_key, good);
    CHECK(index.Lookup(expected) == ProgramName{});
    CHECK(index.Lookup(named_key) == good);
    s.has_set = false;
    s.code = 2; CHECK(!allowed()); s.code = 0;
    s.sub = 1; CHECK(!allowed()); s.sub = 0;
    s.flags = 0x200; CHECK(!allowed());
    index.See(expected, {0, 12});
    index.See(expected, {9, 0});
    CHECK(index.Lookup(expected) == ProgramName{});
    index.See(expected, good);
    index.See(expected, good);
    CHECK(index.Lookup(expected) == good);
    for (u32 i = 0; i < 4; ++i) {
        auto wrong = expected;
        wrong[i] ^= 1;
        CHECK(index.Lookup(wrong) == ProgramName{});
    }
    index.See(expected, {9, 13});
    index.See(expected, good);
    CHECK(index.Lookup(expected) == ProgramName{});
    CHECK(ColourChoices{}.Lookup(expected) == ProgramName{});
}
} // namespace

int main() {
    FirstColour();
    SortedEvidence();
    ShapesDecide(), WhoPrepares(), EditsOnlyWhatChanged(), RingsStep(), OutOfSight(), LatePrograms(), ComeAndGo(), StartsAgain();
    std::printf("%s persistent geometry scene: %d checks, %d failed\n", g_failed == 0 ? "PASS" : "FAIL", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
