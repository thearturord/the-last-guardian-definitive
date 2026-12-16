// SPDX-License-Identifier: GPL-2.0-or-later
// Build with -ffp-contract=off: every expression keeps the engine's operation order (no fused multiply-add).
#include "shadow_scene/visibility.h"
#include <algorithm>
#include <numeric>
#if defined(__SSE__)
#include <xmmintrin.h>
#endif

namespace shadow {
const char* VerdictName(Verdict v) {
    static constexpr const char* n[] = {"selected", "not_member", "not_shown", "object_masked", "component_inactive", "pass_excluded",
                                        "skin_bounds_not_ready", "outside_frustum", "occluded"};
    return v < Verdict::Count ? n[static_cast<u8>(v)] : "?";
}

namespace policy {
bool Frustum(const Mat44& m, std::array<Plane, 6>& out) {
    // inside: 0 <= z <= w, -w <= x <= w, -w <= y <= w; as n.p + d <= 0 (columns: x 0, y 1, z 2, w 3)
    const auto plane = [&](float a, int ca, float b, int cb) {
        const auto at = [&](int r) { return a * m[static_cast<std::size_t>(4 * r + ca)] + b * m[static_cast<std::size_t>(4 * r + cb)]; };
        return Plane{{at(0), at(1), at(2)}, at(3)};
    };
    out = {plane(-1.f, 2, 0.f, 3), plane(1.f, 2, -1.f, 3), plane(-1.f, 3, -1.f, 0), plane(1.f, 0, -1.f, 3), plane(1.f, 1, -1.f, 3), plane(-1.f, 3, -1.f, 1)};
    for (Plane& p : out) {
        const float len = std::sqrt((p.n[1] * p.n[1] + p.n[0] * p.n[0]) + p.n[2] * p.n[2]);
        if (!Finite(len) || len == 0.f || !Finite(p.d)) return false;
        p.n = {p.n[0] / len, p.n[1] / len, p.n[2] / len};
        p.d /= len;
    }
    return true;
}
// OutsideAny (native_scene_cull.cpp 363): per plane the box corner chosen per axis by the sign bit of the normal, summed (y + x) + z
bool OutsidePlane(const Plane& p, const Box& b) {
    const float x = std::signbit(p.n[0]) ? b.hi[0] : b.lo[0];
    const float y = std::signbit(p.n[1]) ? b.hi[1] : b.lo[1];
    const float z = std::signbit(p.n[2]) ? b.hi[2] : b.lo[2];
    const float s = (p.n[1] * y + p.n[0] * x) + p.n[2] * z;
    return s > -p.d;
}
bool OutsideAny(const std::array<Plane, 6>& planes, const Box& b) {
    return std::any_of(planes.begin(), planes.end(), [&](const Plane& p) { return OutsidePlane(p, b); });
}
// CullRange 955-993: centre / half extent; inside every plane of the volume (s <= -r) and inside none of its openings (all s <= r) = hidden
bool OccludedBy(const OccluderVolume& v, const Box& b, float w) {
    const float cz = (b.hi[2] + b.lo[2]) * 0.5f, ez = (b.hi[2] - b.lo[2]) * 0.5f;
    const float cx = (b.lo[0] + b.hi[0]) * 0.5f, ex = (b.hi[0] - b.lo[0]) * 0.5f;
    const float cy = (b.lo[1] + b.hi[1]) * 0.5f, ey = (b.hi[1] - b.lo[1]) * 0.5f;
    if (v.planes.empty()) return false;
    for (const Plane& q : v.planes) {
        const float s = (q.n[1] * cy + q.n[0] * cx) + (q.n[2] * cz + w * q.d);
        const float r = (std::fabs(q.n[0]) * ex + std::fabs(q.n[1]) * ey) + std::fabs(q.n[2]) * ez;
        if (s > -r) return false;
    }
    for (const auto& opening : v.openings) {
        if (opening.empty()) continue;
        bool all = true;
        for (const Plane& q : opening) {
            const float s = (q.n[1] * cy + q.n[0] * cx) + (q.n[2] * cz + w * q.d);
            const float r = (std::fabs(q.n[1]) * ey + std::fabs(q.n[0]) * ex) + std::fabs(q.n[2]) * ez; // (this order in openings)
            if (s > r) {
                all = false;
                break;
            }
        }
        if (all) return false; // seen through an opening
    }
    return true;
}
// CullRange 1000-1003: the centre's distance terms, summed (dx dx + dz dz) + dy dy
float CentreDistanceSquared(const Box& b, const Vec3& eye) {
    const float cz = (b.hi[2] + b.lo[2]) * 0.5f;
    const float dz = cz - eye[2];
    const float dx = (b.lo[0] + b.hi[0]) * 0.5f - eye[0];
    const float dy = (b.lo[1] + b.hi[1]) * 0.5f - eye[1];
    return (dx * dx + dz * dz) + dy * dy;
}
} // namespace policy

float LegacyDistanceKey(float d2) {
#if defined(__SSE__)
    if (d2 == 0.0f) return 0.0f;
    const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(d2))); // (host rsqrtss: differs between CPU vendors)
    return ((r * r) * d2 + -3.0f) * ((r * -0.5f) * d2);
#else
    return std::sqrt(d2);
#endif
}

LegacyOrderReport CompareWithLegacyOrder(const Selection& s) {
    LegacyOrderReport out;
    for (std::size_t i = 1; i < s.d2.size(); ++i) {
        const float a = LegacyDistanceKey(s.d2[i - 1]), b = LegacyDistanceKey(s.d2[i]);
        out.equal_keys += a == b ? 1 : 0;
        out.inversions += a > b ? 1 : 0;
    }
    return out;
}

