// SPDX-License-Identifier: GPL-2.0-or-later
// A small world of boxes, one cutout material among them, drawn by the software depth target (S8, S9).
#pragma once
#include "raster.h"

namespace shadow::test {
struct Stage8 : World {
    Key cut, texture, cut_mesh, posed_mesh;
    std::vector<Key> objects;
    Stage8() {
        texture = Ok(store.Create(ResourceRec{4096, Provenance::Asset}));
        MaterialRec m;
        m.alpha = AlphaMode::Cutout, m.alpha_texture = texture, m.provenance = Provenance::Asset, m.program = VertexProgram::SharedDepth;
        m.alpha_test.reference = 0.5f, m.alpha_test.uv_transform = {1, 1, 0, 0}, m.alpha_test.sampler = 1;
        cut = Ok(store.Create(m));
        MeshRec r;
        r.render_data = true, r.index_buffer = ib, r.vertex_buffer = vb, r.vertex_stride = 32, r.uv_offset = 24, r.position = PositionFormat::Float3, r.fetch = VertexFetch::Plain;
        r.sections = {{Topology::TriangleList, 0, 36, 0, cut}}, r.provenance = Provenance::Asset;
        cut_mesh = Ok(store.Create(r));
    }
    InstanceRec Box(Key m, Vec3 at, Vec3 size) const {
        InstanceRec o = Object(m, 0);
        o.world = {size[0], 0, 0, at[0], 0, size[1], 0, at[1], 0, 0, size[2], at[2]};
        for (std::size_t i = 0; i < 3; ++i) o.bounds.lo[i] = at[i] - size[i] / 2, o.bounds.hi[i] = at[i] + size[i] / 2;
        return o;
    }
    Pass Whole() {
        const Snapshot s = Seal();
        TargetLease t = Target(s);
        t.size = Raster::N, t.depth.raster[0].cull = CullMode::None;
        return Ok(Describe(s, Ok(Select(s, View())), t));
    }
    /// `over`: the depth the slot holds already (for a pass that keeps it)
    Raster Draw(const Pass& p, const std::vector<float>* over = nullptr) const {
        ResourceTable t{p.stamp};
        t.Set(State(ib, 10, 4096)), t.Set(State(vb, 11, 65536)), t.Set(State(atlas, 12, 2048ull * 2048 * 4, true)), t.Set(State(texture, 13, 4096, true));
        CompileOptions one;
        one.packets_per_span = 4096;
        const Schedule s = Ok(Compile(p, t, one));
        Unit u{s};
        for (u32 i = 0; i < s->spans.size(); ++i) CHECK(!u.Deliver(Ok(RecordSpan(s, i))));
        Raster r{CubeVertices, CubeIndices};
        r.alpha = [](float a, float b) { return static_cast<int>(std::floor(a * 4) + std::floor(b * 4)) % 2 == 0 ? 1.f : 0.f; };
        if (over != nullptr) r.depth = *over;
        CHECK(!u.Commit(r, Live{1, atlas}));
        return r;
    }
};
} // namespace shadow::test
