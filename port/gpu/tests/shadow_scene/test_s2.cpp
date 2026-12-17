// SPDX-License-Identifier: GPL-2.0-or-later
// S2: the depth plan, the resource facts and the compiled pass.
#include <functional>
#include "fixture.h"

namespace shadow::test {
namespace {
void Constants() {
    // by hand: the cube light over an object moved by (1.5, 0.5, 0.5): clip = (x + 1.5, y + 0.5, (z + 5.5) / 2, 5)
    World w;
    w.Add(1);
    const Pass p = Ok(w.Plan(w.Seal()));
    CHECK(p.packets.size() == 1);
    CHECK(p.packets[0].clip_from_object == (std::array<float, 16>{1, 0, 0, 1.5f, 0, 1, 0, 0.5f, 0, 0, 0.5f, 2.75f, 0, 0, 0, 5}));
    CHECK(p.clear_depth == 1.f && p.viewport == (Viewport{0, 0, 2048, 2048}));
    // a turned object (world = (z, y, 3 - x)) under a perspective light (clip = (x, y, 2z - 2, z)): a transposed matrix cannot pass
    const Mat44 spot{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 2, 1, 0, 0, -2, 0};
    const Mat34 turn{0, 0, 1, 0, 0, 1, 0, 0, -1, 0, 0, 3};
    CHECK(policy::ClipFromObject(spot, turn) == (std::array<float, 16>{0, 0, 1, 0, 0, 1, 0, 0, -2, 0, 0, 4, -1, 0, 0, 3}));
}

void Sections() {
    // one object, several primitives in mesh order; nearest object first; every packet names its own range and material
    World w;
    MeshRec m = *w.store.Peek<MeshRec>(w.mesh);
    const auto material = [&](u32 code, u32 sub, u32 flags, AlphaMode a = AlphaMode::Opaque) { return Ok(w.store.Create(MaterialRec{a, {}, code, sub, flags, Provenance::Asset, VertexProgram::SharedDepth})); };
    const Key never = material(0, 0, 0x200), not_light = material(0, 0, 0x800), glass = material(2, 0, 0), second = material(0, 0, 0x2), blend_skipped = material(3, 0, 0, AlphaMode::Blend);
    m.sections = {{Topology::TriangleList, 0, 36, 0, w.opaque}, {Topology::TriangleList, 36, 6, 4, never}, {Topology::TriangleList, 42, 6, 4, not_light},
                  {Topology::TriangleList, 48, 6, 4, glass},    {Topology::TriangleList, 54, 12, -2, second}, {Topology::TriangleList, 66, 3, 0, blend_skipped}};
    CHECK(!w.store.Update(w.mesh, m));
    const Key far = w.Add(3), near = w.Add(1);
    const Pass p = Ok(w.Plan(w.Seal()));
    CHECK(p.packets.size() == 4 && p.packets[0].instance == near && p.packets[1].instance == near && p.packets[2].instance == far && p.packets[3].instance == far);
    CHECK(p.packets[0].section == 0 && p.packets[0].raster == 0 && p.packets[1].section == 4 && p.packets[1].raster == 1);
    CHECK(p.packets[1].first_index == 54 && p.packets[1].index_count == 12 && p.packets[1].base_vertex == -2);
    CHECK(p.skipped.size() == 8 && p.skipped[0].why == Skip::MaterialNeverDrawn && p.skipped[1].why == Skip::MaterialNotInLightViews &&
          p.skipped[2].why == Skip::SurfaceKind && p.skipped[3].why == Skip::SurfaceKind);
    // the engine's kind table (BuildBatches)
    CHECK(policy::SurfaceKind(0, 1) == 0 && policy::SurfaceKind(1, 0) == 3 && policy::SurfaceKind(2, 0) == 1 && policy::SurfaceKind(2, 5) == 2 &&
          policy::SurfaceKind(3, 0) == 4 && policy::SurfaceKind(4, 0) == 5 && policy::SurfaceKind(9, 0) == 0);
    // a single-list view draws the other surface kinds too (the blended one is then refused: its depth behaviour is not known)
    const Snapshot s = w.Seal();
    TargetLease single = w.Target(s);
    single.lists = ListMode::Single;
    CHECK(CodeOf(Describe(s, Ok(Select(s, w.View())), single)) == Code::UnknownMaterialMode);
}

render::Code PlanCode(const std::function<void(World&, InstanceRec&, MeshRec&, MaterialRec&)>& edit, const std::function<void(TargetLease&)>& target = {}) {
    World w;
    InstanceRec o = World::Object(w.mesh, 1);
    MeshRec m = *w.store.Peek<MeshRec>(w.mesh);
    MaterialRec a = *w.store.Peek<MaterialRec>(w.opaque);
    if (edit) edit(w, o, m, a);
    CHECK(!w.store.Update(w.mesh, m) && !w.store.Update(w.opaque, a));
    Ok(w.store.Create(o));
    const Snapshot s = w.Seal();
    TargetLease t = w.Target(s);
    if (target) target(t);
    return CodeOf(Describe(s, Ok(Select(s, w.View())), t));
}
void Refusals() {
    using W = World;
    using O = InstanceRec;
    using M = MeshRec;
    using A = MaterialRec;
    CHECK(PlanCode({}) == Code::Count);
    // features without an implementation: named, and only when the object would cast
    CHECK(PlanCode([](W&, O&, M&, A& a) { a.alpha = AlphaMode::Cutout; }) == Code::CutoutInputMissing);
    CHECK(PlanCode([](W&, O&, M&, A& a) { a.alpha = AlphaMode::Unknown; }) == Code::UnknownMaterialMode);
    CHECK(PlanCode([](W&, O&, M& m, A&) { m.skinned = true; }) == Code::PoseUnpublished);
    CHECK(PlanCode([](W&, O& o, M&, A&) { o.state_high = 1, o.skin_bounds_ready = true, o.bounds_frame = 1; }) == Code::PoseUnpublished);
    CHECK(PlanCode([](W&, O& o, M&, A&) { o.instance_group = true; }) == Code::MissingGroup);
    CHECK(PlanCode([](W&, O& o, M&, A&) { o.has_instance_source = true; }) == Code::InstanceSourceUnimplemented);
    CHECK(PlanCode([](W&, O& o, M&, A& a) { o.instance_group = true, a.flags = 0x800; }) == Code::Count); // excluded before it needs the feature
    CHECK(PlanCode([](W&, O& o, M&, A&) { o.flags = 0x20, o.has_instance_source = true; }) == Code::Count);
    CHECK(PlanCode([](W&, O& o, M&, A&) { o.material_override = true; }) == Code::Count);
    CHECK(PlanCode([](W&, O& o, M&, A&) { o.material_override = true; }, [](TargetLease& t) { t.lists = ListMode::Single; }) == Code::UnprovenFeature);
    // geometry
    CHECK(PlanCode([](W&, O&, M& m, A&) { m.render_data = false; }) == Code::MissingMesh);
    CHECK(PlanCode([](W&, O&, M& m, A&) { m.position = PositionFormat::Unknown; }) == Code::UnprovenFeature);
    CHECK(PlanCode([](W&, O&, M& m, A&) { m.index_bytes = 4; }) == Code::UnprovenFeature);
    CHECK(PlanCode([](W&, O&, M& m, A&) { m.sections[0].topology = Topology::TriangleStrip; }) == Code::UnprovenFeature);
    CHECK(PlanCode([](W&, O&, M& m, A&) { m.position_offset = 4; }) == Code::InvalidRange);
    CHECK(PlanCode([](W&, O&, M& m, A&) { m.sections[0].index_count = 0; }) == Code::InvalidRange);
    CHECK(PlanCode([](W&, O&, M& m, A&) { m.sections[0].index_count = 35; }) == Code::InvalidRange);
    CHECK(PlanCode([](W&, O&, M& m, A&) { m.sections[0].first_index = UINT32_MAX - 30; }) == Code::InvalidRange);
    CHECK(PlanCode([](W& w, O&, M& m, A&) { m.sections[0].material = Key{1, 99, 1, Kind::Material}, (void)w; }) == Code::MissingMaterial);
    CHECK(PlanCode([](W&, O& o, M&, A&) { o.mesh.generation = 7; }) == Code::MissingMesh);
    CHECK(PlanCode([](W&, O& o, M&, A&) { o.world = {}; }) == Code::InvalidRecord);
    CHECK(PlanCode([](W&, O& o, M&, A&) { o.world[0] = -1.f; }) == Code::Count); // mirrored: the pass's one winding rule applies to it as to any other
    CHECK(PlanCode({}, [](TargetLease& t) { t.depth.front = FrontFace::Unknown; }) == Code::UnprovenFeature);
    CHECK(PlanCode({}, [](TargetLease& t) { t.depth.front = FrontFace::Unknown, t.depth.raster[0].cull = CullMode::None; }) == Code::Count);
    // the target lease
    CHECK(PlanCode({}, [](TargetLease& t) { t.slot = 3; }) == Code::Count); // (any slot of the atlas)
    CHECK(PlanCode({}, [](TargetLease& t) { t.slot = AtlasSlots; }) == Code::NoSuchSlot);
    CHECK(PlanCode({}, [](TargetLease& t) { t.slot = ~0u; }) == Code::NoSuchSlot);
    CHECK(PlanCode({}, [](TargetLease& t) { t.cached = true; }) == Code::CachedLight);
    CHECK(PlanCode({}, [](TargetLease& t) { t.stamp.frame++; }) == Code::TargetMismatch);
    CHECK(PlanCode({}, [](TargetLease& t) { t.stamp.material++; }) == Code::TargetMismatch);
    CHECK(PlanCode({}, [](TargetLease& t) { t.light.generation++; }) == Code::TargetMismatch);
    CHECK(PlanCode({}, [](TargetLease& t) { t.atlas.generation++; }) == Code::TargetMismatch);                     // resized: another atlas generation
    CHECK(PlanCode({}, [](TargetLease& t) { t.provenance = Provenance::Unknown; }) == Code::NoTarget);
    CHECK(PlanCode({}, [](TargetLease& t) { t.depth.compare = CompareOp::Unknown; }) == Code::UnprovenFeature);
    CHECK(PlanCode({}, [](TargetLease& t) { t.depth.compare = CompareOp::Other; }) == Code::UnprovenFeature);
    CHECK(PlanCode({}, [](TargetLease& t) { t.depth.raster[1].cull = CullMode::Unknown; }) == Code::UnprovenFeature);
    CHECK(PlanCode({}, [](TargetLease& t) { t.lists = ListMode::Unknown; }) == Code::UnprovenFeature);
    // a selection of another frame
    World w;
    w.Add(1);
    const Snapshot s0 = w.Seal(), s1 = w.Seal();
    CHECK(CodeOf(Describe(s1, Ok(Select(s0, w.View())), w.Target(s1))) == Code::Stale);
}

struct Compiled {
    World w;
    Pass pass;
    ResourceTable table{{}};
    CompileOptions opt;
    Compiled() {
        w.Add(1), w.Add(2);
        const Snapshot s = w.Seal();
        pass = Ok(w.Plan(s));
        table = w.Resources(s);
    }
    ResourceState Of(Key k) const { return *table.Find(k); }
    render::Code Run() const { return CodeOf(Compile(pass, table, opt)); }
};
void Graph() {
    {
        const Compiled c;
        const Schedule s = Ok(Compile(c.pass, c.table, c.opt));
        // by hand: index 36 x 2 bytes at 0 (both draws, merged), the whole vertex buffer, the slot written; nothing to wait for; one span
        CHECK(s->uses.size() == 3 && s->waits.empty() && s->spans.size() == 1 && s->spans[0].first == 0 && s->spans[0].count == 2);
        CHECK(s->uses[0].resource == c.w.ib && s->uses[0].offset == 0 && s->uses[0].bytes == 72 && !s->uses[0].write);
        CHECK(s->uses[1].resource == c.w.vb && s->uses[1].bytes == 65536 && !s->uses[1].write);
        CHECK(s->uses[2].resource == c.w.atlas && s->uses[2].write && s->uses[2].bytes == 2048ull * 2048 * 4);
    }
    {
        // index ranges by hand: [108, 132) and [120, 144) bytes overlap into [108, 144); [200, 206) stays apart
        Compiled c;
        c.pass.packets.push_back(c.pass.packets[0]);
        c.pass.packets[0].first_index = 54, c.pass.packets[0].index_count = 12;
        c.pass.packets[1].first_index = 100, c.pass.packets[1].index_count = 3;
        c.pass.packets[2].first_index = 60, c.pass.packets[2].index_count = 12;
        const Schedule s = Ok(Compile(c.pass, c.table, c.opt));
        CHECK(s->uses.size() == 4 && s->uses[0].offset == 108 && s->uses[0].bytes == 36 && s->uses[1].offset == 200 && s->uses[1].bytes == 6);
    }
    const auto with = [](const std::function<void(Compiled&)>& edit) {
        Compiled c;
        edit(c);
        return c.Run();
    };
    const auto change = [&](Key World::*which, const std::function<void(ResourceState&)>& edit) {
        return with([&](Compiled& c) {
            ResourceState r = c.Of(c.w.*which);
            edit(r);
            c.table.Set(r);
        });
    };
    CHECK(with([](Compiled& c) { c.table = ResourceTable{c.pass.stamp}; }) == Code::MissingProducer);
    CHECK(with([](Compiled& c) { c.table = ResourceTable{{1, 2, 1}}; }) == Code::Stale);
    CHECK(with([](Compiled& c) { c.pass.packets[1].vertex_buffer.epoch = 2; }) == Code::WrongEpoch);
    CHECK(change(&World::vb, [](ResourceState& r) { r.provenance = Provenance::Unknown; }) == Code::MissingProducer);
    CHECK(change(&World::vb, [](ResourceState& r) { r.content = 0; }) == Code::MissingProducer);
    CHECK(change(&World::vb, [](ResourceState& r) { r.content = 9; }) == Code::Count);                              // new contents, same storage: fine
    CHECK(change(&World::vb, [](ResourceState& r) { r.storage = 2; }) == Code::StorageRenamedWithoutLease);         // renamed, old lease
    CHECK(change(&World::vb, [](ResourceState& r) { r.lease.reset(); }) == Code::StorageRenamedWithoutLease);
    CHECK(change(&World::ib, [](ResourceState& r) { r.lease = std::make_shared<Backing>(Backing{10, 0, 71, 1}); }) == Code::RangeOutOfLease);
    CHECK(change(&World::ib, [](ResourceState& r) { r.image = true; }) == Code::InvalidRecord);
    // writers: outside the graph, not declared, declared (a wait), this pass, behind this pass, a loop among the others, a missing ancestor
    CHECK(change(&World::vb, [](ResourceState& r) { r.ready = Readiness::Pending; }) == Code::PendingWriter);
    const auto pending = [&](u32 writer, std::vector<Node> others) {
        Compiled c;
        ResourceState r = c.Of(c.w.vb);
        r.ready = Readiness::Pending, r.writer = writer;
        c.table.Set(r);
        c.opt.others = std::move(others);
        return Compile(c.pass, c.table, c.opt);
    };
    CHECK(CodeOf(pending(5, {})) == Code::MissingWriter);
    CHECK(Ok(pending(5, {{5, {}}}))->waits == std::vector<u32>{5});
    CHECK(CodeOf(pending(1, {{5, {}}})) == Code::Cycle);
    CHECK(CodeOf(pending(5, {{5, {6}}, {6, {1}}})) == Code::Cycle);
    CHECK(CodeOf(pending(5, {{5, {6}}, {6, {5}}})) == Code::Cycle);
    CHECK(CodeOf(pending(5, {{5, {6}}})) == Code::MissingWriter);
    CHECK(ok(pending(5, {{5, {6, 7}}, {6, {7}}, {7, {}}}))); // a diamond is not a loop
    // aliasing with the cleared slot: a buffer, a sibling slot on the same storage, a sibling beside it
    CHECK(change(&World::vb, [](ResourceState& r) { r.lease = std::make_shared<Backing>(Backing{12, 4096, 65536, 1}); }) == Code::AliasConflict);
    const auto sibling = [&](u64 base) {
        return with([&](Compiled& c) { c.table.Set([&] {
                        ResourceState r = World::State(Key{1, 50, 1, Kind::Resource}, 12, 4096, true);
                        r.lease = std::make_shared<Backing>(Backing{12, base, 4096, 1});
                        return r;
                    }()); });
    };
    CHECK(sibling(0) == Code::AtlasOverlap && sibling(2048ull * 2048 * 4) == Code::Count);
    // spans: contiguous, complete, in order; an empty view still has the span that clears
    Compiled many;
    const Packet one = many.pass.packets[0];
    many.pass.packets.assign(10, one);
    many.opt.packets_per_span = 4;
    const Schedule s = Ok(Compile(many.pass, many.table, many.opt));
    CHECK(s->spans.size() == 3 && s->spans[1].first == 4 && s->spans[2].first == 8 && s->spans[2].count == 2);
    many.opt.packets_per_span = 5;
    CHECK(Ok(Compile(many.pass, many.table, many.opt))->spans.size() == 2);
    many.pass.packets.clear();
    const Schedule e = Ok(Compile(many.pass, many.table, many.opt));
    CHECK(e->spans.size() == 1 && e->spans[0].count == 0 && e->uses.size() == 1 && e->uses[0].write);
    // the schedule holds the storage after the table and the scene are gone
    std::weak_ptr<const Backing> held;
    Schedule late;
    {
        Compiled c;
        held = c.Of(c.w.vb).lease;
        late = Ok(Compile(c.pass, c.table, c.opt));
    }
    CHECK(!held.expired());
    late.reset();
    CHECK(held.expired());
}
} // namespace

void RunS2() {
    Constants();
    Sections();
    Refusals();
    Graph();
}
} // namespace shadow::test
