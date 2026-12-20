// SPDX-License-Identifier: GPL-2.0-or-later
// The geometry scene's rules on records made by hand: no game, no capture, no device.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include "geometry_scene/gbuffer.h"

using namespace geometry;
static int g_checks, g_failed;
#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_failed; std::printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

namespace {
constexpr Mat44 One{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
Published Bytes(u8 v) { return Published(160, v); }
/// A wide view down +z from the origin
Camera Eye() {
    Camera c;
    const float n = 0.1f, f = 1000.f;
    c.projection = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, f / (f - n), 1, 0, 0, -n * f / (f - n), 0};
    c.view = One, c.clip = c.previous_clip = c.cull_clip = c.projection, c.eye = c.previous_eye = {0, 0, 0, 1};
    return c;
}
struct World {
    SceneStore store{1};
    SceneFrame frame;
    Key vertices, indices, picture, other, surface, early, model;
    std::vector<ProgramRec> programs;
    Targets targets;
    template <class T>
    Key Make(T r) { r.provenance = Provenance::Fixture; auto k = store.Create(std::move(r)); CHECK(ok(k)); return ok(k) ? std::get<Key>(k) : Key{}; }
    SurfaceRec Surface(u32 code = 0, u32 flags = 0) { SurfaceRec s; s.code = code, s.flags = flags, s.constants = Bytes(7), s.textures[0] = picture; return s; }
    World() {
        for (Key* k : {&vertices, &indices, &picture, &other, &targets.depth}) *k = Make(ResourceRec{64, {}});
        for (Key& k : targets.colour) k = Make(ResourceRec{64, {}});
        targets.width = 32, targets.height = 18;
        ProgramRec colour, depth;
        colour.vertex.buffers = {{BufferKind::Constants, 1}, {BufferKind::Constants, 0}, {BufferKind::Stream, 0}, {BufferKind::Unused, 6}}, colour.has_pixel = true;
        colour.pixel.buffers = {{BufferKind::Constants, 2}}, colour.pixel.images = {0}, colour.pixel.samplers = {5};
        depth.vertex.buffers = {{BufferKind::Constants, 1}, {BufferKind::Constants, 0}, {BufferKind::Stream, 0}};
        programs = {colour, depth};
        surface = Make(Surface()), early = Make(Surface(2)), model = Model(surface);
    }
    Key Model(Key of, u32 colour = 0, u32 depth = 1) {
        ModelRec m;
        m.vertices = vertices, m.indices = indices, m.sections = {{6, 12, of, colour, depth}};
        return Make(std::move(m));
    }
    BodyRec Body(float z, Key of = {}) {
        BodyRec b;
        InstanceRec& i = b.placed;
        i.mesh = of.valid() ? of : model, i.categories = 1, i.state_low = 1, i.component_present = i.component_active = true, i.bounds = {{-1, -1, z - 1}, {1, 1, z + 1}}, i.occluder_w = 1;
        i.provenance = i.bounds_from = Provenance::Fixture, i.bounds_frame = 1, b.world = b.previous_world = One, b.world[14] = b.previous_world[14] = z;
        return b;
    }
    void Seal() { auto s = store.Seal({1, 1, 1}); CHECK(ok(s)); if (ok(s)) frame = std::move(std::get<SceneFrame>(s)); }
    std::vector<Key> Seen(const Camera& c) {
        std::vector<Key> k;
        if (auto s = Select(frame, c, 0); ok(s)) for (const auto& x : std::get<Selection>(s).bodies) k.push_back(x.body);
        return k;
    }
    Result<Passes> Make(const Camera& c) {
        auto s = Select(frame, c, 0);
        if (!ok(s)) return std::get<Refusal>(s);
        return Plan(frame, c, std::get<Selection>(s), programs, targets);
    }
    std::string Refused(const Camera& c) { auto p = Make(c); return ok(p) ? "" : CodeName(std::get<Refusal>(p).code); }
};

void Selects() {
    World w;
    const auto with = [&](auto change) { BodyRec b = w.Body(10); change(b); return w.Make(b); };
    const Key far = w.Make(w.Body(50)), plain = w.Make(w.Body(10)), twin = w.Make(w.Body(10)), near = w.Make(w.Body(5));
    with([](BodyRec& b) { b.placed.state_low = 0; }), with([](BodyRec& b) { b.placed.flags = 0x100; }), with([](BodyRec& b) { b.placed.component_active = false; }), with([](BodyRec& b) { b.placed.flags = 0x400; });
    with([](BodyRec& b) { b.placed.state_high = 1; }), with([](BodyRec& b) { b.placed.categories = 2; }), with([](BodyRec& b) { b.placed.bounds = {{-1, -1, -30}, {1, 1, -20}}; });
    const Key forced = with([](BodyRec& b) { b.placed.flags = 0x1000, b.placed.bounds = {{-1, -1, -300}, {1, 1, -298}}; });
    w.Seal();
    CHECK((w.Seen(Eye()) == std::vector<Key>{near, plain, twin, far, forced})); // (two at one distance: the registry's order)
    const auto s = Select(w.frame, Eye(), 0);
    CHECK(ok(s));
    const auto& v = std::get<Selection>(s).verdicts;
    for (const Verdict x : {Verdict::NotShown, Verdict::Masked, Verdict::Inactive, Verdict::Excluded, Verdict::SkinNotReady, Verdict::OutsideFrustum}) CHECK(v[static_cast<std::size_t>(x)] == 1);
    Camera c = Eye();
    OccluderVolume box; // everything beyond z = 20 is hidden
    box.planes = {Plane{{0, 0, -1}, 20}};
    c.occluders = {box};
    CHECK((w.Seen(c) == std::vector<Key>{near, plain, twin, forced}));
    c = Eye(), c.cull_eye[0] = std::numeric_limits<float>::quiet_NaN();
    CHECK(!ok(Select(w.frame, c, 0)));
}
void BrokenBoundsAreRefused() {
    World w;
    BodyRec b = w.Body(10);
    b.placed.bounds.lo[1] = std::numeric_limits<float>::infinity();
    w.Make(b), w.Seal();
    CHECK(!ok(Select(w.frame, Eye(), 0)));
}
void SortedDepth() {
    World w;
    auto material=[&](u32 key,u32 flags) {
        auto s=w.Surface(2,flags);
        s.sort_key=key;
        s.sub=1;
        return w.Make(s);
    };
    const auto late=material(~0u-2,2), first=material(0,0), never=material(1,0x200);
    ModelRec mixed;
    mixed.vertices=w.vertices;
    mixed.indices=w.indices;
    mixed.sections={{0,3,never,0,1},{3,6,late,0,1},{9,3,first,0,1}};
    const auto a=w.Make(w.Body(4,w.Make(mixed)));
    const auto b=w.Make(w.Body(5,w.Model(first)));
    const auto c=w.Make(w.Body(6,w.Model(first)));
    w.Make(w.Body(7,w.Model(w.early)));
    w.Make(w.Body(8));
    w.Seal();
    const auto camera=Eye();
    auto selection=Select(w.frame,camera,0);
    CHECK(ok(selection));
    auto plan=[&] { return ForwardDepth(w.frame,camera,std::get<Selection>(selection),w.programs,w.targets); };
    auto p=plan();
    CHECK(ok(p));
    if (!ok(p)) return;
    auto& pass=std::get<Pass>(p);
    CHECK(!pass.Coloured() && pass.depth==w.targets.depth);
    CHECK(pass.packets.size()==4);
    if (pass.packets.size()!=4) return;
    const auto& d=pass.packets;
    CHECK(d[0].instance==c && d[1].instance==b);
    CHECK(d[2].instance==a && d[2].first_index==9 && d[3].instance==a && d[3].first_index==3);
    CHECK(d[2].raster.cull==Cull::Back && d[3].raster.cull==Cull::None);
    CHECK(d[0].raster.stencil_write==32 && d[0].raster.stencil_reference==32);
    w.programs[1].instanced=true;
    CHECK(!ok(plan()));
    w.programs.clear();
    CHECK(!ok(plan()));
}
void Routes() {
    SurfaceRec s;
    const auto of = [&](u32 code, u32 sub, u32 flags) { s.code = code, s.sub = sub, s.flags = flags; return LayerOf(s); };
    CHECK(of(0, 0, 0) == Layer::Solid && of(5, 0, 0) == Layer::Solid && of(2, 0, 0) == Layer::Early && of(2, 1, 0) == Layer::Elsewhere && of(1, 0, 0) == Layer::Elsewhere && of(3, 0, 0) == Layer::Elsewhere);
    CHECK(of(4, 0, 0) == Layer::SecondSet && of(0, 0, 0x200) == Layer::Never);
}
void Plans() {
    World w;
    const Key thin = w.Make(w.Surface(0, 0x4));
    BodyRec marked = w.Body(8, w.Model(thin));
    marked.marked = true;
    const Key a = w.Make(w.Body(10)), b = w.Make(marked), c = w.Make(w.Body(20, w.Model(w.early)));
    w.Seal();
    auto made = w.Make(Eye());
    CHECK(ok(made));
    if (!ok(made)) return;
    const Passes& p = std::get<Passes>(made);
    CHECK(p.colour.packets.size() == 2 && p.depth.packets.size() == 1 && p.depth.packets[0].instance == c && !p.depth.Coloured() && p.colour.Coloured());
    const Packet &first = p.colour.packets[0], &second = p.colour.packets[1];
    CHECK(first.instance == b && second.instance == a);
    CHECK((first.raster == RasterState{Cull::None, 0x60, 0xff}) && (second.raster == RasterState{Cull::Back, 0x20, 0xff}) && (p.depth.packets[0].raster == RasterState{Cull::Back, 0x20, 0x20}));
    CHECK(first.first_index == 6 && first.index_count == 12 && first.indices == w.indices && first.buffer_count == 5 && first.image_count == 1 && p.colour.images[first.images_at] == w.picture && p.colour.samplers[first.samplers_at] == 5);
    const Bound* x = &p.colour.buffers[first.buffers_at];
    CHECK(p.colour.Bytes(x[0].block).size() == sizeof(BodyBlock) && p.colour.Bytes(x[1].block).size() == sizeof(ViewBlock) && x[2].resource == w.vertices && x[3].from == Bound::From::Nothing && p.colour.Bytes(x[4].block)[0] == 7);
    const Bound* y = &p.colour.buffers[second.buffers_at];
    CHECK(x[1].block == y[1].block && x[0].block != y[0].block); // (one view, two bodies)
}
void Clusters() {
    World w;
    ClusterRec group;
    group.instances = 3, group.kept = w.vertices, group.records = w.indices, group.args = w.other, group.args_step = 216;
    const Key some = w.Make(group);
    group.instances = 0;
    const Key none = w.Make(group);
    w.programs[0].vertex.buffers.push_back({BufferKind::Stream, 80}), w.programs[0].vertex.buffers.push_back({BufferKind::Stream, 81});
    for (const Key k : {some, none}) { BodyRec b = w.Body(10); b.placed.instance_group = true, b.placed.group = k; w.Make(b); }
    w.Seal();
    auto made = w.Make(Eye());
    CHECK(ok(made));
    if (!ok(made)) return;
    const Passes& p = std::get<Passes>(made);
    CHECK(p.empty_clusters == 1 && p.colour.packets.size() == 1 && p.depth.packets.size() == 1 && p.colour.packets[0].args == w.other && (p.depth.packets[0].raster == RasterState{Cull::Back, 0x20, 0xff}));
    const Bound* x = &p.colour.buffers[p.colour.packets[0].buffers_at];
    CHECK(x[4].resource == w.vertices && x[5].resource == w.indices);
}
void Refuses() {
    const auto one = [](auto change, const char* code, Camera c = Eye()) {
        World w;
        BodyRec b = w.Body(10);
        change(w, b);
        w.Make(b), w.Seal();
        const std::string r = w.Refused(c);
        if (r != code) std::printf("  got '%s', wanted '%s'\n", r.c_str(), code);
        CHECK(r == code);
    };
    one([](World&, BodyRec&) {}, "");
    one([](World& w, BodyRec& b) { b.placed.mesh = w.Model(w.Make(w.Surface(4))); }, "second_target_set");
    one([](World&, BodyRec& b) { b.special = true; }, "special_entry");
    one([](World& w, BodyRec& b) { b.placed.mesh = w.Model(w.surface, NoProgram); }, "no_program");
    one([](World& w, BodyRec& b) { SurfaceRec s = w.Surface(); s.textures[0] = {}; b.placed.mesh = w.Model(w.Make(s)); }, "missing_input");
    one([](World& w, BodyRec& b) { SurfaceRec s = w.Surface(); s.constants.clear(); b.placed.mesh = w.Model(w.Make(s)); }, "missing_input");
    one([](World& w, BodyRec&) { w.programs[0].vertex.buffers.push_back({BufferKind::Stream, 23}); }, "missing_input");
    one([](World& w, BodyRec&) { w.programs[0].pixel.images.push_back(99); }, "missing_input");
    one([](World&, BodyRec& b) { b.placed.instance_group = true; }, "missing_model");
    one([](World&, BodyRec& b) { b.placed.mesh = {}; }, "missing_model");
    Camera c = Eye();
    c.flags = 0x4;
    one([](World&, BodyRec&) {}, "no_camera", c);
}
void Constants() {
    const Mat44 m{2, 0, 0, 0, 0, 0, 4, 0, 0, -1, 0, 0, 3, 5, 7, 1}, i = Inverse(m);
    for (u32 r = 0; r < 4; ++r) for (u32 c = 0; c < 4; ++c) {
        float s = 0;
        for (u32 k = 0; k < 4; ++k) s += m[4 * r + k] * i[4 * k + c];
        CHECK(std::fabs(s - (r == c ? 1.f : 0.f)) < 1e-6f);
    }
    CHECK(Inverse(Mat44{}) == One);
    Camera c = Eye();
    c.eye = {1, 2, 3, 1}, c.view[12] = -1, c.view[13] = -2, c.view[14] = -3;
    BodyRec b;
    b.world = {2, 0, 0, 0, 0, 4, 0, 0, 0, 0, 8, 0, 1, 2, 13, 1}, b.placement = 9, b.shade = 4, b.tag = 0.5f;
    const BodyBlock o = MakeBodyBlock(c, b);
    CHECK(o.view[12] == 0 && o.view[13] == 0 && o.view[14] == 10 && o.view[15] == 1 && o.clip[15] == 10 && o.placement == 9 && o.shade == 4 && o.tag == 0.5f);
    CHECK(std::fabs(o.one_over_scale[0] - 0.5f) < 1e-6f && std::fabs(o.one_over_scale[1] - 0.25f) < 1e-6f && std::fabs(o.one_over_scale[2] - 0.125f) < 1e-6f && o.one_over_scale[3] == 1);
    const auto v = MakeViewBlock(c);
    CHECK(v && v->eye == c.eye && v->clip_from_view == c.projection && v->alpha[0] == 0.1f && v->grid == Vec4{} && v->sun == Vec4{});
    c.flags = 0x700;
    CHECK(!MakeViewBlock(c));
}
void Records() { // compiled, recorded in spans in any order, committed once
    World w;
    for (u32 i = 0; i < 40; ++i) w.Make(w.Body(5.f + static_cast<float>(i)));
    w.Seal();
    auto made = w.Make(Eye());
    CHECK(ok(made));
    if (!ok(made)) return;
    ResourceTable table{w.frame.Stamp()};
    u64 allocation = 1;
    const auto publish = [&](Key k, bool image) { table.Set({k, 1, 1, std::make_shared<const Backing>(Backing{allocation++, 0, 64, 1}), Readiness::Ready, 0, image, Provenance::Fixture}); };
    for (const Key k : {w.vertices, w.indices}) publish(k, false);
    for (const Key k : {w.picture, w.targets.depth}) publish(k, true);
    for (const Key k : w.targets.colour) publish(k, true);
    const Passes& p = std::get<Passes>(made);
    auto compiled = Compile(p.colour, table, 1, {});
    CHECK(ok(compiled));
    Pass missing = p.colour;
    missing.images[0] = w.other; // (never published)
    CHECK(!ok(Compile(missing, table, 1, {})));
    Pass itself = p.colour;
    itself.images[0] = w.targets.colour[0]; // (read and written by one pass)
    CHECK(!ok(Compile(itself, table, 1, {})));
}
} // namespace
int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    Selects(), BrokenBoundsAreRefused(), SortedDepth(), Routes(), Plans(), Clusters(), Refuses(), Constants(), Records();
    std::printf("%s geometry scene: %d checks, %d failed\n", g_failed == 0 ? "PASS" : "FAIL", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
