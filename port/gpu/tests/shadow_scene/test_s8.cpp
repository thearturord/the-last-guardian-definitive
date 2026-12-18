// SPDX-License-Identifier: GPL-2.0-or-later
// S8: hidden sections. Whatever is left out, the depth map must be the one of the whole view, bit for bit, through any edits and late answers.
#include <map>
#include <deque>
#include <random>
#include "stage.h"
#include "shadow_scene/hidden.h"

namespace shadow::test {
namespace {
void AlwaysTheWholeImage(u32 confirm) {
    Stage8 w;
    std::mt19937 rng{8};
    const auto unit = [&] { return static_cast<float>(rng() % 2001) / 1000.f - 1.f; };
    const auto box = [&](bool wall) {
        return wall ? w.Box(w.mesh, {unit() * 3, unit() * 3, -2 + unit()}, {4 + unit(), 4 + unit(), 0.5f})
                    : w.Box(rng() % 3 == 0 ? w.cut_mesh : w.mesh, {unit() * 4, unit() * 4, unit() * 4}, {1 + unit() / 2, 1 + unit() / 2, 1 + unit() / 2});
    };
    for (u32 i = 0; i < 40; ++i) w.objects.push_back(Ok(w.store.Create(box(i < 5))));
    HiddenSections hidden{{.still = 3, .again = 25, .growth = 4, .confirm = confirm}};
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
    HiddenSections h{{.still = 2, .again = 1000, .growth = 1, .confirm = 0}};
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
/// The rules one by one, on passes made by hand (the images above cannot tell a lucky rule from a kept one)
Key K(u32 index, u32 generation = 1) {
    return {1, index, generation, Kind::Instance};
}
struct Hand8 {
    HiddenSections h;
    Pass p;
    explicit Hand8(const HiddenSections::Options& o) : h(o) { p.viewport = {0, 0, 2048, 2048}, p.light = K(7); }
    Packet& Add(u32 instance, u32 section = 0) {
        Packet k;
        k.instance = K(instance), k.section = section, k.index_count = 36;
        return p.packets.emplace_back(k);
    }
    HiddenSections::Outcome Frame(bool can = true, std::span<const Key> resting = {}, Pass* drawn = nullptr) {
        Pass v = p;
        std::erase_if(v.packets, [&](const Packet& k) { return std::find(resting.begin(), resting.end(), k.instance) != resting.end(); });
        const auto o = h.Apply(v, can, resting);
        if (drawn != nullptr) *drawn = std::move(v);
        return o;
    }
    HiddenSections::Outcome Until(Pass* drawn = nullptr) { // (the first measuring frame)
        HiddenSections::Outcome o;
        for (u32 i = 0; i < 50 && o.measure == 0; ++i) o = Frame(true, {}, drawn);
        CHECK(o.measure != 0);
        return o;
    }
};
void Rules() {
    const HiddenSections::Options calm{.still = 3, .again = 1000, .growth = 100, .confirm = 0};
    { // groups are never still
        Hand8 t{calm};
        t.Add(1).source = DrawSource::AllInstances, t.Add(2).source = DrawSource::ProducerList;
        for (u32 i = 0; i < 10; ++i) CHECK(t.Frame().measure == 0);
        CHECK(t.h.Now().still == 0);
    }
    { // measured again after `again` frames, and the frame before that asks for a whole pass
        Hand8 t{{.still = 3, .again = 20, .growth = 100, .confirm = 0}};
        t.Add(1), t.Add(2);
        t.h.Deliver(t.Until().measure, std::array<u32, 2>{5, 0});
        const std::array<Key, 1> rest{K(2, 1)};
        CHECK(t.h.Resting().size() == 1 && t.h.Resting().at(2) == rest[0]);
        u32 frames = 0;
        for (; frames < 50 && !t.h.Resting().empty(); ++frames) {
            const auto o = t.Frame(true, rest);
            CHECK(!o.again && o.measure == 0 && o.left_out == 1 && o.left_out_indices == 36 && t.h.Now().still == 2);
        }
        CHECK(frames == 20);
        const auto o = t.Frame();
        CHECK(o.measure != 0 && o.probes == 2 && o.left_out == 0);
        t.h.Deliver(o.measure, std::array<u32, 2>{5, 0});
        CHECK(t.h.Resting().size() == 1);
    }
    for (const bool light : {false, true}) { // another viewport, another light: nothing of it holds
        Hand8 t{calm};
        t.Add(1), t.Add(2);
        t.h.Deliver(t.Until().measure, std::array<u32, 2>{5, 0});
        CHECK(t.Frame().left_out == 1);
        if (light) t.p.light = K(7, 2);
        else t.p.viewport = {2048, 0, 2048, 2048};
        CHECK(t.Frame().left_out == 0 && !t.h.Now().holds && t.h.Now().still == 0);
    }
    { // a section that was away starts anew
        Hand8 t{calm};
        t.Add(1), t.Add(2);
        for (u32 i = 0; i < 6; ++i) (void)t.Frame(false);
        CHECK(t.h.Now().still == 2);
        const Packet gone = t.p.packets.back();
        t.p.packets.pop_back(), (void)t.Frame(false), t.p.packets.push_back(gone), (void)t.Frame(false);
        CHECK(t.h.Now().still == 1);
    }
    { // another instance in the same place does not rest; the second try of the frame finds everything as old as it was
        Hand8 t{calm};
        t.Add(1), t.Add(2), t.Add(3);
        t.h.Deliver(t.Until().measure, std::array<u32, 3>{5, 0, 0});
        const std::array<Key, 1> other{K(2, 2)};
        Pass without = t.p;
        without.packets.erase(without.packets.begin() + 1);
        CHECK(t.h.Apply(without, true, other).again); // (the new one is not in the pass: only its name tells)
        const auto o = t.Frame();
        CHECK(!o.again && o.left_out == 2 && t.h.Now().still == 3 && t.h.Now().holds);
        t.p.packets[0].first_index = 3; // (the witness)
        const std::array<Key, 2> both{K(2, 1), K(3, 1)};
        CHECK(t.Frame(true, both).again && t.h.Resting().empty());
        CHECK(t.Frame().left_out == 0 && t.h.Now().still == 2);
    }
    { // an instance rests only when all of its sections are hidden
        Hand8 t{calm};
        t.Add(1), t.Add(2, 0), t.Add(2, 1), t.Add(3, 0), t.Add(3, 1);
        t.h.Deliver(t.Until().measure, std::array<u32, 5>{5, 0, 2, 0, 0});
        CHECK(t.h.Resting().size() == 1 && t.h.Resting().contains(3) && t.Frame().left_out == 3);
    }
    { // what the others are tested against: still and opaque, nothing else. What is not a witness must not hide anything
        Hand8 t{calm};
        t.Add(1), t.Add(2).variant = DepthVariant::Cutout, t.Add(3);
        Pass drawn;
        HiddenSections::Outcome o;
        for (u32 i = 0; i < 20 && o.measure == 0; ++i) t.p.packets[2].first_index = 3 * i, o = t.Frame(true, {}, &drawn);
        CHECK(o.measure != 0 && o.probes == 2 && drawn.packets.size() == 5);
        const auto is = [&](std::size_t at, u32 instance, u32 probe) { return drawn.packets[at].instance.index == instance && drawn.packets[at].probe == probe; };
        CHECK(is(0, 1, 0) && is(1, 1, 1) && is(2, 2, 2) && is(3, 2, 0) && is(4, 3, 0));
    }
    { // answers and drops under another number are not for the open measurement
        Hand8 t{calm};
        t.Add(1), t.Add(2);
        const u64 n = t.Until().measure;
        t.h.Deliver(n + 1, std::array<u32, 2>{0, 0}), t.h.Drop(n + 1), t.h.Drop(0);
        CHECK(t.h.Now().delivered == 0 && t.h.Now().dropped == 0 && !t.h.Now().holds);
        t.h.Deliver(n, std::array<u32, 2>{5, 0});
        CHECK(t.h.Now().delivered == 1 && t.Frame().left_out == 1);
        t.h.Forget();
        CHECK(t.Frame().left_out == 0 && t.h.Resting().empty());
    }
    { // no more probes than queries
        Hand8 t{{.still = 3, .again = 1000, .growth = 100, .probes = 2, .confirm = 0}};
        t.Add(1), t.Add(2), t.Add(3);
        Pass drawn;
        const auto o = t.Until(&drawn);
        CHECK(o.probes == 2);
        // the third has no query, so nobody would notice it leaving: it must not stand in front of the two while they are measured
        CHECK(drawn.packets.size() == 5 && drawn.packets[0].instance == K(1) && drawn.packets[1].instance == K(2) && drawn.packets[2].probe == 1 && drawn.packets[3].probe == 2 && drawn.packets[4].instance == K(3));
        t.h.Deliver(o.measure, std::array<u32, 2>{5, 0});
        CHECK(t.Frame().left_out == 1);
    }
}
/// What is behind the names: a rewritten buffer makes another section (launch two3 left out pieces whose contents arrived after the measurement)
void Contents() {
    const HiddenSections::Options calm{.still = 3, .again = 1000, .growth = 100, .confirm = 0};
    struct Told : Hand8 {
        std::map<u32, u64> content; ///< by instance
        u32 asked{};
        using Hand8::Hand8;
        HiddenSections::Outcome Next(std::span<const Key> resting = {}) {
            Pass v = p;
            std::erase_if(v.packets, [&](const Packet& k) { return std::find(resting.begin(), resting.end(), k.instance) != resting.end(); });
            return h.Apply(v, true, resting, [&](std::span<const Packet* const> of, std::span<u64> out) {
                asked = static_cast<u32>(of.size());
                for (std::size_t i = 0; i < of.size(); ++i) out[i] = content.contains(of[i]->instance.index) ? content[of[i]->instance.index] : 1;
            });
        }
        void Measured() { // 1 is seen, 2 and 3 are not
            HiddenSections::Outcome o;
            for (u32 i = 0; i < 20 && o.measure == 0; ++i) o = Next();
            CHECK(o.measure != 0 && o.probes == 3);
            h.Deliver(o.measure, std::array<u32, 3>{5, 0, 0});
            CHECK(Next().left_out == 2);
        }
    };
    { // the hidden one is written: it is drawn again, the other stays out
        Told t{calm};
        t.Add(1), t.Add(2), t.Add(3), t.Measured(), t.content[2] = 2;
        CHECK(t.Next().left_out == 1 && t.h.Now().rewritten == 1 && t.h.Now().holds && !t.h.Resting().contains(2) && t.h.Resting().contains(3));
        CHECK(t.Next().left_out == 1 && t.h.Now().rewritten == 1);
    }
    { // the witness is written: nothing is left out
        Told t{calm};
        t.Add(1), t.Add(2), t.Add(3), t.Measured(), t.content[1] = 2;
        CHECK(t.Next().left_out == 0 && !t.h.Now().holds && t.h.Now().broken == 1);
    }
    { // one that rests is written: the pass has to be described whole, and then it is drawn
        Told t{calm};
        t.Add(1), t.Add(2), t.Add(3), t.Measured();
        const std::array<Key, 2> both{K(2), K(3)};
        CHECK(t.Next(both).left_out == 2 && t.asked == 3);
        t.content[3] = 7;
        CHECK(t.Next(both).again);
        CHECK(t.Next().left_out == 1 && t.h.Resting().contains(2) && !t.h.Resting().contains(3));
    }
    { // contents that cannot be told are never still, neither hidden nor a witness
        Told t{calm};
        t.Add(1), t.Add(2), t.content[2] = 0;
        HiddenSections::Outcome o;
        for (u32 i = 0; i < 20 && o.measure == 0; ++i) o = t.Next();
        CHECK(o.measure != 0 && o.probes == 1 && t.h.Now().still == 1);
    }
    { // written while the answer was on its way: the answer is about what it was
        Told t{calm};
        t.Add(1), t.Add(2);
        HiddenSections::Outcome o;
        for (u32 i = 0; i < 20 && o.measure == 0; ++i) o = t.Next();
        t.content[2] = 2, (void)t.Next(), t.h.Deliver(o.measure, std::array<u32, 2>{5, 0});
        CHECK(t.Next().left_out == 0);
    }
    { // only what can be still is asked for, in the pass's order
        Told t{calm};
        t.Add(1).posed = true, t.Add(2), t.Add(3).source = DrawSource::AllInstances;
        CHECK(t.Next().measure == 0 && t.asked == 1);
        for (u32 i = 0; i < 5; ++i) (void)t.Next();
        CHECK(t.h.Now().still == 1);
    }
}
/// Two measurements that agree, and what follows when they do not
void Twice() {
    const HiddenSections::Options two{.still = 3, .again = 1000, .growth = 100, .confirm = 4};
    const auto again = [](Hand8& t) {
        HiddenSections::Outcome o;
        u32 frames = 0;
        for (; frames < 20 && o.measure == 0; ++frames) {
            o = t.Frame();
            CHECK(o.left_out == 0);
        }
        CHECK(o.measure != 0 && frames == 4);
        return o;
    };
    {
        Hand8 t{two};
        t.Add(1), t.Add(2);
        t.h.Deliver(t.Until().measure, std::array<u32, 2>{5, 0});
        CHECK(t.h.Now().holds && t.h.Now().hidden == 0);
        const auto o = again(t);
        t.h.Deliver(o.measure, std::array<u32, 2>{5, 0});
        CHECK(t.h.Now().hidden == 1 && t.Frame().left_out == 1 && t.h.Now().contradicted == 0);
        for (u32 i = 0; i < 20; ++i) CHECK(t.Frame().measure == 0); // (nothing is open any more)
    }
    { // the second one sees it although nothing changed: the rule does not hold for this light
        Hand8 t{two};
        t.Add(1), t.Add(2), t.Add(3);
        t.h.Deliver(t.Until().measure, std::array<u32, 3>{5, 0, 0});
        const auto o = again(t);
        t.h.Deliver(o.measure, std::array<u32, 3>{5, 2, 0});
        CHECK(t.h.Now().contradicted == 1 && t.h.Now().contradiction == K(2) && !t.h.Now().holds && t.h.Resting().empty());
        for (u32 i = 0; i < 50; ++i) { const auto x = t.Frame(); CHECK(x.measure == 0 && x.left_out == 0); }
    }
    { // seen because the witness went away: no contradiction, it starts over
        Hand8 t{two};
        t.Add(1), t.Add(2);
        t.h.Deliver(t.Until().measure, std::array<u32, 2>{5, 0});
        t.p.packets[0].first_index = 3, (void)t.Frame();
        HiddenSections::Outcome o;
        for (u32 i = 0; i < 20 && o.measure == 0; ++i) o = t.Frame();
        t.h.Deliver(o.measure, std::array<u32, 2>{5, 4});
        CHECK(t.h.Now().contradicted == 0 && t.h.Now().holds);
    }
}
} // namespace
void RunS8() {
    AlwaysTheWholeImage(0), AlwaysTheWholeImage(4), Holding(), Rules(), Contents(), Twice();
}
} // namespace shadow::test
