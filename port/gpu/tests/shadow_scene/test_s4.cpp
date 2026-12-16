// SPDX-License-Identifier: GPL-2.0-or-later
// S4b: instance groups, posed meshes, alpha-tested sections: what is planned, read, recorded, refused, and the depth it gives.
#include <cmath>
#include <random>
#include "fixture.h"
#include "raster.h"

namespace shadow::test {
void RunS4();
namespace {
using Record = std::array<float, 32>;
/// Row 0-2 world from instance, row 4 scale, row 7 w the radius of the scaled unit cube's sphere
Record At(Vec3 p, float scale_xy, float scale_z) {
    Record r{};
    r[0] = r[5] = r[10] = 1.f, r[3] = p[0], r[7] = p[1], r[11] = p[2];
    r[16] = scale_xy, r[17] = scale_z;
    r[31] = 0.5f * std::sqrt(2 * scale_xy * scale_xy + scale_z * scale_z);
    return r;
}
struct Grove : World {
    Key records, list, args, group, owner, leaf, texture;
    std::vector<Record> data;
    explicit Grove(u32 n = 60, GroupRule rule = GroupRule::Sphere) {
        std::mt19937 rng{11};
        const auto pick = [&] { return static_cast<float>(static_cast<int>(rng() % 161u) - 80) * 0.1f; }; // [-8, 8]: many outside [-5, 5]^3
        for (u32 i = 0; i < n; ++i) data.push_back(At({pick(), pick(), pick()}, 0.5f + static_cast<float>(rng() % 3u) * 0.5f, 1.f));
        records = Ok(store.Create(ResourceRec{n * 128ull, Provenance::Asset}));
        list = Ok(store.Create(ResourceRec{n * 4ull, Provenance::PassOutput}));
        args = Ok(store.Create(ResourceRec{9 * 2 * 0x18, Provenance::PassOutput}));
        texture = Ok(store.Create(ResourceRec{4096, Provenance::Asset}));
        leaf = Ok(store.Create(Leaf()));
        GroupRec g;
        g.instances = n, g.records = records, g.rule = rule, g.shape = GroupShape::Rigid, g.provenance = Provenance::Fixture;
        if (rule == GroupRule::SphereFacing) g.list = list, g.args = args, g.list_frame = 1, g.pass = 1;
        group = Ok(store.Create(g));
        InstanceRec o = Object(mesh, 100); // (its own box is far outside: a group is not tested by it)
        o.world = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
        o.instance_group = true, o.group = group;
        owner = Ok(store.Create(o));
    }
    MaterialRec Leaf() const {
        MaterialRec m;
        m.alpha = AlphaMode::Cutout, m.alpha_texture = texture, m.flags = 0x1, m.program = VertexProgram::SharedDepth, m.provenance = Provenance::Asset;
        m.alpha_test = {0.5f, {2.f, 4.f, 0.25f, 0.125f}, 3};
        return m;
    }
    ResourceTable Facts(const Snapshot& s) const {
        ResourceTable t = Resources(s);
        t.Set(State(records, 20, data.size() * 128)), t.Set(State(list, 21, data.size() * 4)), t.Set(State(args, 22, 9 * 2 * 0x18)), t.Set(State(texture, 23, 4096, true));
        return t;
    }
    TargetLease Small(const Snapshot& s) const {
        TargetLease t = Target(s);
        t.size = Raster::N, t.depth.raster[0].cull = CullMode::None;
        return t;
    }
    Pass PlanSmall(const Snapshot& s) const { return Ok(Describe(s, Ok(Select(s, View())), Small(s))); }
    Raster Depth(const Snapshot& s, const Pass& p, const std::vector<u32>& kept = {}) const {
        Raster r{CubeVertices, CubeIndices};
        r.records[records] = data, r.lists[list] = kept, r.arguments[{args, 0x18}] = {0, 36};
        const Schedule plan = Ok(Compile(p, Facts(s), {}));
        Unit u{plan};
        for (u32 i = 0; i < plan->spans.size(); ++i) CHECK(!u.Deliver(Ok(RecordSpan(plan, i))));
        CHECK(!u.Commit(r, {1, atlas}));
        return r;
    }
};
std::vector<std::string> Lines(const Schedule& s) {
    std::vector<std::string> out;
    const Chunk chunk = Ok(RecordSpan(s, 0));
    for (const Command& c : chunk.commands) out.push_back(ToText(c));
    return out;
}
std::array<Plane, 6> PlanesOf(const World& w) {
    std::array<Plane, 6> p{};
    CHECK(policy::Frustum(w.store.Peek<LightRec>(w.light)->clip_from_world, p));
    return p;
}

void SphereRule() {
    // by hand, planes at +-5: outside when the centre is more than radius + 1 beyond one
    const World w;
    const auto planes = PlanesOf(w);
    CHECK(!policy::InstanceOutside(planes, {0, 0, 0}, 0) && !policy::InstanceOutside(planes, {6.5f, 0, 0}, 0.5f) && policy::InstanceOutside(planes, {6.75f, 0, 0}, 0.5f));
    CHECK(policy::InstanceOutside(planes, {0, -6.75f, 0}, 0.5f) && !policy::InstanceOutside(planes, {0, -6.5f, 0}, 0.5f) && policy::InstanceOutside(planes, {0, 0, 6.75f}, 0.5f));
}
void Groups() {
    Grove g;
    const Snapshot s = g.Seal();
    const Selection sel = Ok(Select(s, g.View()));
    CHECK(sel.casters.size() == 1 && sel.decisions[0].bypass == 2);
    const Pass p = g.PlanSmall(s);
    CHECK(p.packets.size() == 1 && p.packets[0].variant == DepthVariant::GroupOpaque && p.packets[0].source == DrawSource::AllInstances && p.packets[0].instances == 60);
    // what it reads: every record, and nothing the engine's cull makes
    const Schedule plan = Ok(Compile(p, g.Facts(s), {}));
    const auto reads = [&](const Schedule& x, Key k) { return std::count_if(x->uses.begin(), x->uses.end(), [&](const Use& u) { return u.resource == k; }); };
    CHECK(reads(plan, g.records) == 1 && reads(plan, g.list) == 0 && reads(plan, g.args) == 0);
    for (const Use& u : plan->uses) CHECK(!(u.resource == g.records) || (u.offset == 0 && u.bytes == 60 * 128 && u.stage == Stage::Vertex && !u.write));
    CHECK(Lines(plan) == (std::vector<std::string>{"pipeline group_opaque less_equal cull none bias 0 0 stride 12 at 0", "index R0.1 u16", "vertex R1.1", "instances R3.1",
                                                  "constants 1 0 0 0 0 1 0 0 0 0 0.5 2.5 0 0 0 5", "draw I0.1 section 0 first 0 count 36 base 0 instances 60"}));
    // the claim that makes it independent: all instances give the depth of the engine's kept ones, texel for texel
    const auto planes = PlanesOf(g);
    std::vector<u32> kept;
    for (u32 i = 0; i < g.data.size(); ++i) {
        if (!policy::InstanceOutside(planes, {g.data[i][3], g.data[i][7], g.data[i][11]}, g.data[i][31])) kept.push_back(i);
    }
    CHECK(kept.size() > 10 && kept.size() + 10 < g.data.size()); // (both kinds occur)
    Pass listed = p;
    listed.packets[0].source = DrawSource::ProducerList, listed.packets[0].list = g.list, listed.packets[0].args = g.args, listed.packets[0].args_offset = 0x18;
    const auto all = g.Depth(s, p).depth;
    CHECK(all == g.Depth(s, listed, kept).depth);
    CHECK(std::count_if(all.begin(), all.end(), [](float f) { return f < 1.f; }) > 200);
    auto one_less = kept; // control: a kept instance that is seen does matter
    bool differs = false;
    for (std::size_t i = 0; i < kept.size() && !differs; ++i) one_less = kept, one_less.erase(one_less.begin() + static_cast<std::ptrdiff_t>(i)), differs = all != g.Depth(s, listed, one_less).depth;
    CHECK(differs);
    // the group object's own matrix applies around the instances
    InstanceRec moved = *g.store.Peek<InstanceRec>(g.owner);
    moved.world[3] = 2.f;
    CHECK(!g.store.Update(g.owner, moved));
    const Snapshot s2 = g.Seal();
    Grove shifted;
    for (Record& r : shifted.data) r[3] += 2.f;
    shifted.frame = 1;
    const Snapshot s3 = shifted.Seal();
    const auto a = g.Depth(s2, g.PlanSmall(s2)).depth, b = shifted.Depth(s3, shifted.PlanSmall(s3)).depth;
    float worst = 0;
    for (std::size_t i = 0; i < a.size(); ++i) worst = std::max(worst, std::fabs(a[i] - b[i]));
    CHECK(worst < 1e-5f && a != all);
}
void Facing() {
    // an instance the facing rule drops would have been nearest: here all instances are NOT the engine's picture, so its list is required
    Grove g{60, GroupRule::SphereFacing};
    const Snapshot s = g.Seal();
    const Pass p = g.PlanSmall(s);
    CHECK(p.packets[0].source == DrawSource::ProducerList && p.packets[0].args_offset == 0x18); // section 0, pass 1
    std::vector<u32> kept;
    for (u32 i = 0; i < 60; i += 2) kept.push_back(i);
    Pass all = p;
    all.packets[0].source = DrawSource::AllInstances;
    CHECK(g.Depth(s, p, kept).depth != g.Depth(s, all).depth);
    const Schedule plan = Ok(Compile(p, g.Facts(s), {}));
    u32 seen = 0;
    for (const Use& u : plan->uses) {
        if (u.resource == g.args) seen += u.offset == 0x18 && u.bytes == 20 && u.stage == Stage::Indirect ? 1 : 0;
        if (u.resource == g.list) seen += u.offset == 0 && u.bytes == 240 && u.stage == Stage::Vertex ? 1 : 0;
    }
    CHECK(seen == 2);
    const auto lines = Lines(plan);
    CHECK(lines[3] == "instances R3.1 list R4.1" && lines.back() == "draw I0.1 section 0 arguments R5.1 at 24");
    // its writer is another pass: waited for when it is in the graph, refused when not
    ResourceTable t = g.Facts(s);
    ResourceState w = *t.Find(g.list);
    w.ready = Readiness::Pending, w.writer = 5;
    t.Set(w);
    CHECK(CodeOf(Compile(p, t, {})) == Code::MissingWriter);
    CompileOptions opt;
    opt.others = {{5, {}}};
    CHECK(Ok(Compile(p, t, opt))->waits == std::vector<u32>{5});
}
Code GroupCode(const std::function<void(Grove&, GroupRec&)>& edit, GroupRule rule = GroupRule::Sphere) {
    Grove g{60, rule};
    GroupRec r = *g.store.Peek<GroupRec>(g.group);
    edit(g, r);
    if (g.store.Peek<GroupRec>(g.group) != nullptr) CHECK(!g.store.Update(g.group, r));
    const Snapshot s = g.Seal();
    return CodeOf(Describe(s, Ok(Select(s, g.View())), g.Small(s)));
}
void GroupRefusals() {
    const auto facing = GroupRule::SphereFacing;
    CHECK(GroupCode([](Grove&, GroupRec&) {}) == Code::Count && GroupCode([](Grove&, GroupRec&) {}, facing) == Code::Count);
    CHECK(GroupCode([](Grove&, GroupRec& r) { r.rule = GroupRule::Unknown; }) == Code::GroupRuleUnproven);
    CHECK(GroupCode([](Grove&, GroupRec& r) { r.shape = GroupShape::Unknown; }) == Code::GroupRuleUnproven);
    CHECK(GroupCode([](Grove&, GroupRec& r) { r.shape = GroupShape::Blend; }) == Code::GroupShapeUnimplemented); // (only seen with alpha test)
    CHECK(GroupCode([](Grove&, GroupRec& r) { r.records = {}; }) == Code::MissingGroup);
    CHECK(GroupCode([](Grove& g, GroupRec&) { CHECK(!g.store.Remove<GroupRec>(g.group, Provenance::Asset)); }) == Code::MissingGroup);
    CHECK(GroupCode([](Grove&, GroupRec& r) { r.list_frame = 7; }, facing) == Code::GroupListUnpublished);
    CHECK(GroupCode([](Grove&, GroupRec& r) { r.pass = 9; }, facing) == Code::GroupListUnpublished);
    CHECK(GroupCode([](Grove&, GroupRec& r) { r.list = {}; }, facing) == Code::GroupListUnpublished);
    CHECK(GroupCode([](Grove&, GroupRec& r) { r.args = {}; }, facing) == Code::GroupListUnpublished);
    const auto two_sections = [](Grove& g) {
        MeshRec m = *g.store.Peek<MeshRec>(g.mesh);
        m.sections.push_back({Topology::TriangleList, 36, 6, 0, g.opaque});
        CHECK(!g.store.Update(g.mesh, m));
    };
    CHECK(GroupCode([&](Grove& g, GroupRec&) { two_sections(g); }) == Code::GroupRuleUnproven);
    CHECK(GroupCode([&](Grove& g, GroupRec& r) { two_sections(g), r.sections_share_instances = true; }) == Code::Count);
    CHECK(GroupCode([&](Grove& g, GroupRec&) { two_sections(g); }, facing) == Code::Count); // (each section has its own arguments)
    { // the second section's arguments, by hand: (1 * 9 + 1) * 24
        Grove g{60, facing};
        two_sections(g);
        GroupRec r = *g.store.Peek<GroupRec>(g.group);
        r.sections_share_instances = true;
        CHECK(!g.store.Update(g.group, r));
        CHECK(g.PlanSmall(g.Seal()).packets.at(1).args_offset == 240);
    }
    { // an empty group draws nothing (the engine skips it); records too short for the count are caught by the range check
        Grove g;
        GroupRec r = *g.store.Peek<GroupRec>(g.group);
        r.instances = 0;
        CHECK(!g.store.Update(g.group, r));
        CHECK(g.PlanSmall(g.Seal()).packets.empty());
        r.instances = 61;
        CHECK(!g.store.Update(g.group, r));
        const Snapshot s = g.Seal();
        CHECK(CodeOf(Compile(g.PlanSmall(s), g.Facts(s), {})) == Code::RangeOutOfLease);
    }
}
void Posed() {
    World w;
    const Key pose = Ok(w.store.Create(ResourceRec{65536, Provenance::PassOutput}));
    MeshRec m = *w.store.Peek<MeshRec>(w.mesh);
    m.skinned = true, m.vertex_buffer = pose, m.pose_frame = 1;
    const Key body = Ok(w.store.Create(m));
    InstanceRec o = World::Object(body, 0);
    o.state_high = 1, o.skin_bounds_ready = true, o.bounds_frame = 1;
    const Key who = Ok(w.store.Create(o));
    const Snapshot s = w.Seal();
    TargetLease t = w.Target(s);
    t.size = Raster::N, t.depth.raster[0].cull = CullMode::None;
    const Pass p = Ok(Describe(s, Ok(Select(s, w.View())), t));
    CHECK(p.packets.size() == 1 && p.packets[0].variant == DepthVariant::RigidOpaque && p.packets[0].vertex_buffer == pose);
    // the skinning job of this frame must run first: a wait when it is in the graph, a refusal when not, and its old storage is not accepted
    ResourceTable facts = w.Resources(s);
    CHECK(CodeOf(Compile(p, facts, {})) == Code::MissingProducer);
    ResourceState r = World::State(pose, 30, 65536);
    r.ready = Readiness::Pending, r.writer = 4;
    facts.Set(r);
    CHECK(CodeOf(Compile(p, facts, {})) == Code::MissingWriter);
    CompileOptions opt;
    opt.others = {{4, {}}};
    const Schedule plan = Ok(Compile(p, facts, opt));
    CHECK(plan->waits == std::vector<u32>{4});
    // the drawn vertices are the pose's
    std::vector<Vec3> bent = CubeVertices;
    for (Vec3& v : bent) v[0] += 2.f;
    const auto depth = [&](const std::vector<Vec3>* posed) {
        Raster d{CubeVertices, CubeIndices};
        if (posed != nullptr) d.poses[pose] = *posed;
        Unit u{plan};
        CHECK(!u.Deliver(Ok(RecordSpan(plan, 0))) && !u.Commit(d, {1, w.atlas}));
        return d.depth;
    };
    CHECK(depth(&bent) != depth(nullptr));
    // next frame without a new pose, then with it
    o.bounds_frame = 2;
    CHECK(!w.store.Update(who, o));
    CHECK(CodeOf(w.Plan(w.Seal())) == Code::PoseUnpublished);
    m.pose_frame = 3, o.bounds_frame = 3;
    CHECK(!w.store.Update(body, m) && !w.store.Update(who, o) && CodeOf(w.Plan(w.Seal())) == Code::Count);
}
void Cutouts() {
    Grove g;
    MeshRec m = *g.store.Peek<MeshRec>(g.mesh);
    m.sections[0].material = g.leaf, m.vertex_stride = 32, m.uv_offset = 24;
    const Key card = Ok(g.store.Create(m));
    CHECK(!g.store.Remove<InstanceRec>(g.owner, Provenance::Asset));
    Ok(g.store.Create(World::Object(card, 0)));
    const Snapshot s = g.Seal();
    const Pass p = g.PlanSmall(s);
    CHECK(p.packets.size() == 1 && p.packets[0].variant == DepthVariant::Cutout && p.packets[0].alpha_test == g.Leaf().alpha_test);
    const Schedule plan = Ok(Compile(p, g.Facts(s), {}));
    CHECK(std::count_if(plan->uses.begin(), plan->uses.end(), [&](const Use& u) { return u.resource == g.texture && u.stage == Stage::Pixel && u.bytes == 4096; }) == 1);
    const auto lines = Lines(plan);
    CHECK(lines[0] == "pipeline cutout less_equal cull none bias 0 0 stride 32 at 0 uv 24" && lines[3] == "alpha R6.1 sampler 3 below 0.5 uv 2 4 0.25 0.125");
    const auto covered = [&](const std::function<float(float, float)>& alpha) {
        Raster r{CubeVertices, CubeIndices};
        r.alpha = alpha;
        Unit u{plan};
        CHECK(!u.Deliver(Ok(RecordSpan(plan, 0))) && !u.Commit(r, {1, g.atlas}));
        return std::count_if(r.depth.begin(), r.depth.end(), [](float f) { return f < 1.f; });
    };
    const auto solid = covered([](float, float) { return 1.f; });
    CHECK(solid > 30 && covered([](float, float) { return 0.5f; }) == solid && covered([](float, float) { return 0.49f; }) == 0); // (equal to the reference stays)
    const auto half = covered([](float u, float) { return u < 0.25f ? 0.f : 1.f; }); // u = 2 x + 0.25: the half at x < 0 goes
    CHECK(half > 0 && half < solid && half * 2 > solid - 8 && half * 2 < solid + 8);
    // a missing input refuses the view
    const auto code = [&](const std::function<void(MaterialRec&, MeshRec&)>& edit) {
        MaterialRec a = g.Leaf();
        MeshRec c = m;
        edit(a, c);
        CHECK(!g.store.Update(g.leaf, a) && !g.store.Update(card, c));
        const Snapshot now = g.Seal();
        return CodeOf(Describe(now, Ok(Select(now, g.View())), g.Small(now)));
    };
    CHECK(code([](MaterialRec&, MeshRec&) {}) == Code::Count);
    CHECK(code([](MaterialRec& a, MeshRec&) { a.alpha_texture = {}; }) == Code::CutoutInputMissing);
    CHECK(code([](MaterialRec& a, MeshRec&) { a.alpha_test.sampler = 0; }) == Code::CutoutInputMissing);
    CHECK(code([](MaterialRec& a, MeshRec&) { a.alpha_test.reference = std::nanf(""); }) == Code::CutoutInputMissing);
    CHECK(code([](MaterialRec& a, MeshRec&) { a.alpha_test.uv_transform[3] = std::nanf(""); }) == Code::CutoutInputMissing);
    CHECK(code([](MaterialRec&, MeshRec& c) { c.uv_offset = ~0u; }) == Code::CutoutInputMissing);
    CHECK(code([](MaterialRec&, MeshRec& c) { c.uv_offset = 28; }) == Code::CutoutInputMissing);
    CHECK(code([](MaterialRec& a, MeshRec&) { a.program = VertexProgram::Custom; }) == Code::CustomShaderUnimplemented);
    CHECK(code([](MaterialRec& a, MeshRec&) { a.program = VertexProgram::Unknown; }) == Code::UnprovenFeature);
}
void Views() {
    // material flag 0x800: left out only by views whose byte has 0xc; not known = refused, and only when such a material occurs
    World w;
    w.Add(1);
    const auto run = [&](u32 flags, std::optional<u8> bits) {
        MaterialRec m = *w.store.Peek<MaterialRec>(w.opaque);
        m.flags = flags;
        CHECK(!w.store.Update(w.opaque, m));
        const Snapshot s = w.Seal();
        TargetLease t = w.Target(s);
        t.view_bits = bits;
        return Describe(s, Ok(Select(s, w.View())), t);
    };
    CHECK(Ok(run(0x800, u8{4})).packets.empty() && Ok(run(0x800, u8{8})).packets.empty() && Ok(run(0x800, u8{3})).packets.size() == 1);
    CHECK(CodeOf(run(0x800, std::nullopt)) == Code::UnprovenFeature && Ok(run(0, std::nullopt)).packets.size() == 1);
    // the audit names every blocker and changes nothing
    const Key custom = Ok(w.store.Create(MaterialRec{AlphaMode::Opaque, {}, 0, 0, 0, Provenance::Asset, VertexProgram::Custom}));
    MeshRec m = *w.store.Peek<MeshRec>(w.mesh);
    m.sections.push_back({Topology::TriangleList, 36, 6, 0, custom}), m.sections.push_back({Topology::TriangleStrip, 42, 6, 0, w.opaque});
    CHECK(!w.store.Update(w.mesh, m));
    (void)run(0, u8{4});
    const Snapshot s = w.Seal();
    const Selection sel = Ok(Select(s, w.View()));
    const Audit a = Ok(AuditView(s, sel, w.Target(s)));
    CHECK(a.blockers.size() == 2 && a.blockers[0].code == Code::CustomShaderUnimplemented && a.blockers[1].code == Code::UnprovenFeature && a.planned.size() == 1);
    CHECK(CodeOf(Describe(s, sel, w.Target(s))) == a.blockers[0].code);
}
} // namespace
void RunS4() {
    SphereRule(), Groups(), Facing(), GroupRefusals(), Posed(), Cutouts(), Views();
}
} // namespace shadow::test
