// SPDX-License-Identifier: GPL-2.0-or-later
// S9: the still layer. Copying it and drawing the rest must give the depth map of the whole view, bit for bit, through any edits; and a write to anything
// behind it must never go unseen, wherever it falls between the planner, the stream and the writer's own steps.
#include <deque>
#include <random>
#include "shadow_scene/content.h"
#include "shadow_scene/still.h"
#include "stage.h"

namespace shadow::test {
namespace {
PassFacts FactsOf(const Pass& p, const LightRec& l, float second = 0.5f, u64 sampler = 1) {
    return {.camera = l.camera, .clip_from_world = l.clip_from_world, .second_reference = second, .sampler = sampler, .depth = p.target.depth, .atlas = p.target.atlas, .size = p.target.size};
}
void AlwaysTheWholeImage() {
    Stage8 w;
    std::mt19937 rng{9};
    const auto unit = [&] { return static_cast<float>(rng() % 2001) / 1000.f - 1.f; };
    const auto box = [&] { return w.Box(rng() % 3 == 0 ? w.cut_mesh : w.mesh, {unit() * 4, unit() * 4, unit() * 4}, {1 + unit() / 2, 1 + unit() / 2, 1 + unit() / 2}); };
    for (u32 i = 0; i < 40; ++i) w.objects.push_back(Ok(w.store.Create(box())));
    StillLayer still{{.still = 3, .pause = 4, .growth = 10, .least = 20, .shun = 15, .retry = 12}};
    LightRec light = CubeLight();
    std::vector<float> layer;
    u64 holds = 0;
    float second = 0.5f;
    u64 sampler = 1;
    u32 different = 0, copied = 0, made = 0, rested = 0, again = 0, refused = 0, left_out = 0, rejected = 0;
    for (u32 frame = 0; frame < 900; ++frame) {
        Key touched{};
        if (frame % 3 == 0 && frame % 100 > 50) { // (a quiet stretch, then edits)
            const std::size_t i = rng() % w.objects.size();
            if (const u32 what = rng() % 4; what == 0) {
                (void)w.store.Remove<InstanceRec>(w.objects[i], Provenance::Fixture), w.objects[i] = Ok(w.store.Create(box()));
            } else {
                touched = w.objects[i];
                CHECK(!w.store.Update(w.objects[i], box()));
            }
        }
        if (frame % 211 == 210) { // the light moves
            light.clip_from_world[12] += 0.01f;
            CHECK(!w.store.Update(w.light, light));
        }
        if (frame % 97 == 96) {
            std::vector<StillLayer::Name> names;
            for (const auto& [i, k] : still.Resting()) if (names.size() < 2) names.push_back({k, 0});
            still.Reject(names), rejected += static_cast<u32>(names.size());
        }
        if (frame % 61 == 60) ++sampler;
        if (frame % 131 == 130) { // the second reference, as the live side gives it to every cutout material: above 1 nothing of them is left
            second = second < 1 ? 2.f : 0.5f;
            MaterialRec m = *w.Seal().Get<MaterialRec>(w.cut);
            m.alpha_test.floor = second;
            CHECK(!w.store.Update(w.cut, m));
        }
        const Pass whole = w.Whole();
        Pass ours = whole;
        std::vector<Key> resting;
        for (const auto& [i, k] : still.Resting()) {
            const bool casts = std::any_of(whole.packets.begin(), whole.packets.end(), [&](const Packet& p) { return p.instance == k; });
            if (casts && !(k == touched) && frame % 7 != 0) resting.push_back(k);
        }
        std::erase_if(ours.packets, [&](const Packet& p) { return std::find(resting.begin(), resting.end(), p.instance) != resting.end(); });
        const auto may = [&](const Packet& p) { const bool no = p.instance.index % 11 == 5 && frame > 300; refused += no; return !no; };
        auto o = still.Apply(ours, FactsOf(whole, light, second, sampler), resting, may);
        rested += static_cast<u32>(resting.size());
        if (o.again) ours = whole, o = still.Apply(ours, FactsOf(whole, light, second, sampler), {}, may), ++again;
        CHECK(!o.again && ours.keep == (o.layer != 0) && ours.packets.size() + o.left_out == whole.packets.size());
        if (o.made) layer = w.Draw(o.still).depth, holds = o.layer, ++made;
        CHECK(o.layer == 0 || holds == o.layer);
        const Raster full = w.Draw(whole), less = w.Draw(ours, o.layer != 0 ? &layer : nullptr);
        different += full.depth != less.depth, left_out += o.left_out, copied += o.layer != 0 && !o.made;
    }
    CHECK(different == 0);
    CHECK(copied > 400 && made > 20 && rested > 5000 && again > 2 && refused > 5 && rejected > 5 && left_out > 10000);
    CHECK(still.Now().lost_members > 10 && still.Now().grown > 3 && still.Now().forgotten > 2 && still.Now().alpha_changes > 10 && still.Now().settled > 3);
}

/// The stream: writers, the planner and the resolver take their steps in any order. What a job shows must be what lies in front of it in the stream.
struct Steps {
    bool before{true};   ///< false: a write is announced only once it is in the stream
    bool closes{true};   ///< false: a label covers writes that are still on their way
    bool by_label{true}; ///< false: the job asks with the clock of when it runs instead of its label
    u32 wrong{}, copies{}, makes{}, draws{}, rewritten{};
    void Run(u32 seed) {
        std::mt19937 rng{seed};
        constexpr std::size_t N = 4;
        ContentClock clock;
        LayerBook book;
        std::array<u64, N> stamp{};
        std::array<u32, N> bytes{};
        struct Entry { bool job{}; std::size_t buffer{}; u32 value{}; u64 serial{}, label{}; };
        std::deque<Entry> stream;
        struct Writer { u32 step{}; std::size_t buffer{}; u64 stamp{}; } writers[2];
        u64 planned_label = 0, serial = 0;
        bool planned = false;
        std::array<u32, N> image{};
        u32 value = 0;
        bool watched = true;
        for (u32 i = 0; i < 4000; ++i) {
            switch (const u32 what = rng() % 8; what) {
            case 0: case 1: { // a writer's next step
                Writer& w = writers[what];
                if (w.step == 0) {
                    if (rng() % 24 != 0) break;
                    w.buffer = rng() % N;
                    if (before) stamp[w.buffer] = std::max(stamp[w.buffer], w.stamp = clock.Begin());
                    if (before && !closes) clock.End(w.stamp);
                } else if (w.step == 1) {
                    stream.push_back({.buffer = w.buffer, .value = ++value});
                } else if (!before) {
                    stamp[w.buffer] = std::max(stamp[w.buffer], w.stamp = clock.Begin()), clock.End(w.stamp);
                } else {
                    clock.End(w.stamp);
                }
                w.step = (w.step + 1) % 3;
                break;
            }
            case 2: if (!planned) planned_label = clock.Label(), planned = true; break;
            case 3: if (planned) stream.push_back({.job = true, .serial = ++serial, .label = planned_label}), planned = false; break;
            case 4: if (rng() % 50 == 0) watched = !watched; break;
            default: { // the resolver
                if (stream.empty()) break;
                const Entry e = stream.front();
                stream.pop_front();
                if (!e.job) {
                    bytes[e.buffer] = e.value;
                    break;
                }
                const auto use = book.Decide(e.serial, 1, by_label ? e.label : clock.Label(), [&](u64 label) { return std::all_of(stamp.begin(), stamp.end(), [&](u64 s) { return s <= label; }); }, [&] { return watched; });
                if (use == LayerBook::Use::Make) image = bytes;
                copies += use == LayerBook::Use::Copy, makes += use == LayerBook::Use::Make, draws += use == LayerBook::Use::Draw;
                wrong += (use == LayerBook::Use::Copy ? image : bytes) != bytes;
            }
            }
        }
        rewritten += static_cast<u32>(book.Rewritten());
    }
};
void NoWriteUnseen() {
    Steps right, late, early, unlabelled;
    late.before = false, early.closes = false, unlabelled.by_label = false;
    for (u32 seed = 1; seed <= 60; ++seed) right.Run(seed), late.Run(seed), early.Run(seed), unlabelled.Run(seed);
    std::printf("  stream steps: wrong %u copies %u makes %u draws %u rewritten %u | without: before %u after %u label %u\n", right.wrong, right.copies, right.makes, right.draws, right.rewritten, late.wrong, early.wrong, unlabelled.wrong);
    CHECK(right.wrong == 0 && right.copies > 2000 && right.makes > 500 && right.draws > 100 && right.rewritten > 500);
    CHECK(late.wrong > 0 && early.wrong > 0 && unlabelled.wrong > 0); // (each of the three rules is needed: without it a stale layer is shown)
    LayerBook b;
    const auto yes = [](auto...) { return true; };
    const auto no = [](auto...) { return false; };
    using Use = LayerBook::Use;
    CHECK(b.Decide(1, 0, 5, yes, yes) == Use::Make); // (layer 0 is none: nothing to copy)
    CHECK(b.Decide(2, 0, 5, yes, yes) == Use::Make);
    CHECK(b.Decide(3, 7, 5, yes, yes) == Use::Make && b.Holds() == 7);
    CHECK(b.Decide(4, 7, 9, [](u64 l) { return l == 5; }, yes) == Use::Copy); // (asked with the label of the layer, not of the job)
    CHECK(b.Decide(4, 7, 9, yes, yes) == Use::Draw && b.Decide(3, 8, 9, yes, yes) == Use::Draw && b.Holds() == 7);
    CHECK(b.Decide(5, 7, 9, no, no) == Use::Draw && b.Holds() == 0 && b.Rewritten() == 1);
    CHECK(b.Decide(6, 7, 9, yes, yes) == Use::Make);
    b.Forget();
    CHECK(b.Decide(7, 7, 9, yes, yes) == Use::Make && b.Decide(8, 8, 9, yes, yes) == Use::Make && b.Decide(9, 8, 9, yes, no) == Use::Copy);
}

Key K(u32 index, u32 generation = 1) {
    return {1, index, generation, Kind::Instance};
}
struct Hand9 {
    StillLayer s;
    Pass p;
    PassFacts f;
    explicit Hand9(const StillLayer::Options& o) : s(o) { p.viewport = {0, 0, 2048, 2048}, f.size = 2048, f.camera = LightCamera{}; }
    Packet& Add(u32 instance, u32 section = 0, u32 indices = 100) {
        Packet k;
        k.instance = K(instance), k.section = section, k.index_count = indices;
        return p.packets.emplace_back(k);
    }
    StillLayer::Outcome Frame(std::span<const Key> resting = {}, Pass* drawn = nullptr, const std::function<StillLayer::Admission(const Packet&)>& may = {}) {
        Pass v = p;
        std::erase_if(v.packets, [&](const Packet& k) { return std::find(resting.begin(), resting.end(), k.instance) != resting.end(); });
        auto o = s.Apply(v, f, resting, may);
        if (drawn != nullptr) *drawn = std::move(v);
        return o;
    }
};
void Rules() {
    const StillLayer::Options o{.still = 3, .pause = 5, .growth = 50, .least = 30, .shun = 10, .retry = 10};
    { // three frames the same, then in; groups, poses and probes never
        Hand9 t{o};
        t.Add(1, 0, 300), t.Add(2).source = DrawSource::AllInstances, t.Add(3).source = DrawSource::ProducerList, t.Add(4).posed = true;
        for (u32 i = 0; i < 3; ++i) CHECK(t.Frame().layer == 0);
        Pass rest;
        const auto x = t.Frame({}, &rest);
        CHECK(x.made && x.layer == 1 && x.still.packets.size() == 1 && !x.still.keep && rest.keep && rest.packets.size() == 3 && x.left_out == 1 && x.left_out_indices == 300);
        CHECK(t.s.Resting().size() == 1 && t.s.Resting().contains(1));
        const auto y = t.Frame();
        CHECK(!y.made && y.layer == 1 && y.left_out == 1);
    }
    { // less than its share: no layer, and no pause is waited for nothing
        Hand9 t{o};
        t.Add(1, 0, 29), t.Add(2, 0, 71).posed = true;
        for (u32 i = 0; i < 12; ++i) CHECK(t.Frame().layer == 0);
        t.p.packets[0].index_count = 31;
        u32 at = 0;
        for (u32 i = 1; i < 20 && at == 0; ++i) if (t.Frame().made) at = i;
        CHECK(at >= 4 && at <= 9);
    }
    { // growth: waits for its share and for the pause
        Hand9 t{o};
        t.Add(1);
        while (!t.Frame().made) {}
        t.Add(2, 0, 49);
        for (u32 i = 0; i < 20; ++i) CHECK(!t.Frame().made);
        t.Add(3, 0, 1);
        for (u32 i = 0; i < 3; ++i) CHECK(!t.Frame().made);
        const auto x = t.Frame();
        CHECK(x.made && x.layer == 2 && x.left_out == 3 && t.s.Now().grown == 1);
        t.Add(4, 0, 100);
        u32 at = 0;
        for (u32 i = 1; i < 20 && at == 0; ++i) if (t.Frame().made) at = i;
        CHECK(at == 5); // (old enough after four, but the layer is only five frames old then)
    }
    { // a member changes, goes, comes back: a new layer at once without it, and the others stay in
        Hand9 t{o};
        t.Add(1), t.Add(2), t.Add(3);
        while (!t.Frame().made) {}
        t.p.packets[1].first_index = 3;
        auto x = t.Frame();
        CHECK(x.made && x.left_out == 2 && t.s.Now().lost_members == 1 && !t.s.Resting().contains(2));
        const Packet gone = t.p.packets[2];
        t.p.packets.pop_back();
        x = t.Frame();
        CHECK(x.made && x.left_out == 1);
        t.p.packets.push_back(gone);
        CHECK(t.Frame().left_out == 1); // (it starts anew)
    }
    { // ... and waits as long as a new one, however short it was away
        Hand9 t{{.still = 8, .pause = 2, .growth = 10, .least = 30, .shun = 10, .retry = 10}};
        t.Add(1), t.Add(2);
        while (!t.Frame().made) {}
        const Packet gone = t.p.packets.back();
        t.p.packets.pop_back(), (void)t.Frame(), t.p.packets.push_back(gone);
        for (u32 i = 0; i < 8; ++i) CHECK(t.Frame().left_out == 1);
        CHECK(t.Frame().left_out == 2);
    }
    { // an instance rests only when all of it is in the layer; a rested member that is lost for another reason is drawn from what is known of it
        Hand9 t{o};
        t.Add(1, 0), t.Add(1, 1).posed = true, t.Add(2, 0), t.Add(2, 1), t.Add(3);
        while (!t.Frame().made) {}
        CHECK(t.s.Resting().size() == 2 && t.s.Resting().contains(2) && t.s.Resting().contains(3));
        const std::array<Key, 1> two{K(2)};
        auto x = t.Frame(two);
        CHECK(!x.again && x.left_out == 4 && x.left_out_indices == 400);
        t.p.packets[0].first_index = 3; // (instance 1's member changes while 2 rests)
        Pass rest;
        x = t.Frame(two, &rest);
        CHECK(x.made && x.still.packets.size() == 3 && rest.packets.size() == 2 && x.still.packets[0].instance == K(2));
        t.p.packets[4].index_count = 100000; // (now the layer is not worth it: the resting one comes back into the pass)
        x = t.Frame(two, &rest);
        CHECK(x.layer == 0 && !x.again && rest.packets.size() == 5 && !rest.keep);
    }
    { // resting is refused when it cannot be known: another generation, the light changed, away for a frame; a refused try notes nothing
        Hand9 t{o};
        t.Add(1), t.Add(2);
        while (!t.Frame().made) {}
        const std::array<Key, 1> two{K(2)}, other{K(2, 2)};
        CHECK(t.Frame(other).again && !t.Frame(two).again);
        t.f.size = 1024;
        CHECK(t.Frame(two).again);
        t.f.size = 2048;
        CHECK(!t.Frame(two).again);
        Pass without = t.p;
        without.packets.pop_back();
        Pass v = without;
        (void)t.s.Apply(v, t.f, {}, {}); // (2 is not cast this frame)
        CHECK(t.Frame(two).again);
    }
    for (u32 what = 0; what < 12; ++what) { // anything every packet depends on: nothing of it holds
        Hand9 t{o};
        t.Add(1);
        while (!t.Frame().made) {}
        CHECK(t.Frame().layer != 0);
        switch (what) {
        case 0: t.f.camera->view[3] = 1; break;
        case 1: t.f.camera->projection[3] = 1; break;
        case 2: t.f.camera->eye[0] = 1; break;
        case 3: t.f.camera->view_projection[3] = 1; break;
        case 4: t.f.camera.reset(); break;
        case 5: t.f.clip_from_world[0] = 2; break;
        case 6: t.f.depth.write = false; break;
        case 7: t.f.depth.depth_clip = false; break;
        case 8: t.f.atlas = K(9); break;
        case 9: t.f.size = 1024; break;
        case 10: t.f.depth.raster[1].bias_slope = 1, t.f.depth.front = FrontFace::Clockwise; break;
        default: t.f.depth.compare = CompareOp::Less; break;
        }
        CHECK(t.Frame().layer == 0 && t.s.Now().forgotten == 1 && t.s.Resting().empty());
    }
    { // refused by `may_join`: asked again soon, then less and less often; rejected: out at once, until two looks find the same
        Hand9 t{{.still = 3, .pause = 1, .growth = 10, .least = 30, .shun = 10, .retry = 2}};
        t.Add(1), t.Add(2);
        std::vector<u32> asked;
        u32 at = 0;
        const auto not_two = [&](const Packet& k) { if (k.instance.index == 2) asked.push_back(at); return k.instance.index != 2; };
        for (; at < 60; ++at) (void)t.Frame({}, nullptr, not_two);
        CHECK(t.s.Now().members == 1 && asked.size() > 5 && asked[1] - asked[0] == 2 && asked[2] - asked[1] == 4 && asked[3] - asked[2] == 8 && asked[4] - asked[3] == 10 && asked[5] - asked[4] == 10);
        for (u32 i = 0; i < 12; ++i) (void)t.Frame();
        CHECK(t.s.Now().members == 2); // (allowed now)
        u64 content = 5;
        std::vector<u32> looks;
        const auto look = [&](const Packet& k) { if (k.instance.index == 1) looks.push_back(at); return StillLayer::Admission{true, content}; };
        const std::array<StillLayer::Name, 3> name{{{K(1), 0}, {K(77), 0}, {K(2, 2), 0}}}; // (nobody; another generation than the one that is there)
        t.s.Reject(name);
        CHECK(!t.s.Resting().contains(1) && t.s.Resting().contains(2) && t.s.Now().rejected == 1);
        const auto x = t.Frame({}, nullptr, look);
        CHECK(x.made && x.left_out == 1 && x.still.packets[0].instance == K(2) && t.s.Now().now[StillLayer::Proving].sections == 1);
        for (at = 1; at < 45; ++at) { ++content; CHECK(!t.Frame({}, nullptr, look).made); } // (written all the time: it stays out, and is looked at seldom)
        CHECK(looks.size() == 4 && looks[1] - looks[0] == 10 && t.s.Now().settled == 0);
        u32 joined = 0;
        for (u32 i = 1; i < 40 && joined == 0; ++i, ++at) if (t.Frame({}, nullptr, look).made) joined = i;
        CHECK(joined > 10 && joined <= 20 && t.s.Now().members == 2 && t.s.Now().settled == 1);
        t.s.Forget();
        CHECK(!t.s.Now().holds && t.s.Resting().empty() && t.Frame().layer == 0);
    }
    { // what was said of an instance is not said of the next one in its place, nor of other buffers
        for (u32 what = 0; what < 4; ++what) {
            Hand9 t{{.still = 3, .pause = 1, .growth = 10, .least = 30, .shun = 100, .retry = 2}};
            t.Add(1), t.Add(2);
            while (!t.Frame().made) {}
            const std::array<StillLayer::Name, 1> one{{{K(1), 0}}};
            t.s.Reject(one);
            CHECK(t.Frame().left_out == 1);
            if (what == 0) t.p.packets[0].instance = K(1, 2);
            if (what == 1) t.p.packets[0].vertex_buffer = K(5);
            if (what == 2) t.p.packets[0].index_buffer = K(5);
            if (what == 3) t.p.packets[0].clip_from_object[3] = 7; // (moved: the same bytes)
            u32 left = 0;
            for (u32 i = 0; i < 6; ++i) left = t.Frame().left_out;
            CHECK(left == (what == 3 ? 1u : 2u));
            if (what == 0) {
                t.s.Reject(one);
                CHECK(t.Frame().left_out == 2); // (late news of the one before)
            }
        }
    }
    for (u32 what = 0; what < 2; ++what) { // what only the alpha test reads: the opaque ones stay as they are, the others start anew
        Hand9 t{o};
        t.Add(1, 0, 300), t.Add(2).variant = DepthVariant::Cutout, t.Add(3, 0, 300);
        while (!t.Frame().made) {}
        const std::array<Key, 1> opaque{K(3)}, cut{K(2)};
        CHECK(t.Frame(cut).left_out == 3);
        if (what == 0) t.f.second_reference = 2;
        else t.f.sampler = 2;
        CHECK(t.Frame(cut).again); // (not described: its answer is not known)
        auto x = t.Frame(opaque);
        CHECK(!x.again && x.made && x.left_out == 2 && x.still.packets.size() == 2 && !IsCutout(x.still.packets[0].variant) && !IsCutout(x.still.packets[1].variant));
        CHECK(t.s.Now().forgotten == 0 && t.s.Now().alpha_changes == 1 && !t.s.Resting().contains(2));
        CHECK(!t.Frame(opaque).made);
        if (what == 0) t.f.second_reference = 3;
        else t.f.sampler = 3;
        x = t.Frame(opaque); // (no cutout in the layer: it is as good as before)
        CHECK(!x.again && !x.made && x.left_out == 2 && t.s.Now().alpha_changes == 2);
        for (u32 i = 0; i < 2; ++i) CHECK(t.Frame().left_out == 2);
    }
    { // a layer has to be worth its copy; and after a while a little growth is enough
        Hand9 t{{.still = 3, .pause = 2, .growth = 50, .least = 0, .late = 20, .worth = 1000}};
        t.Add(1, 0, 999);
        for (u32 i = 0; i < 10; ++i) CHECK(t.Frame().layer == 0);
        CHECK(t.s.Now().tries == 0 && t.s.Now().unworthy > 0);
        t.Add(2, 0, 1);
        while (!t.Frame().made) {}
        CHECK(t.s.Now().members == 2);
        t.Add(3, 0, 10);
        u32 at = 0;
        for (u32 i = 1; i < 40 && at == 0; ++i) if (t.Frame().made) at = i;
        CHECK(at == 20 && t.s.Now().members == 3);
        t.Add(4, 0, 9);
        for (u32 i = 0; i < 40; ++i) CHECK(!t.Frame().made); // (less than one per cent)
        t.p.packets[0].first_index = 3;
        CHECK(t.Frame().layer == 0 && t.s.Now().too_small == 1); // (without the large one it is not worth it)
    }
    { // a member `may_join` refuses at a later layer while its instance rests: back in the pass
        Hand9 t{o};
        t.Add(1), t.Add(2), t.Add(3);
        while (!t.Frame().made) {}
        const std::array<Key, 2> rest{K(2), K(3)};
        t.p.packets[0].first_index = 3;
        Pass drawn;
        const auto x = t.Frame(rest, &drawn, [](const Packet& k) { return k.instance.index != 3; });
        CHECK(x.made && x.left_out == 1 && drawn.packets.size() == 2 && drawn.packets[1].instance == K(3));
    }
    { // a pass that keeps the slot's depth says so to the recorder
        Stage8 w;
        (void)w.store.Create(w.Box(w.mesh, {0, 0, 0}, {1, 1, 1}));
        Pass p = w.Whole();
        p.keep = true;
        const std::vector<float> near(Raster::N * Raster::N, 0.f), far(Raster::N * Raster::N, 1.f);
        CHECK(w.Draw(p, &near).depth == near);
        p.keep = false;
        const auto cleared = w.Draw(p, &near).depth;
        p.keep = true;
        CHECK(cleared != near && w.Draw(p, &far).depth == cleared && ToText(cmd::Keep{}) == "keep");
    }
}
} // namespace
void RunS9() {
    AlwaysTheWholeImage(), NoWriteUnseen(), Rules();
}
} // namespace shadow::test
