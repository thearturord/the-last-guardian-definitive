// SPDX-License-Identifier: GPL-2.0-or-later
// runs: which draws of the geometry passes may be cut to what the camera sees (render_core/triangle_runs.h), and with which matrix
#pragma once
#include "geometry_live/plan.h"
#include "render_core/triangle_runs.h"

namespace geometry::live {
using VisiblePair = std::array<render::runs::Visible, 2>;
/// Still bodies only: no pose, no instance group, no special entry, no surface whose vertex program is given textures or vectors of its own (it may move vertices)
inline void CullRuns(const Scene& scene, const Camera& camera, const Pair& passes, render::runs::Cache& cache, VisiblePair& out, const float* boy = nullptr, float radius = 0) {
    const auto at = [&](const Key& k) -> render::runs::Bytes {
        const auto b = scene.buffers.find(k);
        return b != scene.buffers.end() ? render::runs::Bytes{b->second.address, b->second.bytes} : render::runs::Bytes{};
    };
    Key last{};
    std::array<float, 16> clip{};
    for (u32 n = 0; n < 2; ++n) {
        out[n] = {};
        if (passes[n].schedule == nullptr) continue;
        for (const Packet& p : passes[n].schedule->pass.packets) {
            const auto* body = scene.frame.Get<BodyRec>(p.instance);
            const auto* model = body != nullptr ? scene.frame.Get<ModelRec>(body->placed.mesh) : nullptr;
            const auto* surface = model != nullptr && p.section < model->sections.size() ? scene.frame.Get<SurfaceRec>(model->sections[p.section].surface) : nullptr;
            const bool still = surface != nullptr && !p.args.valid() && !body->special && body->placed.state_high != 1 && !body->previous_pose.valid() && !body->placed.instance_group &&
                               surface->vertex_textures.empty() && (surface->set_stages & 2) == 0;
            render::runs::Mesh mesh;
            if (still) {
                mesh = {.indices = at(p.indices), .vertices = at(model->vertices), .first = p.first_index, .count = p.index_count, .base = body->placement};
                if (model->streams[0].valid()) mesh.rows = at(model->streams[0]), mesh.ids = at(model->streams[1]);
                if (!(p.instance == last)) {
                    last = p.instance;
                    for (u32 i = 0; i < 4; ++i) for (u32 j = 0; j < 4; ++j) {
                        float v = 0;
                        for (u32 k = 0; k < 4; ++k) v += body->world[i * 4 + k] * camera.clip[k * 4 + j];
                        clip[i * 4 + j] = v;
                    }
                }
            }
            render::runs::Cache::Near near{.world = still ? body->world.data() : nullptr, .radius = radius};
            if (boy != nullptr) near.place[0] = boy[0], near.place[1] = boy[1], near.place[2] = boy[2];
            const bool known = still && mesh.indices.address != 0 && mesh.vertices.address != 0 && (!model->streams[0].valid() || (mesh.rows.address != 0 && mesh.ids.address != 0));
            cache.Add(out[n], known ? &mesh : nullptr, p.first_index, p.index_count, clip, known && boy != nullptr ? &near : nullptr);
        }
    }
}
} // namespace geometry::live
