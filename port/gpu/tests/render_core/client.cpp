// SPDX-License-Identifier: GPL-2.0-or-later
// A second client of render_core, made up: a geometry pass into a color and a depth image, and a compute pass that lights it into a third. It has its own record
// type, commands and rules, and links without the shadow code (build.sh). What it proves: a new pass needs no infrastructure of its own.
#include <random>
#include <string>
#include <functional>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <thread>
#include "render_core/hazards.h"
#include "render_core/content.h"
#include "render_core/cull.h"
#include "render_core/graph.h"
#include "render_core/release.h"
#include "render_core/image_diff.h"
#include "render_core/record.h"
#include "render_core/side_lane.h"
#include "render_core/scene.h"

using namespace render;
namespace {
std::atomic<int> g_checks = 0, g_failed = 0;
#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_failed; std::printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

// ----- the client: its own record, its own refusal, its own commands
struct LampRec {
    static constexpr Kind RecordKind = Kind::Light;
    Vec3 at{};
    float power{};
    Provenance provenance{Provenance::Unknown};
};
constexpr Code NoLamp{"no_lamp"};
using World = Store<InstanceRec, MeshRec, MaterialRec, ResourceRec, LampRec>;

struct Begin { std::vector<u32> waits; std::size_t uses{}; bool operator==(const Begin&) const = default; };
struct BindMaterial { Key material; bool operator==(const BindMaterial&) const = default; };
struct DrawItem { Key instance; u32 section{}; bool operator==(const DrawItem&) const = default; };
struct Dispatch { u32 lamps{}; bool operator==(const Dispatch&) const = default; };
using Cmd = std::variant<Begin, BindMaterial, DrawItem, Dispatch>;

struct Item { Key instance, mesh, material; u32 section{}; };
struct PlanData : Dependencies {
    std::vector<Item> items;
    u32 lamps{}, per_span{2};
    [[nodiscard]] std::size_t Spans() const { return std::max<std::size_t>(1, (items.size() + per_span - 1) / per_span); }
};
using Plan = std::shared_ptr<const PlanData>;
struct Pass : SpanUnit<Plan, Cmd> {
    explicit Pass(const Plan& p) : SpanUnit(p, p->Spans()) {}
    std::optional<Refusal> Commit(Sink<Cmd>& sink, bool world_is_there = true) {
        return Join(sink, [&](const PlanData&) { return world_is_there ? std::nullopt : std::optional{Refusal{Code::Cancelled, {}, "gone"}}; },
                    [](const PlanData& p, std::vector<Cmd>& all) { all.emplace_back(Begin{p.waits, p.uses.size()}); }, [](const PlanData& p, std::vector<Cmd>& all) { if (p.lamps != 0) all.emplace_back(Dispatch{p.lamps}); });
    }
};
SpanChunk<Plan, Cmd> Record(const Plan& p, u32 span) {
    SpanChunk<Plan, Cmd> c{p, span, {}};
    std::optional<BindMaterial> bound;
    for (std::size_t i = std::size_t{span} * p->per_span; i < std::min<std::size_t>(p->items.size(), (std::size_t{span} + 1) * p->per_span); ++i) {
        if (const BindMaterial m{p->items[i].material}; Changes(bound, m)) c.commands.emplace_back(m);
        c.commands.emplace_back(DrawItem{p->items[i].instance, p->items[i].section});
    }
    return c;
}
struct Collect final : Sink<Cmd> {
    std::vector<Cmd> got;
    bool take{true};
    bool Submit(std::vector<Cmd>&& u) override {
        if (take) got = std::move(u);
        return take;
    }
};

// ----- a small world
struct Fixture {
    World store{1};
    ResourceTable table{FrameStamp{}};
    Key vertices, indices, color, depth, lit, texture, lamp;
    std::vector<Key> boxes;
    u64 next{1};
    template <class R>
    Key Make(R r) {
        r.provenance = Provenance::Fixture;
        auto k = store.Create(std::move(r));
        CHECK(ok(k));
        return std::get<Key>(k);
    }
    Key Resource(bool image, u64 bytes) {
        const Key k = Make(ResourceRec{.bytes = bytes});
        table.Set({.resource = k, .content = 1, .storage = 1, .lease = std::make_shared<Backing>(Backing{next++, 0, bytes, 1}), .image = image, .provenance = Provenance::Fixture});
        return k;
    }
    Fixture() {
        vertices = Resource(false, 4096), indices = Resource(false, 600), color = Resource(true, 1 << 16), depth = Resource(true, 1 << 16), lit = Resource(true, 1 << 16), texture = Resource(true, 1 << 12);
        const Key red = Make(MaterialRec{.alpha = AlphaMode::Opaque}), leaf = Make(MaterialRec{.alpha = AlphaMode::Cutout, .alpha_texture = texture});
        MeshRec mesh;
        mesh.index_buffer = indices, mesh.vertex_buffer = vertices;
        mesh.sections = {{.first_index = 0, .index_count = 150, .material = red}, {.first_index = 150, .index_count = 150, .material = leaf}};
        const Key m = Make(mesh);
        for (int i = 0; i < 5; ++i) {
            InstanceRec o;
            o.mesh = m;
            const float x = static_cast<float>(i) * 0.4f; // (the last two are outside of x <= 1)
            o.bounds = {{x - 0.1f, -0.1f, 0.4f}, {x + 0.1f, 0.1f, 0.6f}}, o.bounds_from = Provenance::Fixture;
            boxes.push_back(Make(o));
        }
        lamp = Make(LampRec{.at = {0, 1, 0}, .power = 3});
    }
    World::Sealed Seal(u64 frame) {
        const FrameStamp stamp{1, frame, 1};
        auto s = store.Seal(stamp);
        CHECK(ok(s));
        table.Restamp(stamp);
        return std::get<World::Sealed>(std::move(s));
    }
};
constexpr Mat44 Identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

Result<Plan> PlanGeometry(const World::Sealed& scene, const ResourceTable& table, u32 node, std::span<const Node> others, const Fixture& f) {
    std::array<Plane, 6> planes{};
    if (!cull::Frustum(Identity, planes)) return Refusal{Code::InvalidRecord, {}, "camera"};
    auto out = std::make_shared<PlanData>();
    UseCollector uses{table, node, others};
    std::optional<Refusal> bad = uses.Image(f.color, Stage::ColorTarget, true);
    if (!bad) bad = uses.Image(f.depth, Stage::DepthTarget, true);
    scene.ForEach<InstanceRec>([&](Key k, const InstanceRec& o) {
        if (bad || cull::OutsideAny(planes, o.bounds)) return;
        const MeshRec* mesh = scene.Get<MeshRec>(o.mesh);
        for (u32 s = 0; s < mesh->sections.size() && !bad; ++s) {
            const Section& sec = mesh->sections[s];
            const MaterialRec* m = scene.Get<MaterialRec>(sec.material);
            bad = uses.WholeBuffer(mesh->vertex_buffer, Stage::Vertex);
            if (!bad) bad = uses.Buffer(mesh->index_buffer, Stage::Index, u64{sec.first_index} * 2, u64{sec.index_count} * 2);
            if (!bad && m->alpha_texture.valid()) bad = uses.Image(m->alpha_texture, Stage::Pixel);
            out->items.push_back({k, o.mesh, sec.material, s});
        }
    });
    if (bad) return *bad;
    auto d = uses.Finish();
    if (!ok(d)) return std::get<Refusal>(d);
    static_cast<Dependencies&>(*out) = std::get<Dependencies>(std::move(d));
    return Plan{std::move(out)};
}
Result<Plan> PlanLighting(const World::Sealed& scene, const ResourceTable& table, u32 node, std::span<const Node> others, const Fixture& f) {
    auto out = std::make_shared<PlanData>();
    scene.ForEach<LampRec>([&](Key, const LampRec& l) { out->lamps += l.power > 0; });
    if (out->lamps == 0) return Refusal{NoLamp, {}, "nothing to light with"};
    UseCollector uses{table, node, others};
    for (const Key& k : {f.color, f.depth}) if (auto bad = uses.Image(k, Stage::Compute)) return *bad;
    if (auto bad = uses.Image(f.lit, Stage::Compute, true)) return *bad;
    auto d = uses.Finish();
    if (!ok(d)) return std::get<Refusal>(d);
    static_cast<Dependencies&>(*out) = std::get<Dependencies>(std::move(d));
    return Plan{std::move(out)};
}
template <class T>
Code CodeOf(const Result<T>& r) {
    return ok(r) ? Code::None : std::get<Refusal>(r).code;
}

void TwoPasses() {
    Fixture f;
    const auto scene = f.Seal(1);
    FrameGraph graph;
    const u32 geometry = graph.Add({"geometry", {f.vertices, f.indices, f.texture}, {f.color, f.depth}}), lighting = graph.Add({"lighting", {f.color, f.depth}, {f.lit}});
    auto planned = graph.Plan(f.table);
    CHECK(ok(planned));
    const auto& g = std::get<FrameGraph::Planned>(planned);
    CHECK(g.nodes.size() == 2 && g.nodes[0].after.empty() && g.nodes[1].after == std::vector<u32>{geometry} && g.level == (std::vector<u32>{0, 1}));
    const ResourceTable seen1 = graph.Seen(f.table, geometry), seen2 = graph.Seen(f.table, lighting);
    auto a = PlanGeometry(scene, seen1, geometry, g.nodes, f), b = PlanLighting(scene, seen2, lighting, g.nodes, f);
    CHECK(ok(a) && ok(b));
    const Plan pa = std::get<Plan>(a), pb = std::get<Plan>(b);
    CHECK(pa->items.size() == 6 && pa->waits.empty()); // (three boxes of two sections)
    CHECK(pa->uses.size() == 5);                        // (color, depth, vertices, one merged index range, the texture)
    CHECK(pb->waits == std::vector<u32>{geometry} && pb->uses.size() == 3);
    CHECK(std::any_of(pb->uses.begin(), pb->uses.end(), [&](const Use& u) { return u.resource == f.color && u.content == 2 && !u.write; })); // (the version the geometry pass makes)
    CHECK(!graph.Covers(geometry, *pa) && !graph.Covers(lighting, *pb));
    CHECK(graph.Covers(lighting, *pa)->code == Code::Undeclared && graph.Covers(3, *pa)->code == Code::InvalidRecord);

    // recorded on threads, in any order: the same unit
    const auto build = [&](bool threads) {
        Pass unit{pa};
        std::vector<std::thread> t;
        for (u32 i = static_cast<u32>(pa->Spans()); i-- > 0;) {
            if (threads) t.emplace_back([&, i] { CHECK(!unit.Deliver(Record(pa, i))); });
            else CHECK(!unit.Deliver(Record(pa, i)));
        }
        for (auto& x : t) x.join();
        Collect sink;
        CHECK(!unit.Commit(sink));
        CHECK(unit.Commit(sink)->code == Code::AlreadyCommitted);
        unit.Completed();
        return sink.got;
    };
    const auto one = build(false);
    CHECK(one == build(true) && one.size() == 13); // (begin, six draws, a material for each)
    Pass light{pb};
    CHECK(!light.Deliver(Record(pb, 0)));
    Collect sink;
    CHECK(!light.Commit(sink) && sink.got == (std::vector<Cmd>{Begin{{geometry}, 3}, Dispatch{1}}));
    // nothing half done
    Pass late{pa}, gone{pa}, refused{pa};
    CHECK(late.Commit(sink)->code == Code::NotRecorded);
    for (u32 i = 0; i < pa->Spans(); ++i) CHECK(!gone.Deliver(Record(pa, i)) && !refused.Deliver(Record(pa, i)));
    CHECK(gone.Commit(sink, false)->code == Code::Cancelled && gone.Commit(sink)->code == Code::Cancelled);
    sink.take = false;
    CHECK(refused.Commit(sink)->code == Code::SinkRefused);
    CHECK(refused.Deliver(Record(pb, 0))->code == Code::AlreadyCommitted && late.Deliver(Record(pb, 0))->code == Code::Stale);
}
void Refusals() {
    Fixture f;
    const auto scene = f.Seal(1);
    CHECK(CodeOf(PlanLighting(scene, f.table, 1, {}, f)) == Code::None);
    { // a read nobody wrote, a target nobody knows
        FrameGraph g;
        g.Add({"reader", {Key{1, 99, 1, Kind::Resource}}, {}});
        CHECK(CodeOf(g.Plan(f.table)) == Code::MissingProducer);
        FrameGraph h;
        h.Add({"writer", {}, {Key{1, 99, 1, Kind::Resource}}});
        CHECK(CodeOf(h.Plan(f.table)) == Code::NoTarget);
    }
    { // order: a second writer waits for the first and for whoever read it; a reader of the second sees the second
        FrameGraph g;
        g.Add({"first", {}, {f.color}}), g.Add({"reads", {f.color}, {f.lit}}), g.Add({"second", {}, {f.color}}), g.Add({"reads second", {f.color}, {}}), g.Add({"apart", {f.texture}, {f.depth}});
        const auto p = g.Plan(f.table);
        CHECK(ok(p));
        const auto& n = std::get<FrameGraph::Planned>(p);
        CHECK(n.nodes[2].after == (std::vector<u32>{1, 2}) && n.nodes[3].after == std::vector<u32>{3} && n.nodes[4].after.empty() && n.level == (std::vector<u32>{0, 1, 2, 3, 0}));
        CHECK(g.Seen(f.table, 4).Find(f.color)->content == 3 && g.Seen(f.table, 4).Find(f.color)->writer == 3 && g.Seen(f.table, 2).Find(f.color)->writer == 1);
        CHECK(f.table.Find(f.color)->content == 1);
    }
    { // in one pass: a target also read, two resources in one storage, a range too long, a pending writer that is not there, itself
        UseCollector u{f.table, 1, {}};
        CHECK(!u.Image(f.color, Stage::ColorTarget, true) && !u.Image(f.color, Stage::Pixel));
        CHECK(CodeOf(u.Finish()) == Code::AliasConflict);
        ResourceTable t = f.table;
        auto s = *t.Find(f.lit);
        s.lease = std::make_shared<Backing>(*t.Find(f.color)->lease);
        t.Set(s);
        UseCollector v{t, 1, {}};
        CHECK(!v.Image(f.color, Stage::ColorTarget, true) && CodeOf(v.Finish()) == Code::ImageOverlap);
        UseCollector w{f.table, 1, {}};
        CHECK(w.Buffer(f.indices, Stage::Index, 598, 4)->code == Code::RangeOutOfLease && w.Buffer(f.color, Stage::Index, 0, 4)->code == Code::InvalidRecord && w.Image({}, Stage::Pixel)->code == Code::MissingProducer);
        s = *f.table.Find(f.texture), s.ready = Readiness::Pending, s.writer = 7;
        t.Set(s);
        UseCollector x{t, 1, {}}, y{t, 7, {}};
        CHECK(x.Image(f.texture, Stage::Pixel)->code == Code::MissingWriter && y.Image(f.texture, Stage::Pixel)->code == Code::Cycle);
        const std::vector<Node> loop{{7, {8}}, {8, {7}}};
        UseCollector z{t, 1, loop};
        CHECK(!z.Image(f.texture, Stage::Pixel) && CodeOf(z.Finish()) == Code::Cycle);
        // two writes to separate ranges of one buffer are one pass's business; the same range twice is not
        UseCollector r{f.table, 1, {}}, q{f.table, 1, {}};
        CHECK(!r.Buffer(f.vertices, Stage::Compute, 0, 64, true) && !r.Buffer(f.vertices, Stage::Compute, 64, 64, true) && ok(r.Finish()));
        CHECK(!q.Buffer(f.vertices, Stage::Compute, 0, 64, true) && !q.Buffer(f.vertices, Stage::Vertex, 32, 64) && CodeOf(q.Finish()) == Code::AliasConflict);
    }
    { // two buffers behind each other in one allocation: the half that is the other's is refused, the own half is not
        const Key lower = f.Make(ResourceRec{.bytes = 256}), upper = f.Make(ResourceRec{.bytes = 128});
        ResourceTable t = f.table;
        t.Set({.resource = lower, .content = 1, .storage = 1, .lease = std::make_shared<Backing>(Backing{500, 0, 256, 1}), .provenance = Provenance::Fixture});
        t.Set({.resource = upper, .content = 1, .storage = 1, .lease = std::make_shared<Backing>(Backing{500, 128, 128, 1}), .provenance = Provenance::Fixture});
        UseCollector own{t, 1, {}}, other{t, 1, {}};
        CHECK(!own.Buffer(lower, Stage::Compute, 0, 128, true) && ok(own.Finish()));
        CHECK(!other.Buffer(lower, Stage::Compute, 128, 64, true) && CodeOf(other.Finish()) == Code::AliasConflict);
        // a read beside a write is not part of it
        UseCollector both{f.table, 1, {}};
        CHECK(!both.Buffer(f.vertices, Stage::Compute, 0, 64, true) && !both.Buffer(f.vertices, Stage::Compute, 64, 64));
        const auto d = both.Finish();
        CHECK(ok(d) && std::get<Dependencies>(d).uses.size() == 2 && std::get<Dependencies>(d).uses[0].write && !std::get<Dependencies>(d).uses[1].write && std::get<Dependencies>(d).uses[0].bytes == 64);
        // a write that was declared as a read only
        FrameGraph g;
        g.Add({"says it reads", {f.vertices}, {}});
        CHECK(g.Covers(1, std::get<Dependencies>(d))->code == Code::Undeclared);
    }
    { // the store: a lamp gone, its name dead, the sealed frame unmoved
        CHECK(f.store.Remove<LampRec>(f.lamp, Provenance::Unknown)->code == Code::NoRetireProof && f.store.Remove<MeshRec>(f.lamp, Provenance::Fixture)->code == Code::WrongKind);
        CHECK(!f.store.Remove<LampRec>(f.lamp, Provenance::Fixture));
        const auto later = f.Seal(2);
        CHECK(later.Get<LampRec>(f.lamp) == nullptr && scene.Get<LampRec>(f.lamp) != nullptr && later.Removed().size() == 1);
        CHECK(CodeOf(PlanLighting(later, f.table, 1, {}, f)) == NoLamp);
        const Key again = f.Make(LampRec{.power = 1});
        CHECK(again.index == f.lamp.index && again.generation == f.lamp.generation + 1 && f.store.Update(f.lamp, LampRec{.provenance = Provenance::Fixture})->code == Code::DeadHandle);
    }
}
void Retained() {
    ContentClock clock;
    RetainedBook book;
    const auto a = clock.Begin();
    const u64 early = clock.Label();
    clock.End(a);
    CHECK(early == a - 1 && clock.Label() == a);
    using U = RetainedBook::Use;
    const auto yes = [] { return true; };
    CHECK(book.Decide(1, 5, 0, [](u64) { return true; }, yes) == U::Make && book.Decide(2, 5, 1, [](u64) { return true; }, yes) == U::Copy && book.Decide(3, 5, 2, [](u64) { return false; }, yes) == U::Make);
    const std::vector<u8> x{1, 2, 3, 4, 5, 6, 7, 8};
    auto y = x;
    CHECK(CompareTexels(x, y, 2, 2)->differing == 0);
    y[5] = 0;
    const auto d = CompareTexels(x, y, 2, 2);
    CHECK(d && d->differing == 1 && d->x0 == 0 && d->y0 == 1 && d->x1 == 0 && d->y1 == 1 && !CompareTexels(x, {x.data(), 6}, 2, 2) && !CompareTexels({x.data(), 6}, {x.data(), 6}, 2, 2)); // (a row and a half is no picture)
    const std::vector<float> near{1, 0.5f}, none{1, 1}, next{1, std::nextafter(0.5f, 1.f)};
    CHECK(CompareDepth(near, none, 2, 1).max_steps == 0 && CompareDepth(near, none, 2, 1).only_ours == 1 && CompareDepth(near, next, 2, 1).max_steps == 1); // (steps are between two drawn depths)
}
} // namespace

