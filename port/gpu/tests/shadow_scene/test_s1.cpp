// SPDX-License-Identifier: GPL-2.0-or-later
// S1: the persistent scene and the independent caster selection.
#include <algorithm>
#include <limits>
#include "fixture.h"

namespace shadow::test {
namespace {
Verdict VerdictOf(const Selection& s, Key k) {
    for (const Decision& d : s.decisions) {
        if (d.instance == k) return d.verdict;
    }
    return Verdict::Count;
}
const Decision* DecisionOf(const Selection& s, Key k) {
    for (const Decision& d : s.decisions) {
        if (d.instance == k) return &d;
    }
    return nullptr;
}

void Store() {
    World w;
    const Key a = w.Add(1), b = w.Add(2);
    const Snapshot n = w.Seal();
    // frame N survives every later edit
    InstanceRec moved = World::Object(w.mesh, 3);
    CHECK(!w.store.Update(a, moved));
    CHECK(!w.store.Remove<InstanceRec>(b, Provenance::EngineImport));
    const Key c = w.Add(4); // reuses b's index with a new generation
    CHECK(c.index == b.index && c.generation == b.generation + 1);
    const Snapshot n1 = w.Seal();
    CHECK(n.Get<InstanceRec>(a)->bounds.lo[0] == 1.f && n1.Get<InstanceRec>(a)->bounds.lo[0] == 3.f);
    CHECK(n.Get<InstanceRec>(b) != nullptr && n1.Get<InstanceRec>(b) == nullptr && n1.Get<InstanceRec>(c) != nullptr && n.Get<InstanceRec>(c) == nullptr);
    CHECK(n1.VersionOf<InstanceRec>(a) == 2 && n.VersionOf<InstanceRec>(a) == 1);
    CHECK(std::count(n1.Changed().begin(), n1.Changed().end(), a) == 1 && n1.Removed().size() == 1 && n1.Removed()[0] == b);
    // dead handles, wrong kind, wrong epoch, unknown provenance, retirement without proof, seal order
    CHECK(w.store.Update(b, moved)->code == Code::DeadHandle);
    CHECK(w.store.Update(Key{a.epoch, a.index, a.generation, Kind::Mesh}, moved)->code == Code::WrongKind);
    CHECK(w.store.Update(Key{9, a.index, a.generation, Kind::Instance}, moved)->code == Code::WrongEpoch);
    InstanceRec unknown = moved;
    unknown.provenance = Provenance::Unknown;
    CHECK(CodeOf(w.store.Create(unknown)) == Code::InvalidRecord && w.store.Update(a, unknown)->code == Code::InvalidRecord);
    CHECK(w.store.Remove<InstanceRec>(a, Provenance::Unknown)->code == Code::NoRetireProof);
    CHECK(w.store.Remove<InstanceRec>(a, Provenance::PassOutput)->code == Code::NoRetireProof);
    CHECK(CodeOf(w.store.Seal({1, w.frame, 1})) == Code::StaleSeal && CodeOf(w.store.Seal({2, 99, 1})) == Code::WrongEpoch);
    // world change: every old handle dies; sealed frames keep their data
    w.store.ResetWorld(2);
    CHECK(w.store.Update(a, moved)->code == Code::WrongEpoch);
    const Snapshot fresh = Ok(w.store.Seal({2, 1, 1}));
    CHECK(fresh.Get<InstanceRec>(a) == nullptr && n1.Get<InstanceRec>(a) != nullptr);
    // many records across pages: copy on write keeps an older page intact
    World big;
    std::vector<Key> keys;
    for (int i = 0; i < 200; ++i) keys.push_back(big.Add(static_cast<float>(i % 7) - 3.f));
    const Snapshot s0 = big.Seal();
    CHECK(!big.store.Update(keys[150], World::Object(big.mesh, -4)));
    const Snapshot s1 = big.Seal();
    CHECK(s0.Get<InstanceRec>(keys[150])->bounds.lo[0] == static_cast<float>(150 % 7) - 3.f && s1.Get<InstanceRec>(keys[150])->bounds.lo[0] == -4.f);
    CHECK(s1.Changed().size() == 1);
}

void Selection1() {
    World w;
    const Key near = w.Add(1), mid = w.Add(2.5f), out = w.Add(6), masked = w.Add(0, 0x100), left = w.Add(-3);
    const Snapshot s = w.Seal();
    const Selection sel = Ok(Select(s, w.View()));
    // owned order: nearest centre first (centres 1.5, 3.0, -2.5 from eye 0 on x; y and z 0.5)
    CHECK(sel.casters.size() == 3 && sel.casters[0] == near && sel.casters[1] == left && sel.casters[2] == mid);
    CHECK(VerdictOf(sel, out) == Verdict::OutsideFrustum && DecisionOf(sel, out)->index == 3); // right: +x
    CHECK(VerdictOf(sel, masked) == Verdict::ObjectMasked);
    CHECK(sel.decisions.size() == 5 && sel.exact_ties == 0);
    // every exclusion rule, in the engine's order
    struct Case {
        const char* what;
        void (*edit)(InstanceRec&);
        Verdict want;
    };
    const Case cases[] = {
        {"not shown", [](InstanceRec& o) { o.state_low = 0; }, Verdict::NotShown},
        {"mask 0x1", [](InstanceRec& o) { o.flags = 0x1; }, Verdict::ObjectMasked},
        {"no component", [](InstanceRec& o) { o.component_present = false; }, Verdict::ComponentInactive},
        {"component inactive", [](InstanceRec& o) { o.component_active = false; }, Verdict::ComponentInactive},
        {"pass 0x200", [](InstanceRec& o) { o.flags = 0x200; }, Verdict::PassExcluded},
        {"pass 0x1000 (forced bit)", [](InstanceRec& o) { o.flags = 0x1000; }, Verdict::PassExcluded},
        {"pass 0x100000 (forced bit)", [](InstanceRec& o) { o.flags = 0x100000; }, Verdict::PassExcluded},
        {"both masks: the object mask decides first", [](InstanceRec& o) { o.flags = 0x300; }, Verdict::ObjectMasked},
        {"not member", [](InstanceRec& o) { o.categories = 2; }, Verdict::Count},
        {"skinned, bounds not ready", [](InstanceRec& o) { o.state_high = 1; }, Verdict::SkinBoundsNotReady},
        {"camera-pass bit 0x400 is not a light exclusion", [](InstanceRec& o) { o.flags = 0x400; }, Verdict::Selected},
        {"cascade-only bit 0x8000 is not a light exclusion", [](InstanceRec& o) { o.flags = 0x8000; }, Verdict::Selected},
    };
    for (const Case& c : cases) {
        World x;
        InstanceRec o = World::Object(x.mesh, 1);
        c.edit(o);
        const Key k = Ok(x.store.Create(o));
        const Selection r = Ok(Select(x.Seal(), x.View()));
        const bool pass = VerdictOf(r, k) == c.want;
        if (!pass) std::printf("  case: %s\n", c.what);
        CHECK(pass);
    }
    // bypasses: outside the frustum but kept (component flag 0x10, instance group, skin force-once); force-once reported as the engine's side effect
    {
        World x;
        InstanceRec a = World::Object(x.mesh, 20), b = a, c = a;
        a.component_bypass = true, b.instance_group = true;
        c.state_high = 1, c.skin_bounds_ready = true, c.skin_force_once = true, c.bounds_frame = 1;
        const Key ka = Ok(x.store.Create(a)), kb = Ok(x.store.Create(b)), kc = Ok(x.store.Create(c));
        const Selection r = Ok(Select(x.Seal(), x.View()));
        CHECK(r.casters.size() == 3 && DecisionOf(r, ka)->bypass == 1 && DecisionOf(r, kb)->bypass == 2 && DecisionOf(r, kc)->bypass == 3);
        CHECK(r.force_once_consumed.size() == 1 && r.force_once_consumed[0] == kc);
    }
    // skinned bounds must come from a producer stamped for this frame (else the whole view is refused, before any clear)
    {
        World x;
        InstanceRec o = World::Object(x.mesh, 1);
        o.state_high = 1, o.skin_bounds_ready = true, o.bounds_frame = 7;
        const Key k = Ok(x.store.Create(o));
        const auto r = Select(x.Seal(), x.View());
        CHECK(CodeOf(r) == Code::SkinBoundsUnpublished && std::get<Refusal>(r).subject == k);
    }
}

void Planes() {
    // all six planes, boundary contact and just across it
    for (u32 i = 0; i < 6; ++i) {
        World x;
        constexpr u32 axes[6] = {2, 2, 0, 0, 1, 1};              // near, far, left, right, top, bottom
        constexpr float signs[6] = {-1.f, 1.f, -1.f, 1.f, 1.f, -1.f};
        const float sgn = signs[i];
        InstanceRec touch = World::Object(x.mesh, 0), across = touch;
        const u32 axis = axes[i];
        for (InstanceRec* o : {&touch, &across}) {
            o->bounds.lo = {-0.5f, -0.5f, -0.5f}, o->bounds.hi = {0.5f, 0.5f, 0.5f};
        }
        // the nearest corner exactly on the plane (s == -d: inside) and a hair beyond it (outside)
        touch.bounds.lo[axis] = sgn > 0 ? 5.f : -6.f, touch.bounds.hi[axis] = sgn > 0 ? 6.f : -5.f;
        across.bounds.lo[axis] = sgn > 0 ? std::nextafter(5.f, 6.f) : -6.f, across.bounds.hi[axis] = sgn > 0 ? 6.f : std::nextafter(-5.f, -6.f);
        const Key kt = Ok(x.store.Create(touch)), ka = Ok(x.store.Create(across));
        const Selection r = Ok(Select(x.Seal(), x.View()));
        CHECK(VerdictOf(r, kt) == Verdict::Selected);
        CHECK(VerdictOf(r, ka) == Verdict::OutsideFrustum && DecisionOf(r, ka)->index == i);
    }
    // the derived planes by hand: a unit axis and distance -5 each, in the engine's order; a perspective light keeps its apex outside the near plane
    std::array<Plane, 6> f{};
    CHECK(policy::Frustum(CubeLight().clip_from_world, f));
    CHECK(f[0].n == (Vec3{0, 0, -1}) && f[1].n == (Vec3{0, 0, 1}) && f[2].n == (Vec3{-1, 0, 0}) && f[3].n == (Vec3{1, 0, 0}) && f[4].n == (Vec3{0, 1, 0}) && f[5].n == (Vec3{0, -1, 0}));
    for (const Plane& q : f) CHECK(q.d == -5.f);
    const Mat44 spot{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 2, 1, 0, 0, -2, 0}; // 90 degrees along +z, near 1, far 2: clip = (x, y, 2z - 2, z)
    CHECK(policy::Frustum(spot, f));
    CHECK(!policy::OutsideAny(f, Box{{-0.1f, -0.1f, 1.4f}, {0.1f, 0.1f, 1.6f}}));
    CHECK(policy::OutsideAny(f, Box{{-0.1f, -0.1f, 0.f}, {0.1f, 0.1f, 0.5f}}) && policy::OutsideAny(f, Box{{-0.1f, -0.1f, 2.5f}, {0.1f, 0.1f, 3.f}}));
    CHECK(policy::OutsideAny(f, Box{{1.8f, 0, 1.4f}, {2.f, 0.1f, 1.6f}}) && !policy::OutsideAny(f, Box{{1.4f, 0, 1.4f}, {2.f, 0.1f, 1.6f}}));
    // the planes' summation order is the engine's: (y + x) + z (checked on values where the order matters)
    // by hand: (1 + 1e8) rounds to 1e8, - 1e8 = 0, not above 0.5: inside; summed (x + z) + y it would be 1: outside
    CHECK(!policy::OutsidePlane(Plane{{1e8f, 1.f, -1e8f}, -0.5f}, Box{{1.f, 1.f, 1.f}, {1.f, 1.f, 1.f}}));
}

void OrderAndChanges() {
    // reordered creation gives the same selection; duplicates (shared mesh, same bounds) are a counted tie ordered by key
    World a, b;
    const Key a1 = a.Add(1), a2 = a.Add(-2.5f), a3 = a.Add(3); // centres 1.5, -2, 3.5: distinct distances
    const Key b3 = b.Add(3), b2 = b.Add(-2.5f), b1 = b.Add(1);
    const Selection sa = Ok(Select(a.Seal(), a.View())), sb = Ok(Select(b.Seal(), b.View()));
    CHECK(sa.casters == (std::vector<Key>{a1, a2, a3}) && sb.casters == (std::vector<Key>{b1, b2, b3}));
    CHECK(sa.d2 == sb.d2);
    // every axis counts in the distance: the same x and y, another z; the same x and z, another y
    World axes;
    InstanceRec deep = World::Object(axes.mesh, 1), high = deep;
    deep.bounds = {{1, 0, 3}, {2, 1, 4}}, high.bounds = {{1, 2, 0}, {2, 3, 1}};
    const Key kd = Ok(axes.store.Create(deep)), kh = Ok(axes.store.Create(high)), kn = axes.Add(1);
    const Selection sx = Ok(Select(axes.Seal(), axes.View()));
    CHECK(sx.casters == (std::vector<Key>{kn, kh, kd}) && sx.d2 == (std::vector<float>{2.75f, 8.75f, 14.75f})); // 1.5^2 + 0.5^2 + {0.5, 2.5, 3.5}^2 + ...
    World t;
    const Key t1 = t.Add(1), t2 = t.Add(1), t3 = t.Add(1);
    const Selection st = Ok(Select(t.Seal(), t.View()));
    CHECK(st.casters == (std::vector<Key>{t1, t2, t3}) && st.exact_ties == 2);
    CHECK(CompareWithLegacyOrder(st).equal_keys == 2); // the engine's order of these three is unspecified
    // a moving object changes only its own decision
    World m;
    const Key m1 = m.Add(1), m2 = m.Add(2);
    const Selection before = Ok(Select(m.Seal(), m.View()));
    CHECK(!m.store.Update(m2, World::Object(m.mesh, 8)));
    const Selection after = Ok(Select(m.Seal(), m.View()));
    CHECK(before.casters.size() == 2 && after.casters == std::vector<Key>{m1} && VerdictOf(after, m2) == Verdict::OutsideFrustum);
    // the light moves, the objects do not: order and membership change for that reason only
    World l;
    const Key l1 = l.Add(1), l2 = l.Add(-3);
    const Selection l0 = Ok(Select(l.Seal(), l.View()));
    CHECK(l0.casters == (std::vector<Key>{l1, l2}));
    CHECK(!l.store.Update(l.light, CubeLight({-4, 0, 0})));
    const Selection lmoved = Ok(Select(l.Seal(), l.View()));
    CHECK(lmoved.casters == (std::vector<Key>{l2, l1}));
    LightRec narrow = CubeLight();
    narrow.clip_from_world[0] = 2.f, narrow.clip_from_world[12] = -5.f; // clip.x = 2x - 5: the left plane at x = 0, the right still at 5
    CHECK(!l.store.Update(l.light, narrow));
    const Selection lnarrow = Ok(Select(l.Seal(), l.View()));
    CHECK(lnarrow.casters == std::vector<Key>{l1} && VerdictOf(lnarrow, l2) == Verdict::OutsideFrustum && DecisionOf(lnarrow, l2)->index == 2);
}

void ViewsAndInvalid() {
    World w;
    w.Add(1);
    const Snapshot s = w.Seal();
    ViewRequest none = w.View();
    none.scheduled = false;
    CHECK(CodeOf(Select(s, none)) == Code::NoView);
    World e;
    const Selection empty = Ok(Select(e.Seal(), e.View())); // a scheduled view with no casters is a plan, not a refusal
    CHECK(empty.casters.empty() && empty.decisions.empty());
    // the light: cached, border, stale key, degenerate plane, non-finite eye
    const auto light_case = [](void (*edit)(LightRec&)) {
        World x;
        x.Add(1);
        LightRec l = CubeLight();
        edit(l);
        CHECK(!x.store.Update(x.light, l));
        return CodeOf(Select(x.Seal(), x.View()));
    };
    CHECK(light_case([](LightRec& l) { l.cached = true; }) == Code::CachedLight);
    CHECK(light_case([](LightRec& l) { l.viewport_scale = 1.25f; }) == Code::BorderLight);
    CHECK(light_case([](LightRec& l) { l.clip_from_world = {}; }) == Code::InvalidLight);
    CHECK(light_case([](LightRec& l) { l.eye[1] = std::numeric_limits<float>::infinity(); }) == Code::InvalidLight);
    ViewRequest stale = w.View();
    stale.light.generation++;
    CHECK(CodeOf(Select(s, stale)) == Code::Stale);
    // invalid bounds refuse the whole view (named), never just skip the object
    const auto bounds_case = [](void (*edit)(InstanceRec&)) {
        World x;
        InstanceRec o = World::Object(x.mesh, 1);
        edit(o);
        Ok(x.store.Create(o));
        return CodeOf(Select(x.Seal(), x.View()));
    };
    CHECK(bounds_case([](InstanceRec& o) { o.bounds.lo[0] = std::numeric_limits<float>::quiet_NaN(); }) == Code::InvalidBounds);
    CHECK(bounds_case([](InstanceRec& o) { o.bounds.lo[2] = 5.f; }) == Code::InvalidBounds);
    CHECK(bounds_case([](InstanceRec& o) { o.bounds_from = Provenance::Unknown; }) == Code::InvalidBounds);
    CHECK(bounds_case([](InstanceRec& o) { o.bounds = {{1e30f, 0, 0}, {3e38f, 1, 1}}, o.component_bypass = true; }) == Code::InvalidBounds);
}

void Occluders() {
    // an occluder slab in front of x in [2, 4]; an opening through it around y in [0, 1]
    OccluderVolume slab;
    slab.planes = {{{-1, 0, 0}, 2}, {{1, 0, 0}, -4}, {{0, -1, 0}, -5}, {{0, 1, 0}, -5}, {{0, 0, -1}, -5}, {{0, 0, 1}, -5}};
    World w;
    const Key behind = w.Add(2.5f), clear = w.Add(-1);
    const Snapshot s = w.Seal();
    ViewRequest r = w.View();
    std::vector<OccluderVolume> vols{slab};
    r.occluders = vols;
    const Selection hidden = Ok(Select(s, r));
    CHECK(VerdictOf(hidden, behind) == Verdict::Occluded && VerdictOf(hidden, clear) == Verdict::Selected);
    // by hand: x in [1.5, 2.5] straddles the volume's x = 2 plane: only a box wholly inside the volume is hidden
    World part;
    const Key straddles = part.Add(1.5f);
    ViewRequest rp = part.View();
    rp.occluders = vols;
    CHECK(VerdictOf(Ok(Select(part.Seal(), rp)), straddles) == Verdict::Selected);
    vols[0].openings = {{{{0, -1, 0}, 0.5f}, {{0, 1, 0}, -1.5f}}};
    const Selection seen = Ok(Select(s, r));
    CHECK(VerdictOf(seen, behind) == Verdict::Selected);
    ViewRequest missing = w.View();
    missing.occluders_supplied = false;
    CHECK(CodeOf(Select(s, missing)) == Code::OccluderInputMissing);
    // the occluder weight (component + 0x18c) scales the plane distance
    World ww;
    InstanceRec o = World::Object(ww.mesh, 2.5f);
    o.occluder_w = 0.f; // by hand: every plane passes through the origin; +x gives s = 3 > -0.5, so the box is not inside the volume
    const Key kw = Ok(ww.store.Create(o));
    ViewRequest rw = ww.View();
    std::vector<OccluderVolume> slab_only{slab};
    rw.occluders = slab_only;
    const Selection sw = Ok(Select(ww.Seal(), rw));
    CHECK(VerdictOf(sw, kw) == Verdict::Selected);
    o.occluder_w = std::numeric_limits<float>::quiet_NaN(); // not supplied: refused, never taken as zero
    CHECK(!ww.store.Update(kw, o));
    CHECK(CodeOf(Select(ww.Seal(), rw)) == Code::OccluderInputMissing);
}
} // namespace

void RunS1() {
    Store();
    Selection1();
    Planes();
    OrderAndChanges();
    ViewsAndInvalid();
    Occluders();
}
} // namespace shadow::test
