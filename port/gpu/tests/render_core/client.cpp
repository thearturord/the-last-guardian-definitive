// SPDX-License-Identifier: GPL-2.0-or-later
// A second client of render_core, made up: a geometry pass into a color and a depth image, and a compute pass that lights it into a third. It has its own record
// type, commands and rules, and links without the shadow code (build.sh). What it proves: a new pass needs no infrastructure of its own.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <thread>
#include "render_core/content.h"
#include "render_core/cull.h"
#include "render_core/graph.h"
#include "render_core/image_diff.h"
#include "render_core/record.h"
#include "render_core/scene.h"

using namespace render;
namespace {
int g_checks = 0, g_failed = 0;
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

int main() {
    TwoPasses();
    Refusals();
    Retained();
    std::printf("%s render core, second client: %d checks, %d failed\n", g_failed == 0 ? "PASS" : "FAIL", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