/// Units cut behind a release: the first is short, each one at least as long as the one before, nothing is lost, reordered or cut after the release is through
void Release() {
    const auto units = [](const std::vector<u32>& jobs, u32 first, u32 usual, std::size_t released, u32 open) {
        ReleaseCuts cuts;
        std::vector<u32> out;
        cuts.Released(first, usual);
        for (std::size_t i = 0; i < jobs.size(); ++i) {
            if (i == released) cuts.Through();
            open += jobs[i];
            if (open >= usual || cuts.Cut(open)) out.push_back(open), open = 0;
        }
        out.push_back(open);
        return out;
    };
    const std::vector<u32> ones(1000, 1);
    CHECK((units(ones, 0, 512, 1000, 0) == std::vector<u32>{512, 488}));                     // off: the usual rule alone
    CHECK((units(ones, 32, 512, 1000, 0) == std::vector<u32>{32, 64, 128, 256, 512, 8}));
    CHECK((units(ones, 600, 512, 1000, 0) == std::vector<u32>{512, 488}));                   // no shorter than usual: off
    CHECK((units(ones, 512, 512, 1000, 0) == std::vector<u32>{512, 488}));
    CHECK((units(ones, 32, 512, 40, 0) == std::vector<u32>{32, 512, 456}));                  // what comes after the release is not cut early
    CHECK((units(ones, 32, 512, 1000, 31) == std::vector<u32>{32, 64, 128, 256, 512, 39}));  // (older work in the open unit counts: it is recorded first too)
    CHECK((units({1, 1, 125, 1, 1}, 2, 512, 5, 0) == std::vector<u32>{2, 125, 2}));          // a heavy job ends its unit, not the one before it
    CHECK((units({}, 32, 512, 0, 0) == std::vector<u32>{0}));
    u32 seed = 7;
    for (u32 round = 0; round < 2000; ++round) {
        const auto next = [&](u32 n) { return (seed = seed * 1664525u + 1013904223u) >> 8 & (n - 1); };
        std::vector<u32> jobs(next(512));
        u32 total = 0;
        for (u32& j : jobs) j = next(8) == 0 ? 1 + next(256) : 1, total += j;
        const u32 first = next(128), usual = 64u << next(4);
        const auto with = units(jobs, first, usual, jobs.size(), 0), without = units(jobs, 0, usual, jobs.size(), 0);
        u32 sum = 0;
        for (const u32 u : with) sum += u;
        CHECK(sum == total);
        CHECK(with.size() <= without.size() + 8); // (at most one more each time the length doubles)
        if (first != 0 && first < usual && with.size() > 1) CHECK(with[0] >= first && (with[0] < first + 256 || with[0] >= usual));
    }
    ReleaseCuts never;
    CHECK(!never.Cut(~0u)); // (nothing was released)
}

