// SPDX-License-Identifier: GPL-2.0-or-later
// S5: packed meshes, blended instances, the materials' own alpha tests, the second uv set. Each is compared with the same picture made of plain parts.
#include <cmath>
#include <functional>
#include "fixture.h"
#include "raster.h"

namespace shadow::test {
void RunS5();
namespace {
struct Bench : World {
    Key texture, extra[2], leaf, card;
    MeshRec shape;
    Bench() {
        texture = Ok(store.Create(ResourceRec{4096, Provenance::Asset}));
        for (Key& k : extra) k = Ok(store.Create(ResourceRec{4096, Provenance::Asset}));
        leaf = Ok(store.Create(Leaf()));
        shape = *store.Peek<MeshRec>(mesh);
        card = Ok(store.Create(shape));
    }
    MaterialRec Leaf() const {
        MaterialRec m;
        m.alpha = AlphaMode::Cutout, m.alpha_texture = texture, m.flags = 1, m.program = VertexProgram::SharedDepth, m.provenance = Provenance::Asset;
        m.alpha_test.reference = 0.5f, m.alpha_test.uv_transform = {1, 1, 0.5f, 0.5f}, m.alpha_test.sampler = 3; // (a fixture uv is the vertex's x, y in [-0.5, 0.5])
        return m;
    }
    MeshRec Card() const {
        MeshRec m = shape;
        m.sections[0].material = leaf, m.vertex_stride = 32, m.uv_offset = 24;
        return m;
    }
    ResourceTable Facts(const Snapshot& s) const {
        ResourceTable t = Resources(s);
        t.Set(State(texture, 23, 4096, true)), t.Set(State(extra[0], 24, 4096)), t.Set(State(extra[1], 25, 4096));
        return t;
    }
    Result<Pass> Small(const Snapshot& s) const {
        TargetLease t = Target(s);
        t.size = Raster::N, t.depth.raster[0].cull = CullMode::None;
        return Describe(s, Ok(Select(s, View())), t);
    }
    std::vector<float> Draw(Raster& r) {
        const Snapshot s = Seal();
        const Schedule plan = Ok(Compile(Ok(Small(s)), Facts(s), {}));
        Unit u{plan};
        CHECK(!u.Deliver(Ok(RecordSpan(plan, 0))) && !u.Commit(r, {1, atlas}));
        return r.depth;
    }
    render::Code Refused(const MeshRec& m, const MaterialRec& a) {
        CHECK(!store.Update(card, m) && !store.Update(leaf, a));
        return CodeOf(Small(Seal()));
    }
};
float Worst(const std::vector<float>& a, const std::vector<float>& b) {
    float w = 0;
    for (std::size_t i = 0; i < a.size(); ++i) w = std::max(w, std::fabs(a[i] - b[i]));
    return w;
}
auto Covered(const std::vector<float>& d) {
    return std::count_if(d.begin(), d.end(), [](float f) { return f < 1.f; });
}

void Packed() {
    // three placed copies merged into one mesh, against three plain objects
    const std::array<Vec3, 3> at = {Vec3{-2, 0, 0}, Vec3{1.5f, 1, -1}, Vec3{0, -2, 2}};
    Bench b;
    MeshRec m = b.shape;
    m.fetch = VertexFetch::Packed, m.packed_ids = b.extra[0], m.packed_matrices = b.extra[1];
    m.sections = {{Topology::TriangleList, 0, 36, 0, b.opaque}, {Topology::TriangleList, 0, 36, 8, b.opaque}, {Topology::TriangleList, 0, 36, 16, b.opaque}};
    CHECK(!b.store.Update(b.card, m));
    InstanceRec o = World::Object(b.card, 0);
    o.world = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    Ok(b.store.Create(o));
    Raster packed{CubeVertices, CubeIndices};
    for (u32 c = 0; c < 3; ++c) {
        // copy c turns a quarter about z by its rows (row vector * matrix: x goes to +y) and sits at at[c]
        packed.matrices[b.extra[1]].push_back({0, 1, 0, 0, -1, 0, 0, 0, 0, 0, 1 + float(c), 0, at[c][0], at[c][1], at[c][2], 1});
        for (u32 v = 0; v < 8; ++v) packed.ids[b.extra[0]].push_back(c << 22 | (7 - v)); // (the vertex order is the ids', not the buffer's)
    }
    const Snapshot s = b.Seal();
    const Pass p = Ok(b.Small(s));
    CHECK(p.packets.size() == 3 && p.packets[1].variant == DepthVariant::PackedOpaque && p.packets[1].base_vertex == 8);
    const Schedule plan = Ok(Compile(p, b.Facts(s), {}));
    for (const Key k : b.extra) CHECK(std::count_if(plan->uses.begin(), plan->uses.end(), [&](const Use& u) { return u.resource == k && u.stage == Stage::Vertex && u.bytes == 4096 && !u.write; }) == 1);
    const Chunk chunk = Ok(RecordSpan(plan, 0));
    CHECK(ToText(chunk.commands[0]) == "pipeline packed_opaque less_equal cull none bias 0 0 stride 12 at 0" && ToText(chunk.commands[3]) == "streams ids R4.1 matrices R5.1");
    const auto got = b.Draw(packed);
    { // the same streams with another vertex buffer are bound again: the vertices are read through them
        Pass two = p;
        two.packets[1].vertex_buffer = b.texture;
        ResourceTable facts = b.Facts(s);
        facts.Set(World::State(b.texture, 23, 4096));
        const Chunk c = Ok(RecordSpan(Ok(Compile(two, facts, {})), 0));
        CHECK(std::count_if(c.commands.begin(), c.commands.end(), [](const Command& x) { return std::holds_alternative<cmd::Streams>(x); }) == 3);
        CHECK(std::count_if(chunk.commands.begin(), chunk.commands.end(), [](const Command& x) { return std::holds_alternative<cmd::Streams>(x); }) == 1);
    }
    Bench plain;
    std::vector<Vec3> turned = CubeVertices; // the same vertices in the ids' order
    for (u32 v = 0; v < 8; ++v) turned[v] = CubeVertices[7 - v];
    for (u32 c = 0; c < 3; ++c) {
        InstanceRec x = World::Object(plain.mesh, 0);
        x.world = {0, -1, 0, at[c][0], 1, 0, 0, at[c][1], 0, 0, 1 + float(c), at[c][2]};
        Ok(plain.store.Create(x));
    }
    Raster three{turned, CubeIndices};
    CHECK(Covered(got) > 100 && Worst(got, plain.Draw(three)) < 1e-6f);
    // what is not known, not seen or missing refuses
    MaterialRec leaf = b.Leaf();
    const auto code = [&](const std::function<void(MeshRec&)>& edit) {
        MeshRec x = m;
        edit(x);
        return b.Refused(x, leaf);
    };
    CHECK(code([](MeshRec&) {}) == Code::Count && code([](MeshRec& x) { x.fetch = VertexFetch::Unknown; }) == Code::UnprovenFeature);
    CHECK(code([](MeshRec& x) { x.packed_ids = {}; }) == Code::MissingMesh && code([](MeshRec& x) { x.packed_matrices = {}; }) == Code::MissingMesh);
    CHECK(code([&](MeshRec& x) { x.sections[0].material = b.leaf, x.vertex_stride = 32, x.uv_offset = 24; }) == Code::UnprovenFeature);
}
void Blend() {
    // each instance: two matrices mixed per vertex; against the same vertices bent by hand
    Bench b;
    MeshRec m = b.Card();
    m.blend_weights = b.extra[0];
    CHECK(!b.store.Update(b.card, m));
    GroupRec g;
    g.instances = 2, g.records = b.extra[1], g.rule = GroupRule::Sphere, g.shape = GroupShape::Blend, g.provenance = Provenance::Fixture;
    InstanceRec o = World::Object(b.card, 0);
    o.world = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}, o.instance_group = true, o.group = Ok(b.store.Create(g));
    Ok(b.store.Create(o));
    Raster r{CubeVertices, CubeIndices};
    for (u32 i = 0; i < 2; ++i) {
        std::array<float, 32> q{};
        const float x = i == 0 ? -2.f : 2.f;
        q[0] = q[5] = q[10] = 1, q[3] = x, q[7] = 0, q[11] = 0;      // first: upright
        q[12] = q[17] = q[22] = 1, q[15] = x + 1, q[19] = 1, q[23] = 0.5f; // second: moved
        q[27] = i == 0 ? 0.f : 0.26f, q[31] = 2;                          // u offset (cut to a 32nd: 0.25), scale
        r.records[b.extra[1]].push_back(q);
    }
    for (u32 v = 0; v < 8; ++v) r.weights[b.extra[0]].push_back(v < 4 ? 1.f : 0.25f);
    float lowest = 9, highest = -9;
    r.alpha = [&](float u, float) { return lowest = std::min(lowest, u), highest = std::max(highest, u), 1.f; };
    const Pass p = Ok(b.Small(b.Seal()));
    CHECK(p.packets.size() == 1 && p.packets[0].variant == DepthVariant::GroupBlendCutout && p.packets[0].source == DrawSource::AllInstances && p.packets[0].blend_weights == b.extra[0]);
    const auto got = b.Draw(r);
    const auto source = [&](u32 pass, bool stale, bool prefer) {
        g.list = b.extra[0], g.args = b.extra[1], g.pass = pass;
        g.list_frame = stale ? 0 : b.frame + 1;
        CHECK(!b.store.Update(o.group, g));
        const auto snapshot = b.Seal();
        auto target = b.Target(snapshot);
        target.prefer_visible_groups = prefer;
        return Ok(Describe(snapshot, Ok(Select(snapshot, b.View())), target)).packets.at(0);
    };
    CHECK(source(1, false, false).source == DrawSource::AllInstances);
    CHECK(source(1, true, true).source == DrawSource::AllInstances);
    CHECK(source(2, false, true).source == DrawSource::AllInstances);
    const auto visible = source(1, false, true);
    CHECK(visible.source == DrawSource::ProducerList && visible.args_offset == 0x18 && visible.list == g.list && visible.args == g.args);
    CHECK(lowest >= 0.f && lowest < 0.05f && highest > 1.2f && highest <= 1.25f); // (u: 0 .. 1 of the first, 0.25 .. 1.25 of the second)
    Bench plain;
    std::vector<Vec3> bent;
    for (u32 v = 0; v < 8; ++v) {
        const float k = v < 4 ? 0.f : 0.75f;
        bent.push_back({CubeVertices[v][0] * 2 + k, CubeVertices[v][1] * 2 + k, CubeVertices[v][2] * 2 + k * 0.5f});
    }
    for (const float x : {-2.f, 2.f}) {
        InstanceRec i = World::Object(plain.mesh, 0);
        i.world = {1, 0, 0, x, 0, 1, 0, 0, 0, 0, 1, 0};
        Ok(plain.store.Create(i));
    }
    Raster hand{bent, CubeIndices};
    CHECK(Covered(got) > 200 && Worst(got, plain.Draw(hand)) < 1e-6f);
    MaterialRec second = b.Leaf();
    second.alpha_test.uv = UvSet::Second;
    MeshRec none = m;
    none.blend_weights = {}, none.uv1_buffer = b.extra[0];
    CHECK(b.Refused(none, b.Leaf()) == Code::MissingMesh && b.Refused(none, second) == Code::UnprovenFeature && b.Refused(m, b.Leaf()) == Code::Count);
}
void OwnAlpha() {
    // the four own programs keep the shared position and test differently: floor, dither, cells; and the shared one with the second uv set
    Bench b;
    Ok(b.store.Create([&] { InstanceRec o = World::Object(b.card, 0); o.world = {6, 0, 0, 0, 0, 6, 0, 0, 0, 0, 1, 0}; return o; }()));
    Raster r{CubeVertices, CubeIndices};
    const auto covered = [&](const std::function<void(MeshRec&, MaterialRec&)>& edit, const std::function<float(float, float)>& alpha) {
        MeshRec m = b.Card();
        MaterialRec a = b.Leaf();
        edit(m, a);
        CHECK(!b.store.Update(b.card, m) && !b.store.Update(b.leaf, a));
        r.alpha = alpha;
        return Covered(b.Draw(r));
    };
    const auto flat = [](float v) { return [v](float, float) { return v; }; };
    const auto solid = covered([](MeshRec&, MaterialRec&) {}, flat(1));
    CHECK(solid > 1000);
    const auto with_floor = [](MeshRec&, MaterialRec& a) { a.alpha_test.floor = 0.8f; };
    CHECK(covered(with_floor, flat(0.8f)) == solid && covered(with_floor, flat(0.79f)) == 0); // both references count, the larger one decides
    CHECK(covered([](MeshRec&, MaterialRec& a) { a.alpha_test.floor = 0.2f; }, flat(0.49f)) == 0);
    const auto dither = [](MeshRec&, MaterialRec& a) { a.alpha_test.dither = true; }; // reference 0.5: per texel between 0.05 and 0.5
    const auto some = covered(dither, flat(0.275f));
    CHECK(covered(dither, flat(0.5f)) == solid && covered(dither, flat(0.04f)) == 0 && some * 10 > solid * 4 && some * 10 < solid * 6);
    CHECK(covered([](MeshRec&, MaterialRec& a) { a.alpha_test.dither = true, a.alpha_test.floor = 0.5f; }, flat(0.275f)) == 0); // the floor is not dithered
    CHECK(covered([](MeshRec&, MaterialRec& a) { a.alpha_test.dither = true, a.alpha_test.reference = 1; }, flat(0.99f)) == 0);  // nor is a reference of 1
    // cells: every vertex of one card names a table entry; entry 0.6 of 4 columns is column 2: u in [0.5, 0.75]
    const auto cells = [&](MeshRec& m, MaterialRec& a) { m.cell_ids = b.extra[0], m.cell_table = b.extra[1], a.alpha_test.cells = 4, a.alpha_test.uv_transform = {1, 1, 0, 0}; };
    r.cell_ids[b.extra[0]] = std::vector<float>(8, 1.f), r.cell_tables[b.extra[1]] = {0.1f, 0.6f};
    CHECK(covered(cells, [](float u, float) { return u >= 0.374f && u <= 0.626f ? 1.f : 0.f; }) == solid); // (a fixture u is -0.5 .. 0.5: (2 + u) / 4)
    CHECK(covered(cells, [](float u, float) { return u < 0.5f ? 1.f : 0.f; }) < solid * 6 / 10);
    // the second uv set replaces the first one
    r.uv1[b.extra[0]] = std::vector<std::array<float, 2>>(8, {7.f, 9.f});
    const auto second = [&](MeshRec& m, MaterialRec& a) { m.uv1_buffer = b.extra[0], a.alpha_test.uv = UvSet::Second; };
    CHECK(covered(second, [](float u, float v) { return std::fabs(u - 7.5f) < 1e-3f && std::fabs(v - 9.5f) < 1e-3f ? 1.f : 0.f; }) == solid);
    const auto line = [&](const std::function<void(MeshRec&, MaterialRec&)>& edit, std::size_t at) {
        MeshRec m = b.Card();
        MaterialRec a = b.Leaf();
        edit(m, a);
        CHECK(!b.store.Update(b.card, m) && !b.store.Update(b.leaf, a));
        const Snapshot s = b.Seal();
        return ToText(Ok(RecordSpan(Ok(Compile(Ok(b.Small(s)), b.Facts(s), {})), 0)).commands.at(at));
    };
    CHECK(line(second, 0) == "pipeline cutout less_equal cull none bias 0 0 stride 32 at 0 uv1 0" && line(second, 3) == "streams uv1 R4.1");
    CHECK(line(cells, 0) == "pipeline cutout_cells less_equal cull none bias 0 0 stride 32 at 0 uv 24" && line(cells, 3) == "streams cell_ids R4.1 cell_table R5.1");
    CHECK(line([&](MeshRec& m, MaterialRec& a) { cells(m, a), a.alpha_test.floor = 0.25f, a.alpha_test.dither = true; }, 4) == "alpha R3.1 sampler 3 below 0.5 uv 1 1 0 0 floor 0.25 dither cells 4");
    // missing inputs
    const auto code = [&](const std::function<void(MeshRec&, MaterialRec&)>& edit) {
        MeshRec m = b.Card();
        MaterialRec a = b.Leaf();
        edit(m, a);
        return b.Refused(m, a);
    };
    CHECK(code([](MeshRec&, MaterialRec& a) { a.alpha_test.floor = std::nanf(""); }) == Code::CutoutInputMissing);
    CHECK(code([&](MeshRec& m, MaterialRec& a) { second(m, a), m.uv1_buffer = {}; }) == Code::CutoutInputMissing);
    CHECK(code([&](MeshRec& m, MaterialRec& a) { cells(m, a), m.cell_ids = {}; }) == Code::CutoutInputMissing);
    CHECK(code([&](MeshRec& m, MaterialRec& a) { cells(m, a), m.cell_table = {}; }) == Code::CutoutInputMissing);
    CHECK(code([&](MeshRec& m, MaterialRec& a) { cells(m, a), m.sections[0].base_vertex = 1; }) == Code::UnprovenFeature);
    CHECK(code([&](MeshRec& m, MaterialRec& a) { cells(m, a); }) == Code::Count);
}
} // namespace
void RunS5() {
    Packed(), Blend(), OwnAlpha();
}
} // namespace shadow::test
