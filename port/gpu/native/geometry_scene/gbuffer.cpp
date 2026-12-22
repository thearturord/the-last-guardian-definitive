// SPDX-License-Identifier: GPL-2.0-or-later
#include "geometry_scene/gbuffer.h"
#include "render_core/cheap.h"
#include <algorithm>
#include <map>

namespace geometry {
const char* VerdictName(Verdict v) {
    static constexpr const char* n[] = {"selected", "not_shown", "masked", "inactive", "excluded", "skin_not_ready", "outside_frustum", "occluded"};
    return v < Verdict::Count ? n[static_cast<u8>(v)] : "?";
}
std::optional<Eye> Eye::Of(const Camera& camera) {
    Eye e;
    e.camera_ = &camera;
    if (!Finite(camera.cull_eye) || !Finite(camera.cull_clip) || !cull::Frustum(camera.cull_clip, e.planes_)) return std::nullopt;
    return e;
}
Verdict Eye::Judge(const InstanceRec& o, const char*& why) const {
    if (o.state_low == 0) return Verdict::NotShown;
    if ((o.flags & 0x101) != 0) return Verdict::Masked;
    if (!o.component_present || !o.component_active) return Verdict::Inactive;
    if ((o.flags & 0x400) != 0) return Verdict::Excluded; // (kept out of the camera's views)
    if (!o.component_bypass && o.state_high == 1 && !o.skin_bounds_ready) return Verdict::SkinNotReady;
    const bool tested = !o.component_bypass && !(o.state_high == 1 && o.skin_force_once) && (o.flags & 0x101000) == 0 && !o.instance_group;
    if (!tested) return Verdict::Selected;
    if (!Finite(o.bounds)) return why = "bounds", Verdict::Count;
    if (cull::OutsideAny(planes_, o.bounds)) return Verdict::OutsideFrustum;
    if (!camera_->occluders.empty() && !Finite(o.occluder_w)) return why = "occluder weight", Verdict::Count;
    for (const OccluderVolume& x : camera_->occluders) if (cull::OccludedBy(x, o.bounds, o.occluder_w)) return Verdict::Occluded;
    return Verdict::Selected;
}
Result<Selection> Select(const SceneFrame& frame, const Camera& camera, u32 category) {
    const auto eye = Eye::Of(camera);
    if (!eye) return Refusal{code::NoCamera, {}, "no usable view"};
    Selection out;
    std::optional<Refusal> bad;
    frame.ForEach<BodyRec>([&](Key k, const BodyRec& b) {
        if (bad || (b.placed.categories >> category & 1u) == 0) return;
        const char* why = nullptr;
        const Verdict v = eye->Judge(b.placed, why);
        if (v == Verdict::Count) { bad = Refusal{Code::InvalidRecord, k, why}; return; }
        ++out.verdicts[static_cast<u8>(v)];
        if (v == Verdict::Selected) out.bodies.push_back({k, cull::CentreDistanceSquared(b.placed.bounds, camera.cull_eye), b.rank});
    });
    if (bad) return *bad;
    std::sort(out.bodies.begin(), out.bodies.end(), [](const Seen& a, const Seen& b) { return a.distance2 != b.distance2 ? a.distance2 < b.distance2 : a.rank != b.rank ? a.rank < b.rank : a.body < b.body; });
    return out;
}

Layer LayerOf(const SurfaceRec& s) {
    if ((s.flags & 0x200) != 0) return Layer::Never;
    switch (s.code) {
    case 1: return Layer::Elsewhere;
    case 2: return s.sub != 0 ? Layer::Elsewhere : Layer::Early;
    case 3: return Layer::Elsewhere;
    case 4: return Layer::SecondSet;
    default: return Layer::Solid;
    }
}

namespace {
/// One pass under construction: each block of constants once, whoever asks
class Builder {
public:
    explicit Builder(const Camera& camera, Pass& pass) : camera_(camera), pass_(pass) {}
    std::optional<Refusal> Draw(Key body_key, const BodyRec& body, const ModelRec& model, u32 section, const SurfaceRec& surface, const ClusterRec* cluster, u32 number, const ProgramRec& program, RasterState raster) {
        Packet p{.instance = body_key, .section = section, .program = number, .raster = raster};
        const ModelSection& s = model.sections[section];
        p.buffers_at = static_cast<u32>(pass_.buffers.size()), p.images_at = static_cast<u32>(pass_.images.size()), p.samplers_at = static_cast<u32>(pass_.samplers.size());
        for (const bool pixel : {false, true}) {
            if (pixel && !program.has_pixel) break;
            const StageInputs& in = pixel ? program.pixel : program.vertex;
            for (const BufferSlot& b : in.buffers) {
                auto x = b.kind == BufferKind::Unused ? std::optional<Bound>{Bound{}} : b.kind == BufferKind::Constants ? Constants(b.slot, body_key, body, s.surface, surface, cluster) : Stream(b.slot, pixel, body, model, cluster);
                if (!x) return Refusal{code::MissingInput, body_key, std::string{b.kind == BufferKind::Constants ? "b" : "t"} + std::to_string(b.slot) + (pixel ? " of the pixel program" : " of the vertex program")};
                pass_.buffers.push_back(*x);
            }
            for (const u32 slot : in.images) {
                const Key k = Image(slot, pixel, surface);
                if (!k.valid()) return Refusal{code::MissingInput, body_key, "texture " + std::to_string(slot) + (pixel ? " of the pixel program" : " of the vertex program")};
                pass_.images.push_back(k);
            }
            for (const u32 slot : in.samplers) pass_.samplers.push_back(slot);
        }
        p.buffer_count = static_cast<u32>(pass_.buffers.size()) - p.buffers_at, p.image_count = static_cast<u32>(pass_.images.size()) - p.images_at, p.sampler_count = static_cast<u32>(pass_.samplers.size()) - p.samplers_at;
        p.indices = model.indices;
        if (cluster != nullptr) p.args = cluster->args, p.args_offset = section * cluster->args_step;
        else p.first_index = s.first, p.index_count = s.count;
        pass_.packets.push_back(p);
        return std::nullopt;
    }

private:
    template <class T>
    Bound Block(const T& value) { return Bytes({reinterpret_cast<const u8*>(&value), sizeof value}); }
    Bound Bytes(std::span<const u8> bytes) { return {Bound::From::Block, {}, pass_.Add(bytes)}; }
    /// `make` once per name
    template <class Map, class K, class Make>
    static Bound Once(Map& made, const K& name, Make&& make) {
        const auto it = made.find(name);
        return it != made.end() ? it->second : made.emplace(name, make()).first->second;
    }
    std::optional<Bound> Constants(u32 slot, Key body_key, const BodyRec& body, Key surface_key, const SurfaceRec& surface, const ClusterRec* cluster) {
        const auto published = [&](std::map<Key, Bound>& made, Key name, const Published& bytes) { return bytes.empty() ? std::optional<Bound>{} : Once(made, name, [&] { return Bytes(bytes); }); };
        switch (slot) {
        case 0: return Once(blocks_[0], Key{}, [&] { return Block(*MakeViewBlock(camera_)); });
        case 1: return Once(blocks_[1], body_key, [&] { return Block(MakeBodyBlock(camera_, body)); });
        case 2: return published(blocks_[2], surface_key, surface.constants);
        case 3: return published(blocks_[3], surface_key, surface.second);
        case 8: return cluster != nullptr ? published(blocks_[4], body.placed.group, cluster->parameters) : std::nullopt;
        case 12: return surface.has_set ? std::optional{Once(blocks_[5], surface_key, [&] { return Block(surface.parameters); })} : std::nullopt;
        default: return std::nullopt;
        }
    }
    static std::optional<Bound> Stream(u32 slot, bool pixel, const BodyRec& body, const ModelRec& model, const ClusterRec* cluster) {
        const auto there = [](const Key& k) { return k.valid() ? std::optional<Bound>{Bound{Bound::From::Resource, k, 0}} : std::nullopt; };
        if (pixel) return std::nullopt;
        if (slot == 0) return there(model.vertices);
        if (slot == 1 || slot == 2) return there(model.streams[slot - 1]);
        if (slot >= 40 && slot < 40 + ModelRec::Streams) return there(model.streams[slot - 40]);
        if (slot == 88) return there(body.previous_pose); // (above a cluster's views: no cluster is skinned)
        if (cluster != nullptr && slot >= 80) {
            const u32 i = slot - 80;
            return there(i == 0 ? cluster->kept : i == 1 ? cluster->records : i == 2 ? cluster->previous_records : i - 3 < cluster->views.size() ? cluster->views[i - 3] : Key{});
        }
        return std::nullopt;
    }
    static Key Image(u32 slot, bool pixel, const SurfaceRec& s) {
        const auto of = [](const auto& all, u32 i) { return i < all.size() ? all[i] : Key{}; };
        if (!pixel) return slot >= 32 && slot < 40 ? ((s.set_stages & 2) != 0 ? s.set[slot - 32] : Key{}) : slot >= 66 ? of(s.vertex_textures, slot - 66) : Key{};
        if (slot < 9) return s.textures[slot];
        if (slot >= 10 && slot < 19) return s.more[slot - 10];
        if (slot >= 24 && slot < 32) return (s.set_stages & 1) != 0 ? s.set[slot - 24] : Key{};
        return slot >= 55 ? of(s.extra, slot - 55) : Key{};
    }
    const Camera& camera_;
    Pass& pass_;
    std::array<std::map<Key, Bound>, 6> blocks_;
};
} // namespace

Result<Pass> ForwardDepth(const SceneFrame& frame, const Camera& camera, const Selection& selection,
                          std::span<const ProgramRec> programs, const Targets& targets) {
    if (!MakeViewBlock(camera)) return Refusal{code::NoCamera, {}, "unsupported depth camera"};
    struct Section { Key key; u32 index, priority; };
    std::vector<Section> sections;
    for (const Seen& seen : selection.bodies) {
        const auto* body = frame.Get<BodyRec>(seen.body);
        if (!body) return Refusal{code::MissingInput, seen.body, "missing body"};
        if (body->placed.flags & 0x101020) continue;
        const auto* m = frame.Get<ModelRec>(body->placed.mesh);
        if (!m) return Refusal{code::MissingModel, seen.body, "missing model"};
        std::optional<u32> first;
        for (u32 i=0; i<m->sections.size(); ++i) {
            const auto& s=m->sections[i];
            const auto* surface=frame.Get<SurfaceRec>(s.surface);
            if (!surface) return Refusal{code::MissingInput, seen.body, "missing material"};
            if (surface->code!=2 || !surface->sub || (surface->flags & 0x200)) continue;
            if (body->special || body->placed.instance_group || body->placed.detail_lists ||
                body->placed.material_override || (surface->flags & 0x800))
                return Refusal{Code::UnprovenFeature, seen.body, "unsupported sorted surface"};
            if (!first) first=surface->sort_key;
            sections.push_back({seen.body,i,*first});
        }
    }
    // Insert-before-equal in BuildBatches. The first eligible material sets
    // the key for all of a body's sections. Compare as unsigned.
    std::reverse(sections.begin(),sections.end());
    std::stable_sort(sections.begin(),sections.end(),[](auto a,auto b){return a.priority<b.priority;});
    Pass p;
    p.stamp=frame.Stamp(); p.depth=targets.depth; p.width=targets.width; p.height=targets.height;
    Builder builder(camera,p);
    for (auto [key,i,priority]:sections) {
        const auto& body=*frame.Get<BodyRec>(key);
        const auto& model=*frame.Get<ModelRec>(body.placed.mesh);
        const auto& section=model.sections[i];
        const auto& surface=*frame.Get<SurfaceRec>(section.surface);
        const u32 n=section.depth;
        if (n>=programs.size() || programs[n].instanced)
            return Refusal{code::NoProgramYet,key,"sorted depth shader"};
        const auto c=(surface.flags & 0x2e) ? Cull::None : Cull::Back;
        if (auto bad=builder.Draw(key,body,model,i,surface,nullptr,n,programs[n],{c,0x20,0x20})) return *bad;
    }
    return p;
}

Result<Passes> Plan(const SceneFrame& frame, const Camera& camera, const Selection& selection, std::span<const ProgramRec> programs, const Targets& targets) {
    if (!MakeViewBlock(camera)) return Refusal{code::NoCamera, {}, "a camera of a kind whose constants are not known"};
    Passes out;
    for (Pass* p : {&out.depth, &out.colour}) p->stamp = frame.Stamp(), p->depth = targets.depth, p->width = targets.width, p->height = targets.height;
    out.colour.colour = targets.colour;
    // the depth pass: surfaces whose colour comes later, so that nothing behind them is shaded there, then the clusters, whose many small triangles would shade each texel often
    Builder early{camera, out.depth}, colour{camera, out.colour};
    struct Late { const Seen* seen; u32 section; };
    std::vector<Late> cluster_sections; // (with cheap bit 13 every solid section)
    const bool depth_first = render::cheap::On(8192);
    for (const Seen& seen : selection.bodies) {
        const BodyRec& b = *frame.Get<BodyRec>(seen.body);
        if ((b.placed.flags & 0x101020) != 0) { ++out.elsewhere; continue; } // (drawn by passes of their own)
        if (b.placed.detail_lists) return Refusal{Code::UnprovenFeature, seen.body, "detail lists"};
        const ModelRec* m = frame.Get<ModelRec>(b.placed.mesh);
        if (m == nullptr) return Refusal{code::MissingModel, seen.body, "no model"};
        const ClusterRec* cluster = b.placed.instance_group ? frame.Get<ClusterRec>(b.placed.group) : nullptr;
        if (b.placed.instance_group && cluster == nullptr) return Refusal{code::MissingModel, seen.body, "a group without its instances"};
        for (u32 i = 0; i < m->sections.size(); ++i) {
            const ModelSection& s = m->sections[i];
            const SurfaceRec* surface = frame.Get<SurfaceRec>(s.surface);
            if (surface == nullptr) return Refusal{code::MissingInput, seen.body, "a section without a surface"};
            const Layer layer = LayerOf(*surface);
            if (layer == Layer::Never) continue;
            if (layer == Layer::Elsewhere) { ++out.elsewhere; continue; }
            if (layer == Layer::SecondSet) return Refusal{code::SecondSet, seen.body, "a surface of the six-target lists"};
            if (b.special) return Refusal{code::SpecialEntry, seen.body, "primitives from a special entry"};
            if (layer == Layer::Solid && b.placed.material_override) { ++out.elsewhere; continue; } // (its override's pass draws it)
            if (!m->vertices.valid() || !m->indices.valid()) return Refusal{code::MissingModel, seen.body, "render data not made yet"};
            if (cluster != nullptr && cluster->instances == 0) { ++out.empty_clusters; continue; }
            const bool two_sided = (surface->flags & 0x26) != 0;
            const auto draw = [&](Builder& to, u32 number, RasterState r) -> std::optional<Refusal> {
                if (number >= programs.size()) return Refusal{code::NoProgramYet, seen.body, "section " + std::to_string(i)};
                return to.Draw(seen.body, b, *m, i, *surface, cluster, number, programs[number], r);
            };
            const Cull c = two_sided ? Cull::None : Cull::Back;
            if (layer == Layer::Early) {
                if (auto bad = draw(early, s.depth, {c, 0x20, 0x20})) return *bad;
                continue;
            }
            if (cluster != nullptr || (depth_first && s.depth < programs.size())) cluster_sections.push_back({&seen, i});
            if (auto bad = draw(colour, s.colour, {c, static_cast<u8>(b.marked ? 0x60 : 0x20), 0xff})) return *bad;
        }
    }
    for (const Late& l : cluster_sections) {
        const BodyRec& b = *frame.Get<BodyRec>(l.seen->body);
        const ModelRec& m = *frame.Get<ModelRec>(b.placed.mesh);
        const ModelSection& s = m.sections[l.section];
        const SurfaceRec& surface = *frame.Get<SurfaceRec>(s.surface);
        if (s.depth >= programs.size()) return Refusal{code::NoProgramYet, l.seen->body, "section " + std::to_string(l.section)};
        if (auto bad = early.Draw(l.seen->body, b, m, l.section, surface, b.placed.instance_group ? frame.Get<ClusterRec>(b.placed.group) : nullptr, s.depth, programs[s.depth], {(surface.flags & 0x26) != 0 ? Cull::None : Cull::Back, 0x20, 0xff})) return *bad;
    }
    return out;
}
} // namespace geometry