void Turns() {
    using Steps = InTurn<std::function<void()>>;
    const auto run = [](std::function<void()>& f) { f(); };
    {
        Steps t;
        std::string out;
        std::function<void()> a = [&] { out += "a"; }, b = [&] { out += "b"; }, c = [&] { out += "c"; }, d = [&] { out += "d"; };
        CHECK((!t.Behind(2, a) && !t.Behind(2, b) && !t.Behind(4, c))); // a step whose unit is not through waits
        t.Through(1, run);
        CHECK((out.empty())); // an earlier unit does not run it
        t.Through(3, run); // (2 went with it)
        CHECK((out == "ab")); // in order, and not the one behind a later unit
        t.Through(4, run);
        CHECK((out == "abc" && t.Behind(3, d) && d)); // the unit is through already: the caller does the step, which is still whole
    }
    // a producer that does not wait, against a thread that puts the units on the queue: each step runs once, behind its unit and in front of the next one
    for (int round = 0; round < 20; ++round) {
        Steps t;
        std::atomic<std::uint64_t> on_queue{0}, closed{0};
        std::atomic<int> early{0}, late{0}, ran{0};
        std::thread queue([&] {
            for (std::uint64_t v = 1; v <= 400; ++v) {
                while (closed.load() < v) std::this_thread::yield();
                on_queue = v;
                t.Through(v, run);
            }
        });
        for (std::uint64_t v = 1; v <= 400; ++v) {
            closed = v;
            if (v % 5 != 0) continue;
            std::function<void()> step = [&, v] { early += on_queue.load() < v, late += on_queue.load() > v, ++ran; };
            if (t.Behind(v, step)) early += on_queue.load() < v, ++ran; // (through already: the next unit may be there)
        }
        queue.join();
        CHECK((ran == 80 && early == 0 && late == 0)); // each step once, behind its unit, in front of the next
    }
}
/// What is recorded ahead, over streams of held work: units hold neighbours only (so a unit can stand at the place of its first piece), the head ends at the first
/// native pass, and everything keeps its place
void Ahead() {
    struct Piece { u32 queue; bool native; };
    struct Unit { bool ahead, native; std::vector<std::size_t> pieces; };
    // (as the port's stream does it: a unit ends where anything else is held, at `cap` pieces, and around a native pass)
    const auto run = [](const std::vector<Piece>& held, u32 level, std::size_t cap, RecordAhead& r) {
        using Place = RecordAhead::Place;
        std::vector<Unit> units;
        bool open = false;
        for (std::size_t i = 0; i < held.size(); ++i) {
            const Place place = held[i].queue == 0 ? r.Of(level, held[i].native) : Place::Later;
            if (place != Place::Head || (open && units.back().pieces.size() >= cap)) open = false;
            if (place == Place::Later || (!open && place == Place::Head && !r.MayOpen())) {
                open = false, units.push_back({false, false, {i}});
                continue;
            }
            if (!open) units.push_back({true, held[i].native, {}});
            units.back().pieces.push_back(i), open = place == Place::Head;
        }
        return units;
    };
    const Piece p{0, false}, other{5, false}, native{0, true};
    const auto ahead = [](const std::vector<Unit>& u) {
        std::vector<std::size_t> n;
        for (const Unit& x : u) if (x.ahead) n.push_back(x.pieces.size());
        return n;
    };
    RecordAhead r;
    CHECK(ahead(run({p, p, native, p}, 2, 99, r)) == std::vector<std::size_t>{1}); // before the first release: the pass, but no head that began somewhere
    r.Released();
    CHECK(ahead(run({p, p, p, native, p, p}, 0, 99, r)).empty());
    r.Released();
    CHECK((ahead(run({p, p, p, native, p, p}, 1, 99, r)) == std::vector<std::size_t>{3}));
    r.Released();
    CHECK((ahead(run({p, p, p, native, p, p, native, p}, 2, 99, r)) == std::vector<std::size_t>{3, 1, 1}));
    r.Released();
    CHECK((ahead(run({p, p, other, p, native}, 1, 99, r)) == std::vector<std::size_t>{2, 1}));              // another queue's work in between ends the unit
    r.Released();
    CHECK((ahead(run(std::vector<Piece>(20, p), 1, 3, r)) == std::vector<std::size_t>{3, 3, 3, 3}));         // no native pass: the head is limited
    r.Released();
    CHECK((ahead(run({p, other, p, other, p, other, p, other, p, p, native}, 2, 99, r)) == std::vector<std::size_t>{1, 1, 1, 1, 1})); // ... and the pass is still ahead
    u32 seed = 11;
    for (u32 round = 0; round < 3000; ++round) {
        const auto next = [&](u32 n) { return (seed = seed * 1664525u + 1013904223u) >> 8 & (n - 1); };
        std::vector<Piece> held(next(64));
        for (Piece& x : held) x = {next(8) == 0 ? 1 + next(4) : 0, false}, x.native = x.queue == 0 && next(16) == 0;
        const u32 level = next(4) % 3;
        r.Released();
        const auto units = run(held, level, 1 + next(16), r);
        std::size_t at = 0, opened = 0;
        bool seen = false, kept = true;
        for (const Unit& u : units) {
            opened += u.ahead && !u.native, kept = kept && (u.ahead || u.pieces.size() == 1) && (!u.native || u.pieces.size() == 1);
            for (const std::size_t i : u.pieces) {
                kept = kept && i == at++;
                kept = kept && (!u.ahead || (held[i].queue == 0 && (held[i].native ? level == 2 : !seen && level != 0)));
                kept = kept && (u.ahead || !held[i].native || level < 2);
                seen = seen || held[i].native;
            }
        }
        CHECK(kept && at == held.size() && opened <= RecordAhead::MostUnits);
    }
}

