// SPDX-License-Identifier: GPL-2.0-or-later
// A software depth target for the tests: draws what the recorded commands say, nothing else.
#pragma once
#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include "fixture.h"
#include "shadow_scene/record.h"

namespace shadow::test {
// ----- a software depth target: 64 x 64, the traced state's rules (viewport, [0, w] clip on depth, nearest wins); no face culling (its winding is unproven)
struct Raster : CommandSink {
    static constexpr int N = 64;
    std::vector<float> depth = std::vector<float>(N * N, -1.f);
    const std::vector<Vec3>& vertices;
    const std::vector<u16>& indices;
    u32 draws{};
    std::vector<u32> samples; ///< per occlusion query: the samples that passed
    std::optional<u32> probe;
    // what the named resources hold (groups and cutouts)
    std::map<Key, std::vector<std::array<float, 32>>> records;
    std::map<Key, std::vector<u32>> lists;     ///< a producer's kept instances: its length is the arguments' count
    std::map<Key, std::vector<Vec3>> poses;    ///< vertex buffers other than `vertices`
    struct Range { u32 first{}, count{}; };
    std::map<std::pair<Key, u64>, Range> arguments;
    std::function<float(float, float)> alpha;  ///< the texture's alpha at a uv; a vertex's uv is its x, y
    // streams (by resource): packed ids, matrices as four rows, first-matrix weights, second uv set, cell ids, cell table
    std::map<Key, std::vector<u32>> ids;
    std::map<Key, std::vector<std::array<float, 16>>> matrices;
    std::map<Key, std::vector<float>> weights, cell_ids, cell_tables;
    std::map<Key, std::vector<std::array<float, 2>>> uv1;
    cmd::Streams streams{};
    DepthVariant variant{};
    Raster(const std::vector<Vec3>& v, const std::vector<u16>& i) : vertices(v), indices(i) {}
    bool Submit(std::vector<Command>&& unit) override {
        cmd::Constants k{};
        cmd::SetViewport vp{};
        bool less_equal = false;
        cmd::Instances group{};
        cmd::Alpha cut{};
        bool cutout = false;
        const std::vector<Vec3>* from = &vertices;
        for (const Command& c : unit) {
            if (const auto* x = std::get_if<cmd::Clear>(&c)) std::fill(depth.begin(), depth.end(), x->depth);
            if (const auto* x = std::get_if<cmd::SetViewport>(&c)) vp = *x;
            if (const auto* x = std::get_if<cmd::Pipeline>(&c)) {
                if (x->cull != CullMode::None) return false;
                less_equal = x->compare == CompareOp::LessEqual;
                cutout = IsCutout(x->variant), variant = x->variant;
            }
            if (const auto* x = std::get_if<cmd::Streams>(&c)) streams = *x;
            if (const auto* x = std::get_if<cmd::Constants>(&c)) k = *x;
            if (const auto* x = std::get_if<cmd::Probe>(&c)) probe = x->index, samples.resize(std::max<std::size_t>(samples.size(), x->index + 1));
            if (const auto* x = std::get_if<cmd::Draw>(&c)) {
                ++draws;
                for (u32 t = 0; t + 2 < x->count; t += 3) Triangle(*x, t, k.clip_from_object, vp.v, less_equal, *from, nullptr, cutout ? &cut : nullptr);
                probe.reset();
            }
            if (const auto* x = std::get_if<cmd::Vertex>(&c)) from = poses.count(x->buffer) ? &poses.at(x->buffer) : &vertices;
            if (const auto* x = std::get_if<cmd::Instances>(&c)) group = *x;
            if (const auto* x = std::get_if<cmd::Alpha>(&c)) cut = *x;
            const auto instance = [&](u32 id, const cmd::Draw& d) {
                for (u32 t = 0; t + 2 < d.count; t += 3) Triangle(d, t, k.clip_from_object, vp.v, less_equal, *from, &records.at(group.records).at(id), cutout ? &cut : nullptr);
            };
            if (const auto* x = std::get_if<cmd::DrawGroup>(&c)) {
                ++draws;
                for (u32 i = 0; i < x->instances; ++i) instance(i, {x->instance, x->section, x->first, x->count, x->base});
            }
            if (const auto* x = std::get_if<cmd::DrawIndirect>(&c)) {
                ++draws;
                const Range r = arguments.at({x->args, x->offset});
                for (const u32 id : lists.at(group.list)) instance(id, {x->instance, x->section, r.first, r.count, 0});
            }
        }
        return true;
    }
    void Triangle(const cmd::Draw& d, u32 t, const std::array<float, 16>& m, const Viewport& v, bool less_equal, const std::vector<Vec3>& from,
                  const std::array<float, 32>* record, const cmd::Alpha* cut) {
        double s[3][3];
        float uv[3][2];
        for (u32 i = 0; i < 3; ++i) {
            auto at = static_cast<std::size_t>(indices.at(d.first + t + i) + d.base);
            const std::array<float, 16>* placed = nullptr;
            if (variant == DepthVariant::PackedOpaque) {
                const u32 id = ids.at(streams.packed_ids).at(at);
                at = id & 0x3fffff, placed = &matrices.at(streams.packed_matrices).at(id >> 22);
            }
            const Vec3& local = from.at(at);
            Vec3 p = local;
            uv[i][0] = local[0], uv[i][1] = local[1];
            if (streams.uv1.valid() && cut != nullptr) uv[i][0] = uv1.at(streams.uv1).at(at)[0], uv[i][1] = uv1.at(streams.uv1).at(at)[1];
            if (placed != nullptr) { // row vector * matrix
                for (std::size_t r = 0; r < 3; ++r) p[r] = local[0] * (*placed)[r] + local[1] * (*placed)[4 + r] + local[2] * (*placed)[8 + r] + (*placed)[12 + r];
            }
            if (variant == DepthVariant::CutoutCells) {
                const float n = static_cast<float>(cut->test.cells);
                uv[i][0] = (std::floor(n * cell_tables.at(streams.cell_table).at(static_cast<std::size_t>(cell_ids.at(streams.cell_ids).at(at)))) + uv[i][0]) / n;
            }
            if (record != nullptr && variant == DepthVariant::GroupBlendCutout) {
                const auto& q = *record;
                const float w = weights.at(streams.blend_weights).at(at), u = q[27];
                const auto row = [&](std::size_t r) { return q[4 * r] * local[0] * q[31] + q[4 * r + 1] * local[1] * q[31] + q[4 * r + 2] * local[2] * q[31] + q[4 * r + 3]; };
                for (std::size_t r = 0; r < 3; ++r) p[r] = w * row(r) + (1 - w) * row(3 + r);
                uv[i][0] += std::trunc(u * 32) / 32;
            } else if (record != nullptr) { // the instance vertex rule: rows 0-2 of (x * s.x, y * s.x, z * s.y, 1), s = row 4
                const auto& q = *record;
                const float x = local[0] * q[16], y = local[1] * q[16], z = local[2] * q[17];
                for (std::size_t r = 0; r < 3; ++r) p[r] = q[4 * r] * x + q[4 * r + 1] * y + q[4 * r + 2] * z + q[4 * r + 3];
            }
            double c[4];
            for (u32 r = 0; r < 4; ++r) c[r] = double(m[4 * r]) * p[0] + double(m[4 * r + 1]) * p[1] + double(m[4 * r + 2]) * p[2] + m[4 * r + 3];
            s[i][0] = v.x + (c[0] / c[3] * 0.5 + 0.5) * v.w, s[i][1] = v.y + (0.5 - c[1] / c[3] * 0.5) * v.h, s[i][2] = c[2] / c[3];
        }
        const double area = (s[1][0] - s[0][0]) * (s[2][1] - s[0][1]) - (s[2][0] - s[0][0]) * (s[1][1] - s[0][1]);
        if (area == 0) return;
        const auto [x0, x1] = std::minmax({s[0][0], s[1][0], s[2][0]});
        const auto [y0, y1] = std::minmax({s[0][1], s[1][1], s[2][1]});
        for (int y = std::max(0, static_cast<int>(std::floor(std::clamp(y0, 0., double(N))))); y < N && y <= y1; ++y) {
            for (int x = std::max(0, static_cast<int>(std::floor(std::clamp(x0, 0., double(N))))); x < N && x <= x1; ++x) {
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
                if (cut != nullptr) { // (orthographic fixtures: the uv is linear on screen)
                    const auto& u = cut->test.uv_transform;
                    const auto mix = [&](int c) { return static_cast<float>(b[0] * uv[0][c] + b[1] * uv[1][c] + b[2] * uv[2][c]); };
                    float reference = cut->test.reference;
                    if (cut->test.dither && reference < 1) {
                        const auto fract = [](float q) { return q - std::floor(q); };
                        reference *= 0.1f + 0.9f * fract(52.9829178f * fract(0.0671105608f * static_cast<float>(px) + 0.00583714992f * static_cast<float>(py)));
                    }
                    if (alpha(mix(0) * u[0] + u[2], mix(1) * u[1] + u[3]) < std::max(reference, cut->test.floor)) continue;
                }
                if (z >= 0 && z <= 1 && (less_equal ? f <= at : f < at)) {
                    if (probe) ++samples[*probe];
                    else at = f;
                }
            }
        }
    }
};
inline const std::vector<Vec3> CubeVertices = {{-.5f, -.5f, -.5f}, {.5f, -.5f, -.5f}, {.5f, .5f, -.5f}, {-.5f, .5f, -.5f}, {-.5f, -.5f, .5f}, {.5f, -.5f, .5f}, {.5f, .5f, .5f}, {-.5f, .5f, .5f}};
inline const std::vector<u16> CubeIndices = {0, 1, 2, 0, 2, 3, 4, 6, 5, 4, 7, 6, 0, 4, 5, 0, 5, 1, 3, 2, 6, 3, 6, 7, 1, 5, 6, 1, 6, 2, 0, 3, 7, 0, 7, 4};
} // namespace shadow::test
