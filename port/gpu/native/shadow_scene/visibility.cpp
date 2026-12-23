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
        if (req.near[3] > 0) {
            float d2 = 0;
            for (std::size_t i = 0; i < 3; ++i) {
                const float away = std::max({o.bounds.lo[i] - req.near[i], req.near[i] - o.bounds.hi[i], 0.0f});
                d2 += away * away;
            }
            if (d2 > req.near[3] * req.near[3]) return decide(Verdict::OutsideFrustum, 6);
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
