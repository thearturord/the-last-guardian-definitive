// SPDX-License-Identifier: GPL-2.0-or-later
// S6: the live feed's pure parts. Facts as the reader delivers them -> records -> plan, the object constants through the light camera, the image comparison.
#include <cmath>
#include <cstring>
#include <functional>
#include <random>
#include "fixture.h"
#include "render_core/image_diff.h"
#include "shadow_live/facts.h"

namespace shadow::test {
void RunS6();
namespace {
using namespace shadow::live;
constexpr float Nan = std::numeric_limits<float>::quiet_NaN();

/// One visible object with one section, as a light at the origin with the cube frustum sees it
const GroupRec* FirstGroup(const Snapshot& snap) {
    const GroupRec* g = nullptr;
    snap.ForEach<InstanceRec>([&](Key, const InstanceRec& o) { g = g == nullptr ? snap.Get<GroupRec>(o.group) : g; });
    return g;
}
struct Facts {
    ViewFacts v;
    Facts() {
        v.frame = 7, v.clip_from_world = CubeLight().clip_from_world, v.list_owner = 1, v.view_bits = 4, v.second_reference = 0.25f, v.sampler = 3;
        ModelFact m;
        m.render_data = m.streams_known = true, m.vertices = {0x10000, 3200, 4}, m.indices = {0x20000, 600, 2};
        v.models[5] = m;
        MaterialFact a;
        a.texture = 88, a.constants.emplace();
        for (std::size_t i = 0; i < 40; ++i) (*a.constants)[i] = 100.f + float(i); // (a wrong offset shows)
        (*a.constants)[4] = 2, (*a.constants)[5] = 3, (*a.constants)[6] = 4, (*a.constants)[7] = 5, (*a.constants)[13] = 0.5f;
        v.materials[6] = a;
        ObjectFact o;
        o.id = 1, o.state_low = 1, o.component = o.component_active = true, o.box = {-1, -1, -1, 0, 1, 1, 1, 1};
        o.world = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 2, 3, 4, 1}, o.model = 5, o.base_vertex = 2, o.sections = {{11, 6, 30, 12}};
        v.objects = {o};
    }
    MaterialFact& Mat() { return v.materials[6]; }
    ModelFact& Mesh() { return v.models[5]; }
    ObjectFact& Object() { return v.objects[0]; }
    GroupFact& Group(int cull) {
        Object().group = 9;
        return v.groups[9] = {4, cull, {0x30000, 512, 128}, {0x40000, 64, 4}, {0x50000, 4096, 0}};
    }
};
struct Planned {
    Scene scene;
    Audit audit;
    std::size_t selected{};
    const Packet& At(std::size_t i = 0) const { return audit.planned.at(i); }
    render::Code Blocked() const { return audit.blockers.empty() ? Code::Count : audit.blockers[0].code; }
};
std::shared_ptr<Planned> Plan(const ViewFacts& v) {
    auto p = std::make_shared<Planned>();
    CHECK(!Import(v, p->scene));
    const auto sel = Ok(Select(p->scene.snap, RequestOf(v, p->scene)));
    p->selected = sel.casters.size();
    p->audit = Ok(AuditView(p->scene.snap, sel, p->scene.target));
    return p;
}
std::shared_ptr<Planned> With(const std::function<void(Facts&)>& edit) {
    Facts f;
    edit(f);
    return Plan(f.v);
}

void Descriptors() {
    CHECK(DecodeBuffer({0x89abcdefu, 0x00204567u | 0xc0000000u, 100, 0}) == (BufferFact{0x56789abcdefull, 3200, 32})); // (44 address bits; the two bits above the stride are not it)
    CHECK(DecodeBuffer({0x1000, 0, 100, 0}) == (BufferFact{0x1000, 100, 0}));                                            // (no stride: the count is bytes)
}
void Plain() {
    Facts f;
    const auto p = Plan(f.v);
    CHECK(p->selected == 1 && p->audit.planned.size() == 1 && p->audit.blockers.empty());
    const Packet& k = p->At();
    CHECK(k.variant == DepthVariant::RigidOpaque && k.first_index == 30 && k.index_count == 36 && k.base_vertex == 2 && k.raster == 0 && k.vertex_stride == 32 && k.index_bytes == 2);
    CHECK(p->scene.buffers.at(k.vertex_buffer).address == 0x10000 && p->scene.buffers.at(k.index_buffer).address == 0x20000 && p->scene.ObjectOf(k.instance) == 0 && p->scene.materials.at(k.material) == 6);
    CHECK(k.clip_from_object[3] == 2 && k.clip_from_object[7] == 3); // (the engine's fourth row is the translation)
    CHECK(With([](Facts& x) { x.Mat().flags = 2; })->At().raster == 1);
    // buffers of one address and size are one resource, whoever names them; none of the game's is a target
    const auto two = With([](Facts& x) { x.v.models[50] = x.Mesh(), x.v.objects.push_back(x.Object()), x.v.objects[1].id = 2, x.v.objects[1].model = 50; });
    CHECK(two->audit.planned.size() == 2 && two->At(0).vertex_buffer == two->At(1).vertex_buffer && two->scene.buffers.size() == 2);
    CHECK(!two->scene.buffers.contains(two->scene.atlas) && !two->scene.textures.contains(two->scene.atlas));
    // what the planner must refuse or leave out
    CHECK(With([](Facts& x) { x.Object().detail_lists = true; })->Blocked() == Code::UnprovenFeature);
    for (const u32 bit : {0x2u, 0x4u, 0x8u, 0x10u, 0x80u}) { // (some of them also keep the object out of the selection)
        const auto b = With([&](Facts& x) { x.Object().flags = bit; });
        CHECK(b->audit.planned.empty() && (b->selected == 0 || b->Blocked() == Code::UnprovenFeature));
    }
    CHECK(With([](Facts& x) { x.Object().flags = 0x10; })->Blocked() == Code::UnprovenFeature);
    CHECK(With([](Facts& x) { x.Object().world[15] = Nan; })->Blocked() == Code::InvalidRecord);
    CHECK(With([](Facts& x) { x.Mesh().vertices.stride = 32; })->Blocked() == Code::UnprovenFeature && With([](Facts& x) { x.Mesh().vertices.bytes = 3204; })->Blocked() == Code::UnprovenFeature);
    { // the descriptor as the game has it: 4-byte elements, eight to a vertex
        Facts x;
        x.Mesh().vertices = DecodeBuffer({0xa6610700u, 0x00040010u, 0x3238u, 0x18027204u});
        const auto real = Plan(x.v);
        CHECK(x.Mesh().vertices == (BufferFact{0x10a6610700ull, 0x3238 * 4, 4}) && real->audit.planned.size() == 1 && real->At().vertex_stride == 32);
    }
    CHECK(With([](Facts& x) { x.Mesh().streams_known = false; })->Blocked() == Code::UnprovenFeature);
    CHECK(With([](Facts& x) { x.Mesh().indices = {}; })->Blocked() == Code::MissingMesh && With([](Facts& x) { x.Mesh().vertices.address = 0; })->Blocked() == Code::MissingMesh);
    CHECK(With([](Facts& x) { x.Object().model = 4; })->audit.planned.empty());
    CHECK(With([](Facts& x) { x.Object().sections[0].material = 4; })->audit.planned.empty());
    CHECK(With([](Facts& x) { x.Mat().surface_code = 1; })->audit.skipped == 1 && With([](Facts& x) { x.Mat().surface_code = 1, x.v.list_owner = 2; })->audit.planned.size() == 1);
    { // the list split and the cached path are the target's: not known ends the view
        for (const auto& edit : std::vector<std::function<void(ViewFacts&)>>{[](ViewFacts& x) { x.list_owner.reset(); }, [](ViewFacts& x) { x.slot = AtlasSlots; }}) {
            Facts x;
            edit(x.v);
            Scene s;
            CHECK(!Import(x.v, s) && !ok(AuditView(s.snap, Ok(Select(s.snap, RequestOf(x.v, s))), s.target)));
        }
        for (u32 slot = 0; slot < AtlasSlots; ++slot) { // (a light view's slot is whichever it was given: the lease carries it)
            Facts x;
            x.v.slot = slot;
            Scene s;
            CHECK(!Import(x.v, s) && s.target.slot == slot && ok(AuditView(s.snap, Ok(Select(s.snap, RequestOf(x.v, s))), s.target)));
        }
        Facts x;
        x.v.cached = true;
        Scene s;
        CHECK(!Import(x.v, s) && !ok(Select(s.snap, RequestOf(x.v, s))));
    }
}
void Alpha() {
    const auto cut = [](const std::function<void(Facts&)>& more) { return With([&](Facts& x) { x.Mat().flags = 1, x.Object().base_vertex = 0, more(x); }); };
    const AlphaTest shared = cut([](Facts&) {})->At().alpha_test;
    CHECK(shared.uv_transform == (std::array<float, 4>{2, 3, 4, 5}) && shared.reference == 0.5f && shared.floor == 0.f && !shared.dither && shared.uv == UvSet::First && shared.sampler == 3 && shared.cells == 0);
    const auto p = cut([](Facts&) {});
    CHECK(p->At().variant == DepthVariant::Cutout && p->scene.textures.at(p->At().alpha_texture) == 88 && p->At().uv_offset == 24);
    const auto second = cut([](Facts& x) { x.Mat().word_d0 = 1, x.Mesh().At(Stream::SecondUv) = {0x60000, 800, 8}; });
    CHECK(second->At().alpha_test.uv == UvSet::Second && second->scene.buffers.at(second->At().uv1_buffer).address == 0x60000);
    CHECK(cut([](Facts& x) { x.Mat().word_d0 = 1; })->Blocked() == Code::CutoutInputMissing && cut([](Facts& x) { x.Mat().constants.reset(); })->Blocked() == Code::CutoutInputMissing);
    CHECK(cut([](Facts& x) { x.Mat().texture = 0; })->Blocked() == Code::CutoutInputMissing && cut([](Facts& x) { x.v.sampler = 0; })->Blocked() == Code::CutoutInputMissing);
    // an own program: named by its flag or its word, and only by the hash learned from the game's draws
    const auto own = [&](u32 program, u32 flags, const std::function<void(Facts&)>& more = {}) {
        return With([&](Facts& x) {
            x.Mat().flags = flags, x.Mat().own_word = 1, x.Mat().own_vertex_program = program, x.Object().base_vertex = 0;
            if (more) more(x);
        });
    };
    CHECK(own(0, 0)->Blocked() == Code::UnprovenFeature && own(0x12345678, 0)->audit.planned.empty());
    CHECK(With([](Facts& x) { x.Mat().flags = 0x100; })->Blocked() == Code::UnprovenFeature);
    const AlphaTest a = own(program::OwnA, 0)->At().alpha_test, b = own(program::OwnB, 1)->At().alpha_test, c = own(program::OwnC, 0x11)->At().alpha_test;
    CHECK(a.floor == 0.25f && a.reference == 0.f && !a.dither && a.uv_transform == (std::array<float, 4>{1, 1, 0, 0}));
    CHECK(b.floor == 0.25f && b.reference == 0.5f && !b.dither && b.uv_transform == a.uv_transform);
    CHECK(c.floor == 0.25f && c.reference == 0.5f && c.dither && c.uv_transform == shared.uv_transform && !own(program::OwnC, 0x10)->At().alpha_test.dither);
    CHECK(own(program::OwnA, 0, [](Facts& x) { x.v.second_reference = Nan; })->Blocked() == Code::CutoutInputMissing);
    const auto cells = [&](float n) {
        return own(program::OwnCells, 0, [=](Facts& x) { x.Mat().columns = n, x.Mesh().At(Stream::CellIds) = {0x70000, 1600, 16}, x.Mesh().At(Stream::CellTable) = {0x71000, 64, 4}; });
    };
    const auto four = cells(4);
    CHECK(own(program::OwnCells, 0, [](Facts& x) { (*x.Mat().constants)[6] = 4, x.Mesh().At(Stream::CellIds) = {0x70000, 1600, 16}, x.Mesh().At(Stream::CellTable) = {0x71000, 64, 4}; })->Blocked() == Code::CutoutInputMissing); // (not the first buffer's)
    CHECK(four->At().variant == DepthVariant::CutoutCells && four->At().alpha_test.cells == 4 && four->scene.buffers.at(four->At().cell_ids).address == 0x70000 && four->scene.buffers.at(four->At().cell_table).address == 0x71000);
    CHECK(cells(1)->At().alpha_test.cells == 1 && cells(4096)->At().alpha_test.cells == 4096);
    for (const float n : {0.f, -4.f, 3.5f, 4097.f, Nan}) CHECK(cells(n)->Blocked() == Code::CutoutInputMissing);
}
void Meshes() {
    const auto packed = With([](Facts& x) { x.Mesh().At(Stream::PackedMatrices) = {0x60000, 640, 64}, x.Mesh().At(Stream::PackedIds) = {0x61000, 400, 4}; });
    CHECK(packed->At().variant == DepthVariant::PackedOpaque && packed->scene.buffers.at(packed->At().packed_ids).address == 0x61000 && packed->scene.buffers.at(packed->At().packed_matrices).address == 0x60000);
    CHECK(With([](Facts& x) { x.Mesh().At(Stream::PackedIds) = {0x61000, 400, 4}; })->At().variant == DepthVariant::RigidOpaque); // (the matrices decide)
    CHECK(With([](Facts& x) { x.Mesh().At(Stream::PackedMatrices) = {0x60000, 640, 64}; })->Blocked() == Code::MissingMesh);
    // groups: the rule and the shape from the engine's cull; the pass picks the arguments
    const auto facing = With([](Facts& x) { x.Object().base_vertex = 0, x.Group(53), x.v.pass = 2; });
    CHECK(facing->At().variant == DepthVariant::GroupOpaque && facing->At().source == DrawSource::ProducerList && facing->At().args_offset == 2 * 0x18 && facing->scene.buffers.at(facing->At().list).address == 0x40000);
    const auto sphere = With([](Facts& x) { x.Object().base_vertex = 0, x.Mat().flags = 1, x.Group(0), x.Mesh().At(Stream::BlendWeights) = {0x62000, 1600, 16}; });
    CHECK(sphere->At().variant == DepthVariant::GroupBlendCutout && sphere->At().source == DrawSource::AllInstances && sphere->At().instances == 4 && sphere->scene.buffers.at(sphere->At().blend_weights).address == 0x62000);
    CHECK(With([](Facts& x) { x.Object().base_vertex = 0, x.Group(7); })->audit.planned.empty() && With([](Facts& x) { x.Group(53); })->audit.planned.empty()); // (unknown cull; a base vertex)
    CHECK(With([](Facts& x) { x.Object().base_vertex = 0, x.Object().group = 9; })->audit.planned.empty());                                                   // (its facts were not read)
    const auto rule = [](int cull) {
        const auto p = With([=](Facts& x) { x.Group(cull); });
        const auto* g = FirstGroup(p->scene.snap);
        return std::pair{g->rule, g->shape};
    };
    CHECK(rule(7) == std::pair(GroupRule::Unknown, GroupShape::Unknown) && rule(0) == std::pair(GroupRule::Sphere, GroupShape::Blend) && rule(53) == std::pair(GroupRule::SphereFacing, GroupShape::Rigid));
    // groups with a camera: the engine's own view-projection, bit for bit and whatever the object's transform is; refused without it
    const auto placed = [](bool given) {
        return With([=](Facts& x) {
            x.Object().base_vertex = 0, x.Group(53), x.Object().world[12] = 77.f, x.v.camera = LightCamera{};
            x.v.camera->view = x.v.camera->projection = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            if (given) for (std::size_t i = 0; i < 16; ++i) x.v.camera->view_projection[i] = 0.1f * float(i) + 1.f;
        });
    };
    const auto world = placed(true);
    for (std::size_t r = 0; r < 4; ++r) for (std::size_t c = 0; c < 4; ++c) CHECK(world->At().clip_from_object[4 * r + c] == 0.1f * float(4 * c + r) + 1.f);
    CHECK(placed(false)->audit.planned.empty());
    // the skinned path: drawn from the object's own model once its bounds are ready
    const auto posed = [](bool ready) { return With([=](Facts& x) { x.Object().state_high = x.Object().path = 1, x.Object().skin_ready = ready; }); };
    CHECK(posed(true)->audit.planned.size() == 1 && posed(true)->At().variant == DepthVariant::RigidOpaque && posed(false)->selected == 0);
}
/// The engine's ObjectConstants as it reads: row vectors, world relative to the eye, then the view, then the projection
std::array<float, 16> EngineConstants(const std::array<float, 16>& world, const LightCamera& cam) {
    std::array<float, 16> out{};
    for (std::size_t r = 0; r < 4; ++r) {
        std::array<float, 3> w{world[4 * r], world[4 * r + 1], world[4 * r + 2]};
        if (r == 3) for (std::size_t i = 0; i < 3; ++i) w[i] = w[i] - cam.eye[i];
        std::array<float, 4> t{};
        for (std::size_t c = 0; c < 4; ++c) {
            const float yx = cam.view[4 + c] * w[1] + cam.view[c] * w[0], zw = cam.view[8 + c] * w[2] + (c == 3 ? 1.f : 0.f) * world[4 * r + 3];
            t[c] = yx + zw;
        }
        for (std::size_t c = 0; c < 4; ++c) {
            const float yx = cam.projection[4 + c] * t[1] + cam.projection[c] * t[0], zw = cam.projection[8 + c] * t[2] + cam.projection[12 + c] * t[3];
            out[4 * r + c] = yx + zw;
        }
    }
    return out;
}
void Camera() {
    std::mt19937 rng{6};
    std::uniform_real_distribution<float> unit{-1, 1}, far{-900, 900};
    u32 unequal = 0, other_bits = 0;
    double worst = 0;
    for (int n = 0; n < 200; ++n) {
        Facts f;
        LightCamera cam;
        const float a = unit(rng) * 3, b = unit(rng) * 3;
        cam.view = {std::cos(a), std::sin(a) * std::sin(b), std::sin(a) * std::cos(b), 0, 0, std::cos(b), -std::sin(b), 0, -std::sin(a), std::cos(a) * std::sin(b), std::cos(a) * std::cos(b), 0, 0, 0, 0, 1};
        cam.projection = {1.7f, 0, 0, 0, 0, 1.6f, 0, 0, 0, 0, 1.02f, 1, 0, 0, -0.51f, 0}, cam.eye = {far(rng), far(rng), far(rng)};
        const bool full = n % 4 >= 2; // (no zeros: a real light's matrices leave half of the sums with nothing to round)
        if (full) for (std::size_t i = 0; i < 16; ++i) cam.view[i] += 0.1f * unit(rng), cam.projection[i] += (i < 12 ? 0.1f : 900.f) * unit(rng);
        auto& w = f.Object().world;
        for (std::size_t i = 0; i < 12; ++i) w[i] = i % 4 != 3 ? unit(rng) : 0.f;
        for (std::size_t i = 0; i < 3; ++i) w[12 + i] = cam.eye[i] + 20 * unit(rng);
        w[15] = n % 2 != 0 ? 1.f : std::nextafter(1.f, 2.f); // (both occur in the game)
        f.v.camera = cam, f.Object().component_bypass = true;
        const auto p = Plan(f.v);
        const auto want = EngineConstants(w, cam);
        Mat44 clip{}; // the same transform multiplied out: eye shift, view, projection
        for (std::size_t r = 0; r < 4; ++r) {
            for (std::size_t c = 0; c < 4; ++c) {
                for (std::size_t k = 0; k < 4; ++k) {
                    const float v = r < 3 ? cam.view[4 * r + k] : (k == 3 ? 1.f : -(cam.eye[0] * cam.view[k] + cam.eye[1] * cam.view[4 + k] + cam.eye[2] * cam.view[8 + k]));
                    clip[4 * r + c] += v * cam.projection[4 * k + c];
                }
            }
        }
        const auto direct = policy::ClipFromObject(clip, p->scene.snap.Get<InstanceRec>(p->At().instance)->world);
        for (std::size_t r = 0; r < 4; ++r) {
            for (std::size_t c = 0; c < 4; ++c) {
                const float got = p->At().clip_from_object[4 * c + r], e = want[4 * r + c], d = direct[4 * c + r];
                unequal += std::memcmp(&got, &e, 4) != 0;
                if (full) continue;
                other_bits += std::memcmp(&d, &e, 4) != 0, worst = std::max(worst, double(std::fabs(d - e)));
            }
        }
    }
    CHECK(unequal == 0);
    CHECK(other_bits > 100 && worst < 0.01); // (the multiplied-out matrix says the same but not in the same bits: why the camera is carried)
}
void Images() {
    std::vector<float> a(64, 1.f), b = a;
    const auto same = CompareDepth(a, b, 8, 1.f);
    CHECK(same.texels == 64 && same.differing == 0 && same.drawn_ours == 0 && same.max_abs == 0.f && same.x1 == 0);
    a[10] = b[10] = 0.5f;                                      // both
    a[19] = 0.5f, b[19] = std::nextafter(0.5f, 1.f);           // one step closer
    a[29] = 0.75f, b[29] = 0.25f;                              // farther
    a[28] = 0.25f, b[28] = 0.5f;                               // closer
    a[38] = 0.5f, b[44] = 0.5f;                                // one side each
    const auto d = CompareDepth(a, b, 8, 1.f);
    CHECK(d.differing == 5 && d.closer == 3 && d.farther == 2 && d.only_ours == 1 && d.only_theirs == 1 && d.drawn_ours == 5 && d.drawn_theirs == 5);
    CHECK(d.max_abs == 0.5f && d.max_steps > 1000000 && d.x0 == 3 && d.y0 == 2 && d.x1 == 6 && d.y1 == 5);
    std::vector<float> c = b;
    c[19] = 0.5f; // (one step)
    CHECK(CompareDepth(c, b, 8, 1.f).max_steps == 1 && CompareDepth(c, b, 8, 1.f).differing == 1);
    a = b, a[0] = -0.f, b[0] = 0.f;
    CHECK(CompareDepth(a, b, 8, 1.f).differing == 1 && CompareDepth(a, b, 8, 1.f).max_steps == 0); // (bits, not values)
    a[0] = Nan;
    CHECK(std::isnan(CompareDepth(a, b, 8, 1.f).max_abs));
    CHECK(CompareDepth(std::span{a}.first(63), b, 8, 1.f).differing == 64);
}
} // namespace
void RunS6() {
    Descriptors(), Plain(), Alpha(), Meshes(), Camera(), Images();
}
} // namespace shadow::test
