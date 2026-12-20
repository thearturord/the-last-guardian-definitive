// SPDX-License-Identifier: GPL-2.0-or-later
#include "geometry_live/plan.h"
#include "geometry_live/leading_scene.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace geometry::live {
namespace {
struct Collect final : CommandSink {
    std::vector<Command>& to;
    explicit Collect(std::vector<Command>& t) : to(t) {}
    bool Submit(std::vector<Command>&& unit) override { return to = std::move(unit), true; }
};
std::string Text(const Refusal& r) { return std::string{CodeName(r.code)} + ": " + r.detail; }
std::string Finish(Pass&& pass, const ResourceTable& table, u32 node, Drawn& out) {
    if (pass.packets.empty()) return {};
    auto c = Compile(std::move(pass), table, node, {}, 1u << 20);
    if (!ok(c)) return Text(std::get<Refusal>(c));
    out.schedule = std::move(std::get<Schedule>(c));
    Unit unit{out.schedule};
    for (u32 i = 0; i < out.schedule->spans.size(); ++i) {
        auto span = RecordSpan(out.schedule, i);
        if (!ok(span)) return Text(std::get<Refusal>(span));
        if (const auto bad = unit.Deliver(std::move(std::get<Chunk>(span)))) return Text(*bad);
    }
    Collect sink{out.commands};
    if (const auto bad = unit.Commit(sink, {out.schedule->pass.stamp.load, out.schedule->pass.depth})) return Text(*bad);
    return {};
}
std::string Finish(Passes&& p, const ResourceTable& table, Pair& out) {
    std::string why = Finish(std::move(p.depth), table, 1, out[0]);
    return why.empty() ? Finish(std::move(p.colour), table, 2, out[1]) : why;
}
void Wrong(Passes& p, u32 faults) { // (the draws of every eighth body: a single one may lie behind others, and then nothing would show; by body, so that it is the same in any order)
    const auto chosen = [](const Packet& x) { return x.instance.index % 8 == 4; };
    if ((faults & fault::Draws) != 0) std::erase_if(p.colour.packets, chosen);
    if ((faults & fault::Stencil) != 0) for (Packet& x : p.colour.packets) if (chosen(x)) x.raster.stencil_reference ^= 0x40;
}
std::vector<Planned::Material> MaterialsOf(const Pair& pair, const Scene& scene, const Shelf& shelf) {
    std::vector<Planned::Material> all;
    for (u32 n = 0; n < pair.size(); ++n) {
        if (pair[n].schedule == nullptr) continue;
        const Pass& pass = pair[n].schedule->pass;
        std::vector<bool> had(pass.blocks.size());
        for (const Packet& x : pass.packets) {
            const ProgramRec& r = shelf.records[x.program];
            const BodyRec& body = *scene.frame.Get<BodyRec>(x.instance);
            const Key surface = scene.frame.Get<ModelRec>(body.placed.mesh)->sections[x.section].surface;
            u32 at = x.buffers_at;
            for (const StageInputs* in : {&r.vertex, &r.pixel}) {
                if (in == &r.pixel && !r.has_pixel) break;
                for (const BufferSlot& b : in->buffers) {
                    const Bound& bound = pass.buffers[at++];
                    if (b.kind != BufferKind::Constants || (b.slot != 2 && b.slot != 3) || bound.from != Bound::From::Block || had[bound.block]) continue;
                    had[bound.block] = true, all.push_back({n, bound.block, scene.surfaces.at(surface), b.slot == 3});
                }
            }
        }
    }
    return all;
}
} // namespace
static void NameInputs(const Scene& scene, Planned& out) {
    for (const bool images : {false, true}) for (const Drawn& d : out.ours) {
        if (d.schedule == nullptr) continue;
        for (const Use& u : d.schedule->uses) {
            const bool image = u.stage == Stage::Pixel;
            if (u.write || u.stage == Stage::DepthTarget || u.stage == Stage::ColorTarget || image != images || out.used.Place(u.resource) != ~0u) continue;
            if (out.used.at.size() <= u.resource.index) out.used.at.resize(u.resource.index + 1, 0);
            if (image) out.used.images.emplace_back(u.resource, scene.textures.at(u.resource));
            else out.used.buffers.emplace_back(u.resource, scene.buffers.at(u.resource));
            out.used.at[u.resource.index] = static_cast<u32>(out.used.buffers.size() + out.used.images.size());
        }
    }
    for (const Drawn& d : out.ours) if (d.schedule != nullptr) for (const Use& u : d.schedule->uses) if (u.stage == Stage::Vertex) out.streams.insert(u.resource);
}
Catalogue Shelf::Numbers() const {
    return {[this](const ProgramName& p, bool instanced, bool coloured) { const auto it = numbers.find({p, instanced, coloured}); return it != numbers.end() ? it->second : NoProgram; }, edition};
}
std::string MakePlan(const Facts& f, Mirror& mirror, const Shelf& shelf, u32 width, u32 height, const std::vector<u64>* engine_order, u32 faults, Planned& out, PlanTimes* times, bool forward) {
    auto since = std::chrono::steady_clock::now();
    const auto spent = [&](std::atomic<u64> PlanTimes::* part) {
        const auto now = std::chrono::steady_clock::now();
        if (times != nullptr) (times->*part).fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - since).count()), std::memory_order_relaxed);
        since = now;
    };
    if (const auto bad = mirror.Sync(f, shelf.Numbers(), width, height)) return Text(*bad);
    spent(&PlanTimes::sync);
    const Scene& scene = mirror.Get();
    Camera camera = f.camera;
    if ((faults & fault::PreviousCamera) != 0) camera.previous_clip[12] += 0.01f;
    if ((faults & fault::Eye) != 0) camera.eye[0] += 0.001f;
    auto selected = Select(scene.frame, camera, 0);
    if (!ok(selected)) return Text(std::get<Refusal>(selected));
    Selection& selection = std::get<Selection>(selected);
    spent(&PlanTimes::select);
    auto planned = Plan(scene.frame, camera, selection, shelf.records, scene.targets);
    if (!ok(planned)) {
        const auto& bad = std::get<Refusal>(planned);
        // TLG_GBUFFER_MISSES=1 diagnoses program lookup failures against the
        // same publication. Never consult a later scene or substitute a shader.
        static const bool trace = [] { const auto* p = std::getenv("TLG_GBUFFER_MISSES"); return p && *p == '1'; }();
        if (trace && times && bad.code == code::NoProgramYet && scene.bodies.contains(bad.subject)) {
            const auto id = scene.bodies.at(bad.subject);
            Mirror fresh;
            Planned rebuilt;
            const auto reason = MakePlan(f, fresh, shelf, width, height, nullptr, 0, rebuilt, nullptr);
            const auto* body = scene.frame.Get<BodyRec>(bad.subject);
            const auto* mesh = body ? scene.frame.Get<ModelRec>(body->placed.mesh) : nullptr;
            for (const auto& b : f.bodies) if (b.object.id == id && mesh) {
                for (u32 i = 0; i < b.object.sections.size() && i < mesh->sections.size(); ++i) {
                    if (bad.detail != "section " + std::to_string(i)) continue;
                    const auto& s = b.object.sections[i];
                    const auto& m = mesh->sections[i];
                    const auto p = i < b.programs.size() ? b.programs[i] : SectionExtra{};
                    const auto* surface = scene.frame.Get<SurfaceRec>(m.surface);
                    const bool inst = b.object.group != 0;
                    const auto names = shelf.Numbers();
                    std::fprintf(stderr, "gb-miss frame=%llu body=%llx model=%llx primitive=%llx material=%llx section=%u layer=%u group=%d colour=%08x/%08x:%u/%u depth=%08x/%08x:%u/%u shelf=%llu path=%u flags=%x pose=%d set=%d sub=%u fresh=%s\n",
                        (unsigned long long)f.frame, (unsigned long long)id, (unsigned long long)b.object.model,
                        (unsigned long long)s.id, (unsigned long long)s.material, i, surface ? unsigned(LayerOf(*surface)) : ~0u, int(inst),
                        p.colour.vertex, p.colour.pixel, m.colour, names.number(p.colour, inst, true),
                        p.depth.vertex, p.depth.pixel, m.depth, names.number(p.depth, inst, false),
                        (unsigned long long)shelf.edition, b.object.path, b.object.flags, int(b.previous_pose != 0),
                        int(surface && surface->has_set), surface ? surface->sub : ~0u, reason.empty() ? "ok" : reason.c_str());
                }
            }
        }
        return Text(bad);
    }
    Passes& passes = std::get<Passes>(planned);
    Wrong(passes, faults);
    spent(&PlanTimes::plan);
    out.stamp = scene.frame.Stamp(), out.targets = scene.targets, out.edits = mirror.Last(), out.clusters = f.clusters;
    out.bodies = static_cast<u32>(f.bodies.size()), out.seen = static_cast<u32>(selection.bodies.size()), out.elsewhere = passes.elsewhere;
    for (const Pass* p : {&passes.depth, &passes.colour}) {
        out.draws += static_cast<u32>(p->packets.size());
        for (const Packet& x : p->packets) out.triangles += x.index_count / 3;
    }
    for (const auto& [id, c] : f.clusters) if (const auto* r = mirror.RingOf(id); r != nullptr) out.rings[id] = *r;
    if (const std::string why = Finish(std::move(passes), scene.table, out.ours); !why.empty()) return why;
    spent(&PlanTimes::finish);

    NameInputs(scene,out);
    // Keep shader role separate from resource identity. The other ring
    // slot is not necessarily the last completed pose.
    static const bool traceRoles = [] {
        const char* e = std::getenv("TLG_M5_INPUTS");
        return e && std::string_view(e) == "1";
    }();
    if (traceRoles) for (const Drawn& d : out.ours) if (d.schedule) {
        const Pass& pass = d.schedule->pass;
        for (const auto& packet : pass.packets) {
            u32 at = packet.buffers_at;
            for (const auto& slot : shelf.records[packet.program].vertex.buffers) {
                const auto& binding = pass.buffers[at++];
                if (slot.kind == BufferKind::Stream && slot.slot == 88 && binding.from == Bound::From::Resource)
                    out.history.insert(binding.resource);
            }
        }
    }
    if (forward) {
        auto after=ForwardDepth(scene.frame,camera,selection,shelf.records,scene.targets);
        if (!ok(after)) out.forward_refusal=Text(std::get<Refusal>(after));
        else {
            auto job=std::make_shared<Planned>();
            job->targets=scene.targets;
            job->stamp=scene.frame.Stamp();
            job->generation=mirror.Generation();
            auto& depth=std::get<Pass>(after);
            for (const Packet& x:depth.packets) {
                const auto& body=*scene.frame.Get<BodyRec>(x.instance);
                const auto& mesh=*scene.frame.Get<ModelRec>(body.placed.mesh);
                const Key surface=mesh.sections.at(x.section).surface;
                job->sections.push_back({scene.bodies.at(x.instance),scene.surfaces.at(surface),
                                         x.first_index,x.index_count,x.program,x.raster.cull});
            }
            if (!f.sorted_variants.empty()) {
                if(f.leading) {
                    auto first=std::make_shared<std::vector<forward_scene::Section>>();
                    if(forward_scene::Build(f,scene,forward_scene::Leading(scene,selection),*first)) {
                        for(auto& d:*first) {
                            const auto& more=f.surfaces.at(d.material).more;
                            for(u32 j=0;j<more.size();++j) if(more[j]) d.textures[10+j]=more[j];
                        }
                        out.leading_colour=std::move(first);
                    }
                }
                auto sorted=std::make_shared<std::vector<forward_scene::Section>>();
                if (forward_scene::Build(f,scene,depth,*sorted)) out.sorted_colour=std::move(sorted);
            }
            job->draws=static_cast<u32>(depth.packets.size());
            out.forward_refusal=Finish(std::move(depth),scene.table,3,job->ours[0]);
            if (out.forward_refusal.empty() && job->draws) {
                NameInputs(scene,*job);
                out.forward=std::move(job);
            }
        }
    }
    spent(&PlanTimes::names);
    if (engine_order == nullptr) return {};
    out.materials[0] = MaterialsOf(out.ours, scene, shelf);
    std::unordered_map<u64, std::size_t> place;
    for (std::size_t i = 0; i < engine_order->size(); ++i) place[(*engine_order)[i]] = i;
    const auto of = [&](const Seen& x) { const auto it = place.find(scene.bodies.at(x.body)); return it != place.end() ? it->second : ~std::size_t{}; };
    const auto before = selection.bodies;
    std::stable_sort(selection.bodies.begin(), selection.bodies.end(), [&](const Seen& a, const Seen& b) { return of(a) < of(b); });
    for (std::size_t i = 0; i < before.size(); ++i) out.moved += !(before[i].body == selection.bodies[i].body), out.only_ties = out.only_ties && before[i].distance2 == selection.bodies[i].distance2;
    if (out.moved == 0) return {};
    auto again = Plan(scene.frame, camera, selection, shelf.records, scene.targets);
    if (!ok(again)) return Text(std::get<Refusal>(again));
    Wrong(std::get<Passes>(again), faults);
    if (const std::string why = Finish(std::move(std::get<Passes>(again)), scene.table, out.ties.emplace()); !why.empty()) return why;
    out.materials[1] = MaterialsOf(*out.ties, scene, shelf);
    return {};
}
std::vector<Newer> NewerMaterials(const Planned& plan, u32 which, const std::map<u64, SurfaceFact>& now) {
    std::vector<Newer> all;
    const Pair& pair = which == 0 ? plan.ours : *plan.ties;
    for (const auto& m : plan.materials[which]) {
        const auto it = now.find(m.surface);
        if (it == now.end()) continue;
        const Published& bytes = m.second ? it->second.values.second : it->second.values.constants;
        const auto own = pair[m.pass].schedule->pass.Bytes(m.block);
        if (bytes.size() == own.size() && !std::equal(own.begin(), own.end(), bytes.begin())) all.push_back({m.pass, m.block, bytes});
    }
    return all;
}
} // namespace geometry::live
