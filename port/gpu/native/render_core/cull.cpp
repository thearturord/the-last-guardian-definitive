// SPDX-License-Identifier: GPL-2.0-or-later
// Build with -ffp-contract=off: every expression keeps the engine's operation order (no fused multiply-add).
#include "render_core/cull.h"
#include <algorithm>

namespace render::cull {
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
} // namespace render::cull
