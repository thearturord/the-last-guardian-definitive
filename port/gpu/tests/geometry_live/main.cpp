// SPDX-License-Identifier: GPL-2.0-or-later
// The persistent geometry scene on facts made by hand: the changes a captured cave does not show (a model replaced, a program that comes late, a ring that
// steps, a body out of sight). Against the capture: tests/scene_replay/gbuffer.cpp.
#include <cstdio>
#include "geometry_live/facts.h"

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
void StartsAgain() {
    World w;
    for (u32 i = 0; i < 9000; ++i) {
        w.f.surfaces[Stone].textures[0] = 1000 + i;
        if (w.Next()) { CHECK(false); return; }
        if (w.m.Last().resets != 0) { CHECK(i > 8000 && w.m.Last().bodies == 2 && w.m.Get().frame.Get<SurfaceRec>(w.ModelOf(Wall)->sections[0].surface)->textures[0].valid()); return; }
    }
    CHECK(false);
}
} // namespace

int main() {
    EditsOnlyWhatChanged(), RingsStep(), OutOfSight(), LatePrograms(), ComeAndGo(), StartsAgain();
    std::printf("%s persistent geometry scene: %d checks, %d failed\n", g_failed == 0 ? "PASS" : "FAIL", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
