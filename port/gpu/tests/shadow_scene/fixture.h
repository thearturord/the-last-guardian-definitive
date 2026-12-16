// SPDX-License-Identifier: GPL-2.0-or-later
// Synthetic fixtures for the shadow scene tests. Hand-made data only: no capture, no engine object, no frozen output dump.
#pragma once
#include <cstdio>
#include <string>
#include "shadow_scene/visibility.h"

namespace shadow::test {
inline int g_checks = 0, g_failed = 0;
#define CHECK(cond)                                                                                                                     \
    do {                                                                                                                                \
        ++::shadow::test::g_checks;                                                                                                     \
        if (!(cond)) {                                                                                                                  \
            ++::shadow::test::g_failed;                                                                                                 \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                                 \
        }                                                                                                                               \
    } while (0)

template <typename T>
const T& Ok(const Result<T>& r) {
    if (!ok(r)) {
        std::printf("unexpected refusal %s: %s\n", CodeName(std::get<Refusal>(r).code), std::get<Refusal>(r).detail.c_str());
        std::abort();
    }
    return std::get<T>(r);
}
template <typename T>
Code CodeOf(const Result<T>& r) {
    return ok(r) ? Code::Count : std::get<Refusal>(r).code;
}

/// An orthographic light whose frustum is the box [-5, 5]^3
inline LightRec CubeLight(Vec3 eye = {0, 0, 0}) {
    LightRec l;
    l.eye = eye;
    // clip = (x, y, (z + 5) / 2, 5): every plane normalizes exactly to a unit axis at distance 5 (near -z, far +z, left -x, right +x, top +y, bottom -y)
    l.clip_from_world = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0.5f, 0, 0, 0, 2.5f, 5};
    l.provenance = Provenance::Fixture;
    return l;
}

struct World {
    SceneStore store{1};
    Key ib, vb, opaque, mesh, light;
    u64 frame{0};
    World() {
        ib = Ok(store.Create(ResourceRec{4096, Provenance::Asset}));
        vb = Ok(store.Create(ResourceRec{65536, Provenance::Asset}));
        opaque = Ok(store.Create(MaterialRec{AlphaMode::Opaque, {}, 0, 0, 0, Provenance::Asset}));
        MeshRec m;
        m.render_data = true, m.index_buffer = ib, m.vertex_buffer = vb, m.vertex_stride = 12, m.position = PositionFormat::Float3;
        m.sections = {{Topology::TriangleList, 0, 36, 0, opaque}};
        m.provenance = Provenance::Asset;
        mesh = Ok(store.Create(m));
        light = Ok(store.Create(CubeLight()));
    }
    static InstanceRec Object(Key mesh, float x, u32 flags = 0) {
        InstanceRec o;
        o.mesh = mesh;
        o.world = {1, 0, 0, x + 0.5f, 0, 1, 0, 0.5f, 0, 0, 1, 0.5f};
        o.bounds = {{x, 0, 0}, {x + 1, 1, 1}};
        o.bounds_from = Provenance::Fixture;
        o.occluder_w = 1.f;
        o.categories = 1, o.state_low = 1, o.flags = flags;
        o.component_present = o.component_active = true;
        o.provenance = Provenance::Fixture;
        return o;
    }
    Key Add(float x, u32 flags = 0) {
        return Ok(store.Create(Object(mesh, x, flags)));
    }
    Snapshot Seal() {
        ++frame;
        return Ok(store.Seal({1, frame, 100 + frame}));
    }
    ViewRequest View() const {
        ViewRequest r;
        r.light = light, r.scheduled = true, r.occluders_supplied = true;
        return r;
    }
};
} // namespace shadow::test
