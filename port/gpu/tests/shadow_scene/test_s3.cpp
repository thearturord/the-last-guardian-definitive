// SPDX-License-Identifier: GPL-2.0-or-later
// S3: recording, the commit contract, hand-written expected traces, and the owned decisions checked on depth values by a small software rasterizer.
#include <algorithm>
#include <cmath>
#include <random>
#include <thread>
#include "fixture.h"
#include "shadow_scene/record.h"

namespace shadow::test {
namespace {
struct TraceSink : CommandSink {
    std::vector<std::string> lines;
    std::vector<Command> commands;
    u32 submits{};
    bool accept{true};
    bool Submit(const std::vector<Command>& unit) override {
        ++submits;
        if (!accept) return false;
        commands = unit;
        lines.clear();
        for (const Command& c : unit) lines.push_back(ToText(c));
        return true;
    }
};
/// Plans, compiles, records (spans in the given completion order) and commits. The fake scheduler: deterministic, any order.
Schedule Build(const World& w, const Snapshot& s, u32 per_span = 256, const TargetLease* target = nullptr) {
    CompileOptions opt;
    opt.packets_per_span = per_span;
    return Ok(Compile(Ok(Describe(s, Ok(Select(s, w.View())), target != nullptr ? *target : w.Target(s))), w.Resources(s), opt));
}
std::vector<std::string> Run(const Schedule& s, std::vector<u32> order = {}, CommandSink* to = nullptr) {
    if (order.empty()) {
        for (u32 i = 0; i < s->spans.size(); ++i) order.push_back(i);
    }
    Unit unit{s};
    for (const u32 i : order) CHECK(!unit.Deliver(Ok(RecordSpan(s, i))));
    TraceSink trace;
    CHECK(!unit.Commit(to != nullptr ? *to : trace, {s->pass.stamp.load, s->pass.target.atlas}));
    return trace.lines;
}
std::size_t FirstDifference(const std::vector<std::string>& a, const std::vector<std::string>& b) {
    std::size_t i = 0;
    while (i < a.size() && i < b.size() && a[i] == b[i]) ++i;
    return i == a.size() && i == b.size() ? ~std::size_t{0} : i;
}

// Written by hand from the fixture's numbers, not copied from output: resources R0 index, R1 vertex, R2 slot; objects at x = 3 (I0) and x = 1 (I1)
const std::vector<std::string> TwoObjects = {
    "read R0.1 v1 s1 [0+72] index",
    "read R1.1 v1 s1 [0+65536] vertex",
    "write R2.1 v1 s1 [0+16777216] depth",
    "begin R2.1 slot 0 size 2048 frame 1/1/101",
    "clear 1",
    "viewport 0 0 2048 2048",
    "pipeline rigid_opaque less_equal cull back bias 0 0 stride 12 at 0",
    "index R0.1 u16",
    "vertex R1.1",
    "constants 1 0 0 1.5 0 1 0 0.5 0 0 0.5 2.75 0 0 0 5",
    "draw I1.1 section 0 first 0 count 36 base 0",
    "constants 1 0 0 3.5 0 1 0 0.5 0 0 0.5 2.75 0 0 0 5",
    "draw I0.1 section 0 first 0 count 36 base 0",
    "end",
    "signal 1",
};
const std::vector<std::string> EmptyView = {
    "write R2.1 v1 s1 [0+16777216] depth", "begin R2.1 slot 0 size 2048 frame 1/1/101", "clear 1", "viewport 0 0 2048 2048", "end", "signal 1",
};
void Traces() {
    World w;
    const Key far = w.Add(3);
    w.Add(1);
    const Snapshot s = w.Seal();
    const auto got = Run(Build(w, s));
    CHECK(got == TwoObjects);
    if (got != TwoObjects) {
        const std::size_t i = FirstDifference(got, TwoObjects);
        std::printf("  line %zu\n  got  %s\n  want %s\n", i, i < got.size() ? got[i].c_str() : "-", i < TwoObjects.size() ? TwoObjects[i].c_str() : "-");
    }
    World e;
    CHECK(Run(Build(e, e.Seal())) == EmptyView); // a scheduled view without casters still clears
    // negative controls: each change shows at its own line, and only a sound plan gives the expected trace
    World moved;
    moved.Add(3);
    const Key m1 = moved.Add(1);
    InstanceRec o = World::Object(moved.mesh, 1);
    o.world[3] = 1.25f;
    CHECK(!moved.store.Update(m1, o));
    CHECK(FirstDifference(Run(Build(moved, moved.Seal())), TwoObjects) == 9); // the first object's constants
    CHECK(!w.store.Remove<InstanceRec>(far, Provenance::EngineImport));
    const auto dropped = Run(Build(w, w.Seal()));
    CHECK(dropped.size() == TwoObjects.size() - 2 && std::none_of(dropped.begin(), dropped.end(), [](const std::string& l) { return l.starts_with("draw I0"); }));
    // state changes inside a span, by hand: the second section has the other raster state (material flag 0x2), the second object goes back to the first
    World two;
    MeshRec m = *two.store.Peek<MeshRec>(two.mesh);
    const Key flagged = Ok(two.store.Create(MaterialRec{AlphaMode::Opaque, {}, 0, 0, 0x2, Provenance::Asset}));
    m.sections.push_back({Topology::TriangleList, 36, 6, 2, flagged});
    CHECK(!two.store.Update(two.mesh, m));
    two.Add(1), two.Add(3);
    const Snapshot ts = two.Seal();
    ResourceTable facts = two.Resources(ts);
    ResourceState skin = *facts.Find(two.vb);
    skin.ready = Readiness::Pending, skin.writer = 7; // and a producer to wait for
    facts.Set(skin);
    CompileOptions opt;
    opt.node = 9, opt.others = {{7, {}}};
    const auto lines = Run(Ok(Compile(Ok(two.Plan(ts)), facts, opt)));
    const std::string back = "pipeline rigid_opaque less_equal cull back bias 0 0 stride 12 at 0", none = "pipeline rigid_opaque less_equal cull none bias 0 0 stride 12 at 0";
    const std::string c1 = "constants 1 0 0 1.5 0 1 0 0.5 0 0 0.5 2.75 0 0 0 5", c3 = "constants 1 0 0 3.5 0 1 0 0.5 0 0 0.5 2.75 0 0 0 5";
    CHECK(lines == (std::vector<std::string>{"wait 7", "read R0.1 v1 s1 [0+84] index", "read R1.1 v1 s1 [0+65536] vertex", "write R2.1 v1 s1 [0+16777216] depth",
                                             "begin R2.1 slot 0 size 2048 frame 1/1/101", "clear 1", "viewport 0 0 2048 2048",
                                             back, "index R0.1 u16", "vertex R1.1", c1, "draw I0.1 section 0 first 0 count 36 base 0",
                                             none, c1, "draw I0.1 section 1 first 36 count 6 base 2",
                                             back, c3, "draw I1.1 section 0 first 0 count 36 base 0",
                                             none, c3, "draw I1.1 section 1 first 36 count 6 base 2", "end", "signal 9"}));
    // deterministic: the same inputs again give the same text
    World w2;
    w2.Add(3), w2.Add(1);
    CHECK(Run(Build(w2, w2.Seal())) == TwoObjects);
}

void Commit() {
    World w;
    for (int i = 0; i < 9; ++i) w.Add(-4.f + static_cast<float>(i));
    const Snapshot s = w.Seal();
    const Schedule plan = Build(w, s, 2);
    CHECK(plan->spans.size() == 5);
    // reversed and shuffled completion, then real threads: the same trace
    const auto in_order = Run(plan);
    CHECK(Run(plan, {4, 3, 2, 1, 0}) == in_order && Run(plan, {2, 0, 4, 1, 3}) == in_order);
    {
        Unit unit{plan};
        std::vector<std::thread> workers;
        for (u32 i = 0; i < 5; ++i) {
            workers.emplace_back([&, i] {
                Chunk c = std::get<Chunk>(RecordSpan(plan, i));
                (void)unit.Deliver(std::move(c));
            });
        }
        for (auto& t : workers) t.join();
        TraceSink sink;
        CHECK(!unit.Commit(sink, {1, w.atlas}) && sink.lines == in_order);
    }
    const Live live{1, w.atlas};
    const auto code = [](const std::optional<Refusal>& r) { return r ? r->code : Code::Count; };
    const auto chunk = [&](u32 i) { return Ok(RecordSpan(plan, i)); };
    { // incomplete: nothing escapes; completes later; commits once
        Unit u{plan};
        TraceSink sink;
        for (u32 i = 0; i < 4; ++i) CHECK(!u.Deliver(chunk(i)));
        CHECK(code(u.Commit(sink, live)) == Code::NotRecorded && sink.submits == 0);
        CHECK(code(u.Deliver(chunk(0))) == Code::AlreadyCommitted); // the same span twice
        CHECK(!u.Deliver(chunk(4)) && !u.Commit(sink, live) && sink.lines == in_order);
        CHECK(code(u.Commit(sink, live)) == Code::AlreadyCommitted && sink.submits == 1 && code(u.Deliver(chunk(1))) == Code::AlreadyCommitted);
    }
    { // cancelled before the commit; a late worker changes nothing
        Unit u{plan};
        TraceSink sink;
        CHECK(!u.Deliver(chunk(0)));
        u.Cancel();
        CHECK(code(u.Deliver(chunk(1))) == Code::Cancelled && code(u.Commit(sink, live)) == Code::Cancelled && sink.submits == 0);
    }
    const auto full = [&](Unit& u) { for (u32 i = 0; i < 5; ++i) CHECK(!u.Deliver(chunk(i))); };
    { // a level load, then a resize, between the plan and the commit
        TraceSink sink;
        Unit a{plan}, b{plan};
        full(a), full(b);
        CHECK(code(a.Commit(sink, {2, w.atlas})) == Code::Cancelled);
        Key resized = w.atlas;
        ++resized.generation;
        CHECK(code(b.Commit(sink, {1, resized})) == Code::Cancelled && sink.submits == 0);
        CHECK(code(a.Commit(sink, live)) == Code::Cancelled); // and stays cancelled
    }
    { // a sink that refuses: no retry
        Unit u{plan};
        full(u);
        TraceSink sink;
        sink.accept = false;
        CHECK(code(u.Commit(sink, live)) == Code::SinkRefused && code(u.Commit(sink, live)) == Code::AlreadyCommitted && sink.submits == 1);
    }
    CHECK(code(Unit{plan}.Deliver(Ok(RecordSpan(Build(w, s, 2), 0)))) == Code::Stale); // a span of an equal but other schedule
    CHECK(CodeOf(RecordSpan(plan, 5)) == Code::InvalidRecord && CodeOf(RecordSpan(nullptr, 0)) == Code::InvalidRecord);
    // a late worker records frame N after frame N+1 moved, removed and reset everything; the storage stays until the GPU is done
    World old;
    const Key a = old.Add(3);
    old.Add(1);
    const Snapshot n = old.Seal();
    std::weak_ptr<const Backing> held;
    std::optional<Unit> unit;
    {
        const Schedule late = Build(old, n);
        held = late->uses[1].hold;
        unit.emplace(late);
        CHECK(!old.store.Update(a, World::Object(old.mesh, -2)) && !old.store.Remove<MeshRec>(old.mesh, Provenance::Asset));
        (void)old.Seal();
        old.store.ResetWorld(2);
        CHECK(!unit->Deliver(Ok(RecordSpan(late, 0))));
    }
    TraceSink sink;
    CHECK(!unit->Commit(sink, {1, old.atlas}) && sink.lines == TwoObjects);
    CHECK(!held.expired());
    unit->Completed();
    CHECK(held.expired());
}

// ----- a software depth target: 64 x 64, the traced state's rules (viewport, [0, w] clip on depth, nearest wins); no face culling (its winding is unproven)
struct Raster : CommandSink {
    static constexpr int N = 64;
    std::vector<float> depth = std::vector<float>(N * N, -1.f);
    const std::vector<Vec3>& vertices;
    const std::vector<u16>& indices;
    u32 draws{};
    Raster(const std::vector<Vec3>& v, const std::vector<u16>& i) : vertices(v), indices(i) {}
    bool Submit(const std::vector<Command>& unit) override {
        cmd::Constants k{};
        cmd::SetViewport vp{};
        bool less_equal = false;
        for (const Command& c : unit) {
            if (const auto* x = std::get_if<cmd::Clear>(&c)) std::fill(depth.begin(), depth.end(), x->depth);
            if (const auto* x = std::get_if<cmd::SetViewport>(&c)) vp = *x;
            if (const auto* x = std::get_if<cmd::Pipeline>(&c)) {
                if (x->cull != CullMode::None) return false;
                less_equal = x->compare == CompareOp::LessEqual;
            }
            if (const auto* x = std::get_if<cmd::Constants>(&c)) k = *x;
            if (const auto* x = std::get_if<cmd::Draw>(&c)) {
                ++draws;
                for (u32 t = 0; t + 2 < x->count; t += 3) Triangle(*x, t, k.clip_from_object, vp.v, less_equal);
            }
        }
        return true;
    }
    void Triangle(const cmd::Draw& d, u32 t, const std::array<float, 16>& m, const Viewport& v, bool less_equal) {
        double s[3][3];
        for (u32 i = 0; i < 3; ++i) {
            const Vec3& p = vertices.at(static_cast<std::size_t>(indices.at(d.first + t + i) + d.base));
            double c[4];
            for (u32 r = 0; r < 4; ++r) c[r] = double(m[4 * r]) * p[0] + double(m[4 * r + 1]) * p[1] + double(m[4 * r + 2]) * p[2] + m[4 * r + 3];
            s[i][0] = v.x + (c[0] / c[3] * 0.5 + 0.5) * v.w, s[i][1] = v.y + (0.5 - c[1] / c[3] * 0.5) * v.h, s[i][2] = c[2] / c[3];
        }
        const double area = (s[1][0] - s[0][0]) * (s[2][1] - s[0][1]) - (s[2][0] - s[0][0]) * (s[1][1] - s[0][1]);
        if (area == 0) return;
        for (int y = 0; y < N; ++y) {
            for (int x = 0; x < N; ++x) {
                const double px = x + 0.5, py = y + 0.5;
                double b[3];
                for (int i = 0; i < 3; ++i) {
                    const auto &p = s[(i + 1) % 3], &q = s[(i + 2) % 3];
                    b[i] = ((q[0] - p[0]) * (py - p[1]) - (q[1] - p[1]) * (px - p[0])) / area;
                }
                if (b[0] < 0 || b[1] < 0 || b[2] < 0) continue;
                const double z = b[0] * s[0][2] + b[1] * s[1][2] + b[2] * s[2][2];
                float& at = depth[static_cast<std::size_t>(y * N + x)];
                const float f = static_cast<float>(z);
                if (z >= 0 && z <= 1 && (less_equal ? f <= at : f < at)) at = f;
            }
        }
    }
};
const std::vector<Vec3> CubeVertices = {{-.5f, -.5f, -.5f}, {.5f, -.5f, -.5f}, {.5f, .5f, -.5f}, {-.5f, .5f, -.5f}, {-.5f, -.5f, .5f}, {.5f, -.5f, .5f}, {.5f, .5f, .5f}, {-.5f, .5f, .5f}};
const std::vector<u16> CubeIndices = {0, 1, 2, 0, 2, 3, 4, 6, 5, 4, 7, 6, 0, 4, 5, 0, 5, 1, 3, 2, 6, 3, 6, 7, 1, 5, 6, 1, 6, 2, 0, 3, 7, 0, 7, 4};
TargetLease Small(const World& w, const Snapshot& s, CompareOp compare = CompareOp::LessEqual) {
    TargetLease t = w.Target(s);
    t.size = Raster::N, t.depth.raster[0].cull = CullMode::None, t.depth.compare = compare;
    return t;
}
InstanceRec Cube(const World& w, Vec3 at, float size) {
    InstanceRec o = World::Object(w.mesh, 0);
    o.world = {size, 0, 0, at[0], 0, size, 0, at[1], 0, 0, size, at[2]};
    const float h = size * 0.5f;
    o.bounds = {{at[0] - h, at[1] - h, at[2] - h}, {at[0] + h, at[1] + h, at[2] + h}};
    return o;
}
std::vector<float> Draw(const World& w, const Snapshot& s, const Pass* edited = nullptr, CompareOp compare = CompareOp::LessEqual, u32* draws = nullptr) {
    const TargetLease t = Small(w, s, compare);
    const Schedule plan = edited != nullptr ? Ok(Compile(*edited, w.Resources(s), {})) : Build(w, s, 2, &t);
    Raster r{CubeVertices, CubeIndices};
    Run(plan, {}, &r);
    if (draws != nullptr) *draws = r.draws;
    return r.depth;
}
void Depth() {
    { // by hand: a unit cube at (2, 1, 0) spans x [1.5, 2.5], y [0.5, 1.5] of [-5, 5]; its near face at z = -0.5 has depth (-0.5 + 5) / 10
        World w;
        Ok(w.store.Create(Cube(w, {2, 1, 0}, 1)));
        const auto d = Draw(w, w.Seal());
        const auto at = [&](double x, double y) { return d[static_cast<std::size_t>(int((5 - y) * 6.4) * 64 + int((x + 5) * 6.4))]; };
        CHECK(std::fabs(at(2, 1) - 0.45f) < 1e-6f && at(1.2, 1) == 1.f && at(2.8, 1) == 1.f && at(2, 0.2) == 1.f && at(2, 1.8) == 1.f);
        CHECK(std::count_if(d.begin(), d.end(), [](float f) { return f < 1.f; }) == 42); // 7 x 6 pixel centres: x 41.6..48, y 22.4..28.8
    }
    // a crowd with equal distances, overlaps and shared faces
    World w;
    std::mt19937 rng{7};
    const auto pick = [&](int n) { return static_cast<float>(static_cast<int>(rng() % static_cast<unsigned>(2 * n + 1)) - n); };
    for (int i = 0; i < 40; ++i) Ok(w.store.Create(Cube(w, {pick(4), pick(4), pick(4)}, 1.f + static_cast<float>(rng() % 3) * 0.5f)));
    const Snapshot s = w.Seal();
    const Selection sel = Ok(Select(s, w.View()));
    CHECK(sel.casters.size() == 40 && sel.exact_ties > 0);
    for (const CompareOp compare : {CompareOp::Less, CompareOp::LessEqual}) {
        const auto owned = Draw(w, s, nullptr, compare);
        Pass p = Ok(Describe(s, sel, Small(w, s, compare)));
        // claim 1: the order (so the engine's unspecified order of ties too) does not change the depth
        for (int round = 0; round < 5; ++round) {
            std::shuffle(p.packets.begin(), p.packets.end(), rng);
            CHECK(Draw(w, s, &p, compare) == owned);
        }
        // claim 2: casters the depth hides can be drawn or not: leaving any one out changes the depth exactly when it is visible in it
        u32 hidden = 0, visible = 0;
        const Pass whole = Ok(Describe(s, sel, Small(w, s, compare)));
        for (std::size_t i = 0; i < whole.packets.size(); ++i) {
            Pass less = whole;
            less.packets.erase(less.packets.begin() + static_cast<std::ptrdiff_t>(i));
            const auto d = Draw(w, s, &less, compare);
            bool farther = true;
            for (std::size_t q = 0; q < d.size(); ++q) farther = farther && d[q] >= owned[q];
            CHECK(farther); // never nearer: dropping a caster can only lose shadow
            ++(d == owned ? hidden : visible);
        }
        CHECK(hidden > 0 && visible > 0); // (both cases happen in this crowd: the check is not empty)
    }
    { // a caster behind a bigger one changes nothing; moved aside it does
        World a;
        Ok(a.store.Create(Cube(a, {0, 0, -2}, 3)));
        const auto alone = Draw(a, a.Seal());
        const Key behind = Ok(a.store.Create(Cube(a, {0, 0, 2}, 1)));
        u32 draws = 0;
        CHECK(Draw(a, a.Seal(), nullptr, CompareOp::LessEqual, &draws) == alone && draws == 2);
        CHECK(!a.store.Update(behind, Cube(a, {3, 0, 2}, 1)));
        CHECK(Draw(a, a.Seal()) != alone);
    }
    { // the selection loses nothing: every cube the frustum test rejects would have drawn no pixel
        World a;
        for (int i = 0; i < 60; ++i) Ok(a.store.Create(Cube(a, {pick(8), pick(8), pick(8)}, 1.5f)));
        const Snapshot f = a.Seal();
        const Selection kept = Ok(Select(f, a.View()));
        CHECK(kept.casters.size() > 5 && kept.casters.size() < 55);
        Selection all = kept;
        all.casters.clear();
        f.ForEach<InstanceRec>([&](Key k, const InstanceRec&) { all.casters.push_back(k); });
        const Pass every = Ok(Describe(f, all, Small(a, f)));
        CHECK(every.packets.size() == 60 && Draw(a, f, &every) == Draw(a, f));
    }
}
} // namespace

void RunS3() {
    Traces();
    Commit();
    Depth();
}
} // namespace shadow::test