Result<Selection> Select(const Snapshot& snap, const ViewRequest& req) {
    const LightRec* light = snap.Get<LightRec>(req.light);
    if (light == nullptr) return Refusal{Code::Stale, req.light, "the nominated light is not in this snapshot"};
    if (light->cached) return Refusal{Code::CachedLight, req.light, "light + 0x238 bit 3: the cached path is not this experiment"};
    if (!(light->viewport_scale > 0.f) || !Finite(light->viewport_scale)) return Refusal{Code::InvalidLight, req.light, "viewport scale"};
    if (light->viewport_scale > 1.f) return Refusal{Code::BorderLight, req.light, "viewport scale above 1: the border step is not this experiment"};
    if (!Finite(light->eye) || !Finite(light->clip_from_world)) return Refusal{Code::InvalidLight, req.light, "non-finite eye or matrix"};
    std::array<Plane, 6> planes{};
    if (!policy::Frustum(light->clip_from_world, planes)) return Refusal{Code::InvalidLight, req.light, "degenerate frustum plane"};
    if (!req.scheduled) return Refusal{Code::NoView, req.light, "no shadow view for this light this frame (not an empty view)"};
    if (req.category >= 32) return Refusal{Code::InvalidRecord, {}, "category"};

    Selection out;
    out.stamp = snap.Stamp(), out.light = req.light;
    std::vector<std::pair<float, Key>> chosen;
    std::optional<Refusal> refused;
    snap.ForEach<InstanceRec>([&](Key k, const InstanceRec& o) {
        if (refused || ((o.categories >> req.category) & 1u) == 0) return;
        Decision d{k};
        const auto decide = [&](Verdict v, u8 index = 0) {
            d.verdict = v, d.index = index;
            out.decisions.push_back(d);
        };
        // CullRange 910-923, in the engine's order: shown, object mask, active component, pass exclusion
        if (o.state_low == 0) return decide(Verdict::NotShown);
        if ((o.flags & policy::ObjectMask) != 0) return decide(Verdict::ObjectMasked);
        if (!o.component_present || !o.component_active) return decide(Verdict::ComponentInactive);
        if ((o.flags & policy::PassOneExclude) != 0) return decide(Verdict::PassExcluded);
        // (forced = flags & 0x101000 is 0 here: see the static_assert)
        bool test = !o.component_bypass; // CullRange 925
        u8 bypass = test ? 0 : 1;
        if (test) {
            if (o.state_high == 1) { // the skinned path (CullRange 929-937)
                if (!o.skin_bounds_ready) return decide(Verdict::SkinBoundsNotReady);
                // the engine refreshes the skinned bounds here (0x01e2b500); this stage only accepts bounds a stamped producer published for this frame
                if (o.bounds_from == Provenance::Unknown || o.bounds_frame != snap.Stamp().frame) {
                    refused = Refusal{Code::SkinBoundsUnpublished, k, "skinned bounds without a producer stamp for this frame"};
                    return;
                }
                if (o.skin_force_once) {
                    out.force_once_consumed.push_back(k);
                    test = false, bypass = 3;
                }
            }
            if (test && o.instance_group) test = false, bypass = 2;
        }
        d.bypass = bypass;
        if (!Finite(o.bounds) || o.bounds.lo[0] > o.bounds.hi[0] || o.bounds.lo[1] > o.bounds.hi[1] || o.bounds.lo[2] > o.bounds.hi[2] ||
            o.bounds_from == Provenance::Unknown) {
            refused = Refusal{Code::InvalidBounds, k, "bounds missing, inverted, non-finite or without a producer"};
            return;
        }
        if (test) {
            for (u8 i = 0; i < 6; ++i) { // (the engine's order: the first plane the box is outside of decides)
                if (policy::OutsidePlane(planes[i], o.bounds)) return decide(Verdict::OutsideFrustum, i);
            }
            if (!req.occluders.empty() || !req.occluders_supplied) {
                if (!req.occluders_supplied) {
                    refused = Refusal{Code::OccluderInputMissing, k, "the view's occluder volumes were not supplied"};
                    return;
                }
                if (!Finite(o.occluder_w)) {
                    refused = Refusal{Code::OccluderInputMissing, k, "the object's occluder plane weight was not supplied"};
                    return;
                }
                for (std::size_t i = 0; i < req.occluders.size(); ++i) {
                    if (policy::OccludedBy(req.occluders[i], o.bounds, o.occluder_w)) return decide(Verdict::Occluded, static_cast<u8>(i));
                }
            }
        }
        d.d2 = policy::CentreDistanceSquared(o.bounds, light->eye);
        if (!Finite(d.d2)) {
            refused = Refusal{Code::InvalidBounds, k, "non-finite distance"};
            return;
        }
        chosen.emplace_back(d.d2, k);
        decide(Verdict::Selected);
    });
    if (refused) return *refused;
    // The owned order: nearest first by the exact squared distance (monotonic with the distance), then by registry key. Strict and total, so
    // a standard sort is valid; equal distances are counted, not refused (depth-only opaque casters give the same depth in any order).
    std::sort(chosen.begin(), chosen.end(), [](const auto& a, const auto& b) { return a.first != b.first ? a.first < b.first : a.second < b.second; });
    for (std::size_t i = 0; i < chosen.size(); ++i) {
        out.casters.push_back(chosen[i].second);
        out.d2.push_back(chosen[i].first);
        out.exact_ties += i > 0 && chosen[i].first == chosen[i - 1].first ? 1 : 0;
    }
    return out;
}
} // namespace shadow
