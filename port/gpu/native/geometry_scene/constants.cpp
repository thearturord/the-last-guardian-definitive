// SPDX-License-Identifier: GPL-2.0-or-later
// Build with -ffp-contract=off: the order of the operations is part of the result.
#include "geometry_scene/constants.h"
#include <cmath>
#if defined(__SSE__)
#include <xmmintrin.h>
#endif

namespace geometry {
namespace {
/// x y z w times the rows of m, in pairs: ((y r1 + x r0) + (z r2 + w r3))
Vec4 Rows(const Vec4& v, const Mat44& m) {
    Vec4 r;
    for (u32 c = 0; c < 4; ++c) r[c] = (v[1] * m[4 + c] + v[0] * m[c]) + (v[2] * m[8 + c] + v[3] * m[12 + c]);
    return r;
}
Vec4 Row(const Mat44& m, u32 r) { return {m[4 * r], m[4 * r + 1], m[4 * r + 2], m[4 * r + 3]}; }
void Put(Mat44& m, u32 r, const Vec4& v) { for (u32 c = 0; c < 4; ++c) m[4 * r + c] = v[c]; }
/// A length from the processor's quick reciprocal root and one Newton step. (An exact root moves the last bit of a few normals: compared in G3)
float Length(float squared) {
    if (squared == 0.f) return 0.f;
#if defined(__SSE__)
    const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(squared)));
    return ((r * r) * squared + -3.f) * ((r * -0.5f) * squared);
#else
    return std::sqrt(squared);
#endif
}
float OneOver(float x, float y, float z) {
    const float l = Length((y * y + x * x) + z * z);
    return 1.f / (9.999999747378752e-06f > l ? 9.999999747378752e-06f : l);
}
Vec4 With(const Vec3& v, float w) { return {v[0], v[1], v[2], w}; }
} // namespace

Mat44 Inverse(const Mat44& m) {
    const auto a = [&](u32 r, u32 c) { return static_cast<double>(m[4 * r + c]); };
    const double s0 = a(0, 0) * a(1, 1) - a(1, 0) * a(0, 1), s1 = a(0, 0) * a(1, 2) - a(1, 0) * a(0, 2), s2 = a(0, 0) * a(1, 3) - a(1, 0) * a(0, 3);
    const double s3 = a(0, 1) * a(1, 2) - a(1, 1) * a(0, 2), s4 = a(0, 1) * a(1, 3) - a(1, 1) * a(0, 3), s5 = a(0, 2) * a(1, 3) - a(1, 2) * a(0, 3);
    const double c5 = a(2, 2) * a(3, 3) - a(3, 2) * a(2, 3), c4 = a(2, 1) * a(3, 3) - a(3, 1) * a(2, 3), c3 = a(2, 1) * a(3, 2) - a(3, 1) * a(2, 2);
    const double c2 = a(2, 0) * a(3, 3) - a(3, 0) * a(2, 3), c1 = a(2, 0) * a(3, 2) - a(3, 0) * a(2, 2), c0 = a(2, 0) * a(3, 1) - a(3, 0) * a(2, 1);
    const double det = s0 * c5 - s1 * c4 + s2 * c3 + s3 * c2 - s4 * c1 + s5 * c0;
    if (!(std::fabs(det) > 1e-30)) return {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    const double d = 1.0 / det;
    const auto f = [&](double x) { return static_cast<float>(x * d); };
    return {f(a(1, 1) * c5 - a(1, 2) * c4 + a(1, 3) * c3),  f(-a(0, 1) * c5 + a(0, 2) * c4 - a(0, 3) * c3), f(a(3, 1) * s5 - a(3, 2) * s4 + a(3, 3) * s3),  f(-a(2, 1) * s5 + a(2, 2) * s4 - a(2, 3) * s3),
            f(-a(1, 0) * c5 + a(1, 2) * c2 - a(1, 3) * c1), f(a(0, 0) * c5 - a(0, 2) * c2 + a(0, 3) * c1),  f(-a(3, 0) * s5 + a(3, 2) * s2 - a(3, 3) * s1), f(a(2, 0) * s5 - a(2, 2) * s2 + a(2, 3) * s1),
            f(a(1, 0) * c4 - a(1, 1) * c2 + a(1, 3) * c0),  f(-a(0, 0) * c4 + a(0, 1) * c2 - a(0, 3) * c0), f(a(3, 0) * s4 - a(3, 1) * s2 + a(3, 3) * s0),  f(-a(2, 0) * s4 + a(2, 1) * s2 - a(2, 3) * s0),
            f(-a(1, 0) * c3 + a(1, 1) * c1 - a(1, 2) * c0), f(a(0, 0) * c3 - a(0, 1) * c1 + a(0, 2) * c0),  f(-a(3, 0) * s3 + a(3, 1) * s1 - a(3, 2) * s0), f(a(2, 0) * s3 - a(2, 1) * s1 + a(2, 2) * s0)};
}

std::optional<ViewBlock> MakeViewBlock(const Camera& c) {
    if ((c.flags & 0x70c) != 0) return std::nullopt; // (the shadow splits' and the detail views' alpha words: never met for the camera)
    ViewBlock b;
    b.clip_from_world = c.clip, b.view_from_world = c.view, b.clip_from_view = c.projection, b.previous_clip_from_world = c.previous_clip;
    b.view_from_clip = Inverse(c.projection), b.world_from_clip = Inverse(c.clip), b.world_from_previous_clip = Inverse(c.previous_clip);
    for (u32 r = 0; r < 4; ++r) Put(b.previous_from_clip, r, Rows(Row(b.world_from_clip, r), c.previous_clip));
    b.eye = c.eye, b.forward = c.forward, b.previous_eye = c.previous_eye;
    b.previous_forward = {-c.previous_back[0], -c.previous_back[1], -c.previous_back[2], c.previous_back[3]};
    if (c.has_grid) b.grid = With(c.grid_origin, c.grid_scale);
    if (c.has_sun) {
        b.sun = With(c.sun, c.has_grid ? 1.f : 0.f), b.haze = c.haze;
        b.wind = With(c.wind, 0.f), b.wind_rate = {c.wind_rate * 0.0625f, 0, 0, 0};
    }
    b.alpha = {0.1f, 0, 0, 0};
    return b;
}

BodyBlock MakeBodyBlock(const Camera& c, const BodyRec& b) {
    BodyBlock o;
    o.world = b.world, o.previous_world = b.previous_world, o.placement = b.placement, o.shade = b.shade, o.tag = b.tag;
    Mat44 turn = c.view; // (the camera's rotation alone: the body is moved to the eye first, which keeps far bodies steady)
    Put(turn, 3, {0, 0, 0, 1});
    for (u32 r = 0; r < 4; ++r) {
        Vec4 p = Row(b.world, r);
        if (r == 3) for (u32 i = 0; i < 3; ++i) p[i] = p[i] - c.eye[i];
        const Vec4 v = Rows(p, turn);
        Put(o.view, r, v), Put(o.clip, r, Rows(v, c.projection));
        if (r < 3) o.one_over_scale[r] = OneOver(b.world[4 * r], b.world[4 * r + 1], b.world[4 * r + 2]);
    }
    o.one_over_scale[3] = 1.f;
    return o;
}
} // namespace geometry
