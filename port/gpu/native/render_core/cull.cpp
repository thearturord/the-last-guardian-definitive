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
namespace {
Mat44 Widened(Mat44 m, float widen) {
    for (std::size_t r = 0; r < 4; ++r) m[4 * r] /= widen, m[4 * r + 1] /= widen;
    return m;
}
float At(const Plane& p, const Vec3& x) { return p.n[0] * x[0] + p.n[1] * x[1] + p.n[2] * x[2] + p.d; }
} // namespace
std::vector<Plane> CasterHull(const Mat44& viewer, const Vec3& light, float widen) {
    std::array<Plane, 6> f;
    if (!Frustum(Widened(viewer, widen), f)) return {};
    std::vector<Plane> out;
    for (const Plane& p : f) if (At(p, light) <= 0) out.push_back(p);
    // a plane the light is behind and one it is before: their positive combination through the light has both the frustum and the light on its inner side
    for (const Plane& in : f) {
        const float a = At(in, light);
        if (a > 0) continue;
        for (const Plane& off : f) {
            const float b = At(off, light);
            if (b <= 0) continue;
            Plane q{{b * in.n[0] - a * off.n[0], b * in.n[1] - a * off.n[1], b * in.n[2] - a * off.n[2]}, b * in.d - a * off.d};
            const float len = std::sqrt(q.n[0] * q.n[0] + q.n[1] * q.n[1] + q.n[2] * q.n[2]);
            if (!Finite(len) || !Finite(q.d) || len < 1e-6f * b) continue;
            q.n = {q.n[0] / len, q.n[1] / len, q.n[2] / len}, q.d /= len;
            out.push_back(q);
        }
    }
    return out;
}
float SeenPart(const Mat44& viewer, const Mat44& light_clip, const Vec3& light, float widen) {
    std::array<Plane, 6> f; // near, far, left, right, top, bottom
    if (!Frustum(Widened(viewer, widen), f) || std::all_of(f.begin(), f.end(), [&](const Plane& p) { return At(p, light) <= 0; })) return 1;
    using V4 = std::array<double, 4>;
    std::array<V4, 8> corner;
    for (std::size_t i = 0; i < 8; ++i) {
        const Plane &a = f[i & 1], &b = f[2 + (i >> 1 & 1)], &c = f[4 + (i >> 2 & 1)];
        const auto cross = [](const Vec3& x, const Vec3& y) { return std::array<double, 3>{double(x[1]) * y[2] - double(x[2]) * y[1], double(x[2]) * y[0] - double(x[0]) * y[2], double(x[0]) * y[1] - double(x[1]) * y[0]}; };
        const auto bc = cross(b.n, c.n), ca = cross(c.n, a.n), ab = cross(a.n, b.n);
        const double det = a.n[0] * bc[0] + a.n[1] * bc[1] + a.n[2] * bc[2];
        if (std::fabs(det) < 1e-12) return 1;
        std::array<double, 3> p;
        for (std::size_t k = 0; k < 3; ++k) p[k] = -(a.d * bc[k] + b.d * ca[k] + c.d * ab[k]) / det;
        for (std::size_t k = 0; k < 4; ++k) corner[i][k] = p[0] * light_clip[k] + p[1] * light_clip[4 + k] + p[2] * light_clip[8 + k] + light_clip[12 + k];
    }
    constexpr std::array<std::array<int, 4>, 6> Faces{{{0, 2, 6, 4}, {1, 3, 7, 5}, {0, 1, 5, 4}, {2, 3, 7, 6}, {0, 1, 3, 2}, {4, 5, 7, 6}}};
    double lo[2]{1, 1}, hi[2]{-1, -1};
    for (const auto& face : Faces) {
        std::vector<V4> poly;
        for (const int i : face) poly.push_back(corner[static_cast<std::size_t>(i)]);
        for (int side = 0; side < 5 && !poly.empty(); ++side) { // w > 0, then x and y within the map
            const auto inside = [&](const V4& v) { return side == 0 ? v[3] - 1e-4 : side == 1 ? v[3] - v[0] : side == 2 ? v[3] + v[0] : side == 3 ? v[3] - v[1] : v[3] + v[1]; };
            std::vector<V4> cut;
            for (std::size_t i = 0; i < poly.size(); ++i) {
                const V4 &a = poly[i], &b = poly[(i + 1) % poly.size()];
                const double x = inside(a), y = inside(b);
                if (x >= 0) cut.push_back(a);
                if ((x >= 0) != (y >= 0)) {
                    V4 m;
                    for (std::size_t k = 0; k < 4; ++k) m[k] = a[k] + (b[k] - a[k]) * (x / (x - y));
                    cut.push_back(m);
                }
            }
            poly = std::move(cut);
        }
        for (const V4& v : poly) for (int k = 0; k < 2; ++k) lo[k] = std::min(lo[k], v[static_cast<std::size_t>(k)] / v[3]), hi[k] = std::max(hi[k], v[static_cast<std::size_t>(k)] / v[3]);
    }
    if (lo[0] >= hi[0] || lo[1] >= hi[1]) return 0;
    return static_cast<float>(std::min(1.0, (hi[0] - lo[0]) * (hi[1] - lo[1]) / 4));
}
} // namespace render::cull