/// A lane beside the frame: with made-up units over made-up memory, every pair that really touches the same bytes (one of them writing) is in order, whatever was
/// recorded before what, whatever the device has finished, and with two buffers over the same memory; and what is not related does not wait
/// Barriers that serve only some kinds of work: random work, every pair compared. `forget`: the wrong rule (a barrier settles what it covered for everybody)
std::pair<int, int> PairsWithoutABarrier(std::uint32_t seed, bool narrow, bool forget) {
    struct Did { std::uint64_t handle, b, e; bool write; std::uint8_t kind; int at; };
    struct Wall { int at; std::uint8_t from, to; };
    Outstanding w, r; std::vector<Did> did; std::vector<Wall> walls; int missing = 0;
    const auto next = [&seed] { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; };
    for (int at = 0; at < 160; ++at) {
        const std::uint8_t kind = next() % 8 < 5 ? 2 : next() % 2 ? 1 : 4; std::vector<Did> uses;
        for (std::uint32_t n = 1 + next() % 3; n != 0; --n) {
            const std::uint64_t b = next() % 60, len = 1 + next() % 12; const bool all = next() % 9 == 0;
            uses.push_back({1 + next() % 4, all ? 0 : b, all ? ~0ull : b + len, next() % 2 == 0, kind, at});
        }
        std::uint8_t from = 0;
        for (const Did& u : uses) from = static_cast<std::uint8_t>(from | w.Touching(u.handle, u.b, u.e, kind) | (u.write ? r.Touching(u.handle, u.b, u.e, kind) : 0));
        if (from != 0) {
            const std::uint8_t to = narrow && from == 2 && kind == 2 ? 6 : 7;
            walls.push_back({at, from, to}); w.Barrier(from, forget ? 7 : to, 7), r.Barrier(from, forget ? 7 : to, 7);
        }
        for (const Did& u : uses) {
            for (const Did& d : did) {
                if (d.handle != u.handle || !(d.write || u.write) || d.b >= u.e || u.b >= d.e) continue;
                std::uint8_t reach = d.kind; bool ok = false;
                for (const Wall& x : walls) if (x.at > d.at && (x.from & reach) != 0) { if ((x.to & kind) != 0) { ok = true; break; } reach = static_cast<std::uint8_t>(reach | x.to); }
                missing += !ok;
            }
        }
        for (const Did& u : uses) (u.write ? w : r).Note(u.handle, u.b, u.e, kind), did.push_back(u);
    }
    int wide = 0;
    for (const Wall& x : walls) wide += x.to == 7;
    return {missing, wide};
}
void Hazards() {
    int wide = 0, narrow = 0, caught = 0;
    for (std::uint32_t s = 1; s <= 300; ++s) {
        const auto a = PairsWithoutABarrier(s * 2654435761u, false, false), b = PairsWithoutABarrier(s * 2654435761u, true, false);
        CHECK(a.first == 0); CHECK(b.first == 0);
        wide += a.second, narrow += b.second, caught += PairsWithoutABarrier(s * 2654435761u, true, true).first != 0;
    }
    CHECK(narrow < wide); CHECK(caught > 200); // (the wrong rule is seen)
    Outstanding o; o.Note(1, 0, 10, 2); o.Barrier(2, 6, 7);
    CHECK(o.Touching(1, 0, 4, 2) == 0 && o.Touching(1, 0, 4, 4) == 0 && o.Touching(1, 0, 4, 1) == 2 && o.Touching(1, 0, 4, 7) == 2 && o.Touching(1, 10, 12, 1) == 0);
    o.Note(1, 2, 3, 2); // (a newer one inside: owed to everybody again)
    CHECK(o.Touching(1, 0, 4, 2) == 2); o.Barrier(2, 7, 7); CHECK(o.Of(1) == nullptr);
    o.Note(2, 0, 4, 1), o.Note(2, 0, 4, 2); o.Barrier(2, 6, 7); CHECK(o.Touching(2, 0, 1, 2) == 3); // (a draw touched it too: not served)
    for (std::uint64_t i = 0; i < 40; ++i) o.Note(3, i * 10, i * 10 + 1, 2);
    CHECK(o.Of(3)->size() <= Outstanding::MostRanges && o.Touching(3, 5, 6, 1) == 2);
    // the flat table gives the map's answers: the same random work done to both
    std::mt19937_64 random{20261222};
    const auto below = [&](std::uint64_t n) { return random() % n; };
    Outstanding map, flat;
    std::uint64_t asked = 0, touched = 0;
    for (int round = 0; round < 400; ++round) {
        map.Clear(false), flat.Clear(true);
        const std::uint64_t names = 1 + below(round % 7 == 0 ? 2000 : 60), stride = 1 + below(3) * 0xfff;
        for (int step = 0; step < 1500; ++step) {
            const std::uint64_t name = (1 + below(names)) * stride, b = below(4000), e = below(8) == 0 ? ~0ull : b + 1 + below(500);
            const auto kind = static_cast<Outstanding::Kinds>(1u << below(3));
            if (const auto what = below(40); what < 24) {
                map.Note(name, b, e, kind), flat.Note(name, b, e, kind);
            } else if (what < 39) {
                const auto want = map.Touching(name, b, e, kind);
                CHECK(flat.Touching(name, b, e, kind) == want);
                const auto *x = map.Of(name), *y = flat.Of(name);
                CHECK((x == nullptr) == (y == nullptr) && (x == nullptr || x->size() == y->size()));
                ++asked, touched += want != 0;
            } else {
                const auto from = static_cast<Outstanding::Kinds>(1 + below(7)), to = static_cast<Outstanding::Kinds>(below(2) ? 7 : 6);
                map.Barrier(from, to, 7), flat.Barrier(from, to, 7);
            }
        }
    }
    CHECK(asked > 100000 && touched > 10000);
}
void Lane() {
    { // the gate: nothing of the program before a self-test that ran and passed, nothing after a fault
        using S = LaneGate::State;
        LaneGate g;
        CHECK(g.Now() == S::Untested && !g.Takes(false, true) && !g.Takes(true, true) && !g.Notes(true));
        g.End(true, true); // (no test began)
        CHECK(g.Now() == S::Untested && !g.Takes(false, true));
        CHECK(g.Begin() && !g.Begin() && g.Takes(true, false) && !g.Takes(false, true) && g.Notes(false));
        g.End(true, true);
        CHECK(g.Now() == S::Passed && g.Takes(false, true) && !g.Takes(false, false) && !g.Takes(true, true) && !g.Notes(false) && !g.Begin());
        g.Fault();
        CHECK(!g.Takes(false, true) && !g.Notes(true) && !g.Begin());
        g.End(true, true);
        CHECK(g.Now() == S::Failed);
        for (const auto& [ran, right] : {std::pair{false, true}, std::pair{true, false}, std::pair{false, false}}) {
            LaneGate h;
            CHECK(h.Begin());
            h.End(ran, right);
            CHECK(h.Now() == S::Failed && !h.Takes(false, true) && !h.Begin());
        }
        LaneGate f;
        CHECK(f.Begin());
        f.Fault(), f.End(true, true);
        CHECK(f.Now() == S::Failed); // (a fault during the test is not forgotten)
    }
    { // the ordinary case
        Watch watch;
        SideLane lane;
        const auto unit = [&](u64 buffer, u64 b, u64 e, bool w) { Touches t; t.Open(watch.Places()); watch.Note(t, buffer, b, e, w); t.Seal(); return t; };
        const auto mine = [&](u64 b, u64 e, bool w) { Touches t; t.Open(watch.Places()); watch.NoteLane(t, 100, b, e, w); t.Seal(); return t; };
        lane.Frame(1, unit(100, 0, 64, true));
        Touches l = mine(0, 64, false);
        SideLane::Wait w = lane.Before(l, 2, 0);
        CHECK(w.unit == 1 && w.why == SideLane::Why::Conflict); // (unit 1 was recorded before the buffer was watched: it may have touched it, and did)
        lane.Sent(2, 1, l);
        const Touches other = unit(200, 0, 64, true), reads = unit(100, 0, 64, false), writes = unit(100, 60, 64, true), beside = unit(100, 64, 99, true);
        CHECK(lane.Join(&other, 0) == 0 && lane.Join(&reads, 0) == 0 && lane.Join(&beside, 0) == 0 && lane.Out());
        lane.Frame(3, other), lane.Frame(4, beside);
        CHECK(lane.Join(&writes, 0) == 1 && !lane.Out() && lane.Join(&writes, 0) == 0);
        lane.Frame(5, unit(200, 0, 64, true));
        w = lane.Before(mine(0, 64, false), 6, 0);
        CHECK(w.unit == 1 && w.why == SideLane::Why::Conflict); // (3 to 5 have nothing to do with it)
        w = lane.Before(mine(0, 64, false), 6, 4);
        CHECK(w.unit == 4 && w.why == SideLane::Why::Nothing);  // (done already: for its writes to be seen)
        w = lane.Before(mine(0, 64, false), 8, 4);
        CHECK(w.unit == 7 && w.why == SideLane::Why::Unseen);   // (nobody described 6 and 7)
        Touches odd = unit(200, 0, 64, false);
        odd.unknown = true;
        lane.Sent(8, 2, mine(0, 64, true));
        CHECK(lane.Join(nullptr, 0) == 2);
        lane.Sent(9, 3, mine(0, 64, true));
        CHECK(lane.Join(&odd, 0) == 3);
        lane.Sent(10, 4, mine(0, 64, true));
        CHECK(lane.Join(&other, 4) == 4); // (finished: taken when it costs nothing)
        CHECK(lane.Join(&writes, 3) == 0);
    }
    { // too much to watch: everything waits
        auto watch = std::make_unique<Watch>();
        Touches t;
        for (u64 b = 1; b <= Watch::MostPlaces; ++b) watch->NoteLane(t, b * 16, 0, 1, true);
        CHECK(!t.unknown && !watch->Full());
        watch->NoteLane(t, 16 * (Watch::MostPlaces + 1), 0, 1, true);
        CHECK(t.unknown && watch->Full());
        Touches f;
        f.Open(watch->Places());
        watch->Note(f, 5, 0, 1, false);
        CHECK(f.unknown);
    }
    u32 seed = 20261217;
    const auto next = [&](u32 n) { seed = seed * 1664525u + 1013904223u; return (seed >> 8) % n; };
    u64 pairs = 0, free_lane = 0, lanes = 0;
    for (u32 round = 0; round < 400; ++round) {
        struct Use { u64 buffer, begin, end; bool write; };
        struct Unit { bool lane{}; std::vector<Use> uses; u64 waits{}; u64 joined{}; u64 ticket{}; };
        auto watch = std::make_unique<Watch>();
        SideLane lane;
        // buffers 16..96: 16 and 32 are windows that overlap in one memory
        watch->Window(16, 4096, 0, 80), watch->Window(32, 4096, 64, 80);
        const auto place = [](const Use& u) { return u.buffer == 16 ? std::pair{u64{1}, u.begin} : u.buffer == 32 ? std::pair{u64{1}, 64 + u.begin} : std::pair{u.buffer, u.begin}; };
        const auto clash = [&](const Unit& a, const Unit& b) {
            for (const Use& x : a.uses) for (const Use& y : b.uses) {
                const auto [m, p] = place(x);
                const auto [n, q] = place(y);
                if (m == n && (x.write || y.write) && p < q + (y.end - y.begin) && q < p + (x.end - x.begin)) return true;
            }
            return false;
        };
        std::vector<Unit> units(1);
        std::vector<std::pair<u64, Touches>> recorded; ///< recorded ahead, handed on later
        u64 done = 0, ticket = 0, lane_done = 0;
        const u32 spread = 1 + next(6);
        const auto make = [&](bool is_lane) {
            Unit u{is_lane, {}, 0, 0, 0};
            for (u32 i = next(4) + is_lane; i != 0; --i) {
                const u64 b = next(70);
                u.uses.push_back({16ull * (1 + next(spread)), b, b + 1 + next(10), next(2) == 0});
            }
            return u;
        };
        for (u32 step = 0; step < 60; ++step) {
            // one to three units are recorded side by side: the frame's begin first, the lane's unit among them watches new memory meanwhile
            const u32 n = 1 + next(3), lane_at = next(2) == 0 ? next(n) : n;
            std::vector<Unit> group;
            std::vector<Touches> notes(n);
            for (u32 i = 0; i < n; ++i) group.push_back(make(i == lane_at));
            for (u32 i = 0; i < n; ++i) if (i != lane_at && !group[i].uses.empty()) notes[i].Open(watch->Places());
            const auto record = [&](u32 i) {
                for (const Use& u : group[i].uses) i == lane_at ? watch->NoteLane(notes[i], u.buffer, u.begin, u.end, u.write) : watch->Note(notes[i], u.buffer, u.begin, u.end, u.write);
                notes[i].Seal();
            };
            const bool lane_first = next(2) == 0;
            if (lane_first && lane_at < n) record(lane_at);
            for (u32 i = 0; i < n; ++i) if (i != lane_at) record(i);
            if (!lane_first && lane_at < n) record(lane_at);
            for (u32 i = 0; i < n; ++i) {
                const u64 number = units.size();
                Unit& u = group[i];
                if (u.lane) {
                    const SideLane::Wait w = lane.Before(notes[i], number, done);
                    CHECK(w.unit < number);
                    u.waits = w.unit, u.ticket = ++ticket, ++lanes, free_lane += w.why == SideLane::Why::Nothing;
                    lane.Sent(number, u.ticket, notes[i]);
                } else {
                    const bool described = next(16) != 0;
                    u.joined = lane.Join(described ? &notes[i] : nullptr, lane_done);
                    if (described) lane.Frame(number, notes[i]);
                }
                units.push_back(u);
            }
            done = std::min<u64>(units.size() - 1, done + next(4)), lane_done = std::min<u64>(ticket, lane_done + next(2));
        }
        for (std::size_t a = 1; a < units.size(); ++a) {
            u64 joined = 0;
            for (std::size_t b = a + 1; b < units.size(); ++b) {
                joined = std::max(joined, units[b].joined);
                if (units[a].lane == units[b].lane || !clash(units[a], units[b])) continue;
                ++pairs;
                CHECK(units[a].lane ? joined >= units[a].ticket : units[b].waits >= a);
            }
        }
    }
    CHECK(pairs > 1000 && free_lane * 10 > lanes); // (the orders were needed, and the lane was often free)
}

int main() {
    Lane();
    Hazards();
    Release();
    Ahead();
    Turns();
    TwoPasses();
    Refusals();
    Retained();
    std::printf("%s render core, second client: %d checks, %d failed\n", g_failed == 0 ? "PASS" : "FAIL", g_checks.load(), g_failed.load());
    return g_failed == 0 ? 0 : 1;
}
