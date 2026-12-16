// SPDX-License-Identifier: GPL-2.0-or-later
// S8: hidden sections. Whatever is left out, the depth map must be the one of the whole view, bit for bit, through any edits and late answers.
#include <deque>
#include <random>
#include "raster.h"
#include "shadow_scene/hidden.h"

namespace shadow::test {
namespace {
struct Stage8 : World {
    Key cut, texture, cut_mesh, posed_mesh;
    std::vector<Key> objects;
    Stage8() {
        texture = Ok(store.Create(ResourceRec{4096, Provenance::Asset}));
        MaterialRec m;
        m.alpha = AlphaMode::Cutout, m.alpha_texture = texture, m.provenance = Provenance::Asset, m.program = VertexProgram::SharedDepth;
        m.alpha_test.reference = 0.5f, m.alpha_test.uv_transform = {1, 1, 0, 0}, m.alpha_test.sampler = 1;
        cut = Ok(store.Create(m));
        MeshRec r;
        r.render_data = true, r.index_buffer = ib, r.vertex_buffer = vb, r.vertex_stride = 32, r.uv_offset = 24, r.position = PositionFormat::Float3, r.fetch = VertexFetch::Plain;
        r.sections = {{Topology::TriangleList, 0, 36, 0, cut}}, r.provenance = Provenance::Asset;
        cut_mesh = Ok(store.Create(r));
    }
    InstanceRec Box(Key m, Vec3 at, Vec3 size) const {
        InstanceRec o = Object(m, 0);
        o.world = {size[0], 0, 0, at[0], 0, size[1], 0, at[1], 0, 0, size[2], at[2]};
        for (std::size_t i = 0; i < 3; ++i) o.bounds.lo[i] = at[i] - size[i] / 2, o.bounds.hi[i] = at[i] + size[i] / 2;
        return o;
    }
    Pass Whole() {
        const Snapshot s = Seal();
        TargetLease t = Target(s);
        t.size = Raster::N, t.depth.raster[0].cull = CullMode::None;
        return Ok(Describe(s, Ok(Select(s, View())), t));
    }
    Raster Draw(const Pass& p) const {
        ResourceTable t{p.stamp};
        t.Set(State(ib, 10, 4096)), t.Set(State(vb, 11, 65536)), t.Set(State(atlas, 12, 2048ull * 2048 * 4, true)), t.Set(State(texture, 13, 4096, true));
        CompileOptions one;
        one.packets_per_span = 4096;
        const Schedule s = Ok(Compile(p, t, one));
        Unit u{s};
        for (u32 i = 0; i < s->spans.size(); ++i) CHECK(!u.Deliver(Ok(RecordSpan(s, i))));
        Raster r{CubeVertices, CubeIndices};
        r.alpha = [](float a, float b) { return static_cast<int>(std::floor(a * 4) + std::floor(b * 4)) % 2 == 0 ? 1.f : 0.f; };
        CHECK(!u.Commit(r, Live{1, atlas}));
        return r;
    }
};
void AlwaysTheWholeImage() {
    Stage8 w;
    std::mt19937 rng{8};
    const auto unit = [&] { return static_cast<float>(rng() % 2001) / 1000.f - 1.f; };
    const auto box = [&](bool wall) {
        return wall ? w.Box(w.mesh, {unit() * 3, unit() * 3, -2 + unit()}, {4 + unit(), 4 + unit(), 0.5f})
                    : w.Box(rng() % 3 == 0 ? w.cut_mesh : w.mesh, {unit() * 4, unit() * 4, unit() * 4}, {1 + unit() / 2, 1 + unit() / 2, 1 + unit() / 2});
    };
    for (u32 i = 0; i < 40; ++i) w.objects.push_back(Ok(w.store.Create(box(i < 5))));
    HiddenSections hidden{{.still = 3, .again = 25, .growth = 4}};
    struct Answer { u64 number; std::vector<u32> samples; u32 wait; };
    std::deque<Answer> late;
    u32 different = 0, left_out = 0, measures = 0, same = 0, rested = 0, again = 0;
    for (u32 frame = 0; frame < 500; ++frame) {
        Key touched{};
        if (frame % 3 == 0 && frame % 100 > 40) { // (a quiet stretch, then edits)
            const std::size_t i = rng() % w.objects.size();
            if (const u32 what = rng() % 4; what == 0) {
                (void)w.store.Remove<InstanceRec>(w.objects[i], Provenance::Fixture), w.objects[i] = Ok(w.store.Create(box(i < 5)));
            } else {
                touched = w.objects[i];
                CHECK(!w.store.Update(w.objects[i], box(i < 5)));
            }
        }
        const Pass whole = w.Whole();
        while (!late.empty() && late.front().wait-- == 0) hidden.Deliver(late.front().number, late.front().samples), late.pop_front();
        Pass ours = whole;
        std::vector<Key> resting;
        for (const auto& [i, k] : hidden.Resting()) {
            const bool casts = std::any_of(whole.packets.begin(), whole.packets.end(), [&](const Packet& p) { return p.instance == k; });
            if (casts && !(k == touched) && frame % 7 != 0) resting.push_back(k);
        }
        std::erase_if(ours.packets, [&](const Packet& p) { return std::find(resting.begin(), resting.end(), p.instance) != resting.end(); });
        const bool can = rng() % 5 != 0;
        auto o = hidden.Apply(ours, can, resting);
        rested += static_cast<u32>(resting.size());
        if (o.again) ours = whole, o = hidden.Apply(ours, can), ++again;
        CHECK(!o.again);
        CHECK(whole.packets.size() + o.probes == ours.packets.size() + o.left_out && (o.measure == 0 || o.left_out == 0));
        const Raster full = w.Draw(whole), less = w.Draw(ours);
        different += full.depth != less.depth, left_out += o.left_out, same += o.left_out == 0;
        if (o.measure != 0) {
            ++measures;
            auto samples = less.samples;
            samples.resize(o.probes);
            if (rng() % 8 == 0) hidden.Drop(o.measure);
            else late.push_back({o.measure, samples, static_cast<u32>(rng() % 4)});
        }
    }
    CHECK(different == 0);
    CHECK(rested > 1000 && again > 2);
    CHECK(left_out > 2000 && measures > 10 && same > 20 && hidden.Now().broken > 5); // (it does leave sections out, and it does let go)
}
/// One wall, one box behind it: the answer holds exactly as long as both stay as they were
struct Pair8 {
    Stage8 w;
    Key wall, box;
    HiddenSections h{{.still = 2, .again = 1000, .growth = 1}};
    explicit Pair8(bool cutout_wall = false) {
        wall = Ok(w.store.Create(w.Box(cutout_wall ? w.cut_mesh : w.mesh, {0, 0, -2}, {4, 4, 1})));
        box = Ok(w.store.Create(w.Box(w.mesh, {0, 0, 2}, {1, 1, 1})));
    }
    HiddenSections::Outcome Frame(bool can = true, bool answer = true) {
        Pass p = w.Whole();
        const auto o = h.Apply(p, can);
        const Raster r = w.Draw(p);
        if (o.measure != 0 && answer) h.Deliver(o.measure, r.samples);
        return o;
    }
    bool Settle() {
        for (u32 i = 0; i < 8; ++i) if (Frame().left_out == 1) return true;
        return false;
    }
};
void Holding() {
    {
        Pair8 p;
        CHECK(p.Settle() && p.h.Now().hidden == 1 && p.h.Now().witnesses == 1);
        CHECK(p.Frame().left_out_indices == 36);
        CHECK(!p.w.store.Update(p.wall, p.w.Box(p.w.mesh, {3, 0, -2}, {4, 4, 1})));
        CHECK(p.Frame().left_out == 0 && !p.h.Now().holds && p.h.Now().broken == 1); // the wall moved
        CHECK(!p.w.store.Update(p.wall, p.w.Box(p.w.mesh, {0, 0, -2}, {4, 4, 1})));
        CHECK(p.Frame().left_out == 0 && p.Settle());
        CHECK(!p.w.store.Remove<InstanceRec>(p.wall, Provenance::Fixture));
        CHECK(p.Frame().left_out == 0); // the wall is gone
    }
    {
        Pair8 p;
        CHECK(p.Settle());
        CHECK(!p.w.store.Update(p.box, p.w.Box(p.w.mesh, {0, 0, -4}, {1, 1, 1})));
        CHECK(p.Frame().left_out == 0 && p.h.Now().holds); // the box came out; the wall still holds for others
        LightRec l = CubeLight();
        CHECK(p.Settle() == false);                        // (and it is in front now)
        CHECK(!p.w.store.Update(p.box, p.w.Box(p.w.mesh, {0, 0, 3}, {1, 1, 1})) && p.Settle());
        l.clip_from_world[12] = 0.01f;
        CHECK(!p.w.store.Update(p.w.light, l));
        CHECK(p.Frame().left_out == 0 && !p.h.Now().holds); // the light moved
    }
    { // an answer about what is not there any more: the box changed while it was on its way
        Pair8 p;
        HiddenSections::Outcome o;
        for (u32 i = 0; i < 8 && o.measure == 0; ++i) o = p.Frame(true, false);
        CHECK(o.probes == 2 && !p.w.store.Update(p.box, p.w.Box(p.w.mesh, {0, 0, -4}, {1, 1, 1})));
        CHECK(p.Frame().measure == 0); // (one at a time)
        p.h.Deliver(o.measure, std::array<u32, 2>{1, 0});
        p.h.Deliver(o.measure, std::array<u32, 2>{0, 0}); // (twice: the second is not listened to)
        CHECK(p.Frame(false).left_out == 0);
        p.h.Deliver(99, std::array<u32, 2>{0, 0});
        CHECK(p.Frame(false).left_out == 0);
    }
    { // a wall with holes is no witness: what is behind it stays
        Pair8 p{true};
        CHECK(!p.Settle() && p.h.Now().delivered > 0 && p.h.Now().hidden == 0);
    }
    { // never without free queries; an answer of the wrong size is dropped
        Pair8 p;
        for (u32 i = 0; i < 8; ++i) CHECK(p.Frame(false).measure == 0);
        const auto o = p.Frame(true, false);
        CHECK(o.measure != 0);
        p.h.Deliver(o.measure, std::array<u32, 1>{0});
        CHECK(p.h.Now().dropped == 1 && !p.h.Now().holds);
    }
    { // a pose is never still
        Pair8 p;
        for (u32 i = 0; i < 10; ++i) {
            Pass v = p.w.Whole();
            for (Packet& k : v.packets) k.posed = true;
            CHECK(p.h.Apply(v, true).measure == 0);
        }
    }
}
} // namespace
void RunS8() {
    AlwaysTheWholeImage(), Holding();
}
} // namespace shadow::test
