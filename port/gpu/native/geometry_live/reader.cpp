// SPDX-License-Identifier: GPL-2.0-or-later
// Compiled in the game (memory as it is) and in the replay over a capture at the same addresses (SHADOW_READER_OFFLINE).
#include "geometry_live/reader.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include "geometry_live/colour.h"
#include "render_core/cheap.h"
#include "shadow_live/reader.h"
#ifdef SHADOW_READER_OFFLINE
#include "scene_replay/guest.h"
#else
#include "native/native_guest.h"
#endif

namespace Core::GeometryLive {
using namespace Core::NativeGuest;
using namespace geometry;
using namespace geometry::live;
namespace {
template <std::size_t N>
std::array<float, N> Floats(u64 at) {
    return R<std::array<float, N>>(at);
}
/// The view of a texture object's render data; a hole takes the engine's stand-in
u64 ViewOf(u64 resource_view) { return resource_view != 0 ? R<u64>(resource_view + 0x10) : 0; }
u64 ResourceViewOf(u64 texture) {
    const u64 data = texture != 0 && R<u32>(texture + 0x20) == 0 ? R<u64>(texture + 0x38) : 0;
    return data != 0 ? R<u64>(data + 0x48) : 0;
}
u64 StandIn(u32 which) { return ResourceViewOf(R<u64>(R<u64>(R<u64>(Global(App)) + 0x38) + which)); }
/// A constant buffer object's bytes. Empty: torn or none
Published ConstantBytes(u64 buffer, u32 most) {
    for (u32 t = 0; buffer != 0 && t < 4; ++t) {
        const auto d = R<std::array<u32, 4>>(buffer + 0x60);
        const u64 address = u64{d[0]} | u64{d[1] & 0xffu} << 32;
        const u32 bytes = std::min(R<u32>(buffer + 0x180), most);
        if (address == 0 || bytes == 0) return {};
        Published p(bytes);
        if (render::cheap::On(2) && address % 4 == 0) render::cheap::ReadShared(p.data(), reinterpret_cast<const void*>(address), bytes & ~3u);
        else for (u32 i = 0; i + 4 <= bytes; i += 4) {
            const u32 w = R<u32>(address + i);
            std::memcpy(p.data() + i, &w, 4);
        }
        if (R<std::array<u32, 4>>(buffer + 0x60) == d) return p;
    }
    return {};
}
live::ModelFact ReadModel(u64 model) {
    live::ModelFact m;
    const auto base = ShadowLive::ReadModel(model); // (vertices and indices: the same for every pass)
    if (!base.render_data) return m;
    m.render_data = true, m.vertices = base.vertices, m.indices = base.indices;
    const u64 inner = R<u64>(R<u64>(model + 0x38) + 0x20), none = R<u64>(R<u64>(R<u64>(Global(App)) + 0x38) + 0x20), entries = R<u64>(inner + 0x60);
    for (u32 i = 0, n = std::min<u32>(R<u32>(inner + 0x68), ModelRec::Streams); i < n; ++i) {
        const u64 entry = R<u64>(entries + 8ull * i), holder = entry != 0 && entry != none ? R<u64>(entry + 0x38) : 0;
        if (holder != 0) m.streams[i] = ShadowLive::View(R<u64>(holder + 0x28));
    }
    return m;
}
/// The pair of programs a primitive keeps for a pass
ProgramName ReadPrograms(u64 variant, std::map<u64, u32>& known) {
    const auto name = [&](u64 shader) {
        if (shader == 0) return 0u;
        const auto [it, fresh] = known.try_emplace(shader);
        if (fresh) it->second = static_cast<u32>(ShadowLive::ReadShaderHash(shader));
        return it->second;
    };
    return variant != 0 ? ProgramName{name(R<u64>(variant + 8)), name(R<u64>(variant + 0x18))} : ProgramName{};
}
SurfaceFact ReadSurface(u64 material) {
    SurfaceFact s;
    SurfaceRec& v = s.values;
    v.sort_key = R<u32>(material + 0x160);
    v.code = R<u32>(material + 0x15c), v.sub = R<u32>(material + 0x158), v.flags = R<u32>(material + 0xd4);
    v.has_set = R<u32>(material + 0x1bc) != 0 || R<u64>(material + 0x48) != 0;
    if (v.has_set) {
        const u32 vectors = std::min(R<u32>(material + 0x180), 7u), views = std::min(R<u32>(material + 0x198), 8u);
        for (u32 i = 0; i < 4 * vectors; ++i) v.parameters[i] = R<float>(R<u64>(material + 0x178) + 4ull * i);
        v.set_stages = R<u32>(material + 0x170) & 3;
        s.set.fill(ViewOf(StandIn(0x30)));
        for (u32 i = 0; i < views; ++i) {
            const u64 x = ResourceViewOf(R<u64>(R<u64>(material + 0x190) + 8ull * i));
            s.set[i] = ViewOf(x != 0 ? x : StandIn(0x38));
        }
    }
    const u64 object = R<u64>(material + 0x38);
    if (object == 0) return s.shape = ShapeOf(s), s; // (no render object yet: no constants, no textures)
    const u64 index = R<u64>(object + 0x440), slot = (index & 0xffffffffu) * 0xb0;
    v.constants = ConstantBytes(R<u64>(object + 0xc0 + slot), 160);
    if (index >> 32 != 0) v.second = ConstantBytes(R<u64>(object + 0x2d0 + slot), 160);
    for (u32 i = 0; i < 9; ++i) s.textures[i] = ViewOf(R<u64>(object + 0x450 + 8ull * i));
    if (R<u32>(object + 0x444) != 0) for (u32 i = 0; i < 9; ++i) s.more[i] = ViewOf(R<u64>(object + 0x498 + 8ull * i));
    const auto list = [&](u32 at, std::vector<u64>& to) {
        const u64 views = R<u64>(object + at);
        for (u32 i = 0, n = views != 0 ? std::min(R<u32>(object + at + 8), 64u) : 0; i < n; ++i) to.push_back(ViewOf(R<u64>(views + 8ull * i)));
    };
    list(0x4f0, s.vertex_textures), list(0x4e0, s.extra);
    s.shape = ShapeOf(s);
    return s;
}
ClusterFact ReadCluster(u64 group) {
    const auto base = ShadowLive::ReadGroup(group, 0); // (view 0: the camera's)
    ClusterFact c;
    c.instances = base.instances, c.kept = base.list, c.records = base.records, c.args = base.args;
    const u64 go = R<u64>(group + 0x38);
    if (go == 0) return c;
    if (const s32 ring = R<s32>(go + 0x20); ring == 0 || ring == 1) c.previous_records = ShadowLive::View(R<u64>(go + 0x1f8 + 8ull * static_cast<u32>(1 - ring)));
    for (u32 i = 0, n = std::min(R<u32>(go + 0xe0), 45u); i < n; ++i) {
        const u64 holder = R<u64>(R<u64>(go + 0xd8) + 8ull * i);
        c.views.push_back(holder != 0 ? ShadowLive::View(R<u64>(holder + 0x28)) : BufferFact{});
    }
    if (const u64 uploader = R<u64>(go + 0xf0); uploader != 0) c.parameters = ConstantBytes(R<u64>(R<u64>(uploader) + 0x10), 4096);
    return c;
}
} // namespace

namespace {
void ReadCullCamera(u64 v, Camera& c) {
    c.cull_clip = Floats<16>(v + 0x10), c.cull_eye = Floats<3>(v + 0x150), c.occluders = ShadowLive::ReadOccluders(v);
}
} // namespace
ReadSpent& ReadTimes() {
    static ReadSpent s;
    return s;
}
namespace {
struct Spent {
    std::chrono::steady_clock::time_point since{std::chrono::steady_clock::now()};
    void operator()(std::atomic<u64>& part) {
        const auto now = std::chrono::steady_clock::now();
        part.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - since).count()), std::memory_order_relaxed), since = now;
    }
};
} // namespace
namespace {
void ReadDrawingCamera(u64 v, Facts& f) {
    Camera& c = f.camera;
    ReadCameraNow(v, c);
    c.flags = R<u32>(v + 0xa40);
    c.has_grid = c.has_sun = false, f.list_owner.reset();
    if (const u64 g = R<u64>(v + 0x458); g != 0) c.has_grid = true, c.grid_origin = Floats<3>(g + 0x120), c.grid_scale = R<float>(g + 0x100);
    if (const u64 s = R<u64>(v + 0x448); s != 0) {
        const u64 w = R<u64>(s + 0x2d0);
        c.has_sun = true, c.sun = Floats<3>(s + 0x268), c.haze = Floats<4>(s + 0x280), c.wind = {R<float>(w + 0x24), R<float>(w + 0x2c), R<float>(w + 0x28)}, c.wind_rate = R<float>(R<u64>(s + 0x2c8) + 0x30);
    }
    if (const u64 owner = R<u64>(v + 0x290); owner != 0) f.list_owner = R<s32>(owner + 0x40);
}
void ReadShown(Facts& f) {
    std::map<u64, u32> shaders;
    const auto model = [&](u64 id) { if (id != 0 && !f.models.contains(id)) f.models[id] = ReadModel(id); };
    for (BodyFact& b : f.bodies) {
        ObjectFact& o = b.object;
        if (!o.detailed) continue;
        b.programs.assign(o.sections.size(), {}), b.previous_pose = 0;
        if (!o.component || o.state_low == 0) continue;
        const u64 d = R<u64>(o.id + 0x28);
        o.world = Floats<16>(d + 0x190), b.previous_world = Floats<16>(d + 0x1d0);
        b.tag = R<float>(o.id + 0x64), b.mark = R<u8>(o.id + 0x40), b.shade = R<u32>(o.id + 0x160);
        if (o.path == 1) b.previous_pose = R<u64>(o.id + 0x1e0 + 8ull * (R<u32>(o.id + 0x1f0) ^ 1)), model(b.previous_pose);
        model(o.model);
        for (std::size_t i = 0; i < o.sections.size(); ++i) b.programs[i] = {ReadPrograms(R<u64>(o.sections[i].id + 0x40), shaders), ReadPrograms(R<u64>(o.sections[i].id + 0x48), shaders)};
        for (const auto& s : o.sections) if (s.material != 0 && !f.surfaces.contains(s.material)) f.surfaces[s.material] = ReadSurface(s.material);
    }
}
} // namespace
std::optional<Refusal> ReadFirst(u64 scene, u64 cull_view, Facts& f, u32& seen) {
    Spent spent;
    f.models.clear(), f.surfaces.clear(), f.clusters.clear();
    ReadCullCamera(cull_view, f.camera);
    ShadowLive::ReadHeads(scene, [&](u32 n) { f.bodies.resize(n); }, [&](u32 i) -> ObjectFact& { return f.bodies[i].object; });
    spent(ReadTimes().heads);
    if (auto bad = MarkSeen(f, seen)) return bad;
    spent(ReadTimes().mark);
    for (BodyFact& b : f.bodies) if (b.object.detailed) ShadowLive::ReadSections(b.object.id, b.object);
    spent(ReadTimes().sections);
    return std::nullopt;
}
namespace {
// 01c822c0. The optional fourth word identifies the material template
// or technique. Resolve only single names while the scene is published.
std::optional<u32> MaterialName(u64 material, bool sorted_forward=false) {
    const auto templ = R<u64>(material + 0x48);
    const auto tech = R<u32>(material + 0x1bc);
    if (!templ && !tech) return 0;
    // 01c82444 reloads the token entry after formatting the compound
    // display name. The key hashes the token alone at 01c82470.
    if (templ && tech && !sorted_forward) return {};
    const u32 id = tech ? tech : R<u32>(templ + 0x24);
    if (!id) return {};
    const auto entry = Global(0x02716230) + 32ull * id;
    const auto text = R<u64>(entry);
    if (!text) return {};
    auto name = ColourName([&](u32 i) { return R<u8>(text + i); });
    return R<u64>(entry) == text ? name : std::nullopt;
}
} // namespace
std::optional<ForwardVariant> ReadForwardVariant(const BodyFact& body, const SurfaceFact& s, u64 material, bool extra) {
    const auto& o=body.object;
    if (!o.model || !material) return {};
    const auto name=MaterialName(material,true);
    if (!name) return {};
    const auto key=SortedColour(o,s.values,R<u32>(material+0x164),R<u32>(o.model+0x78),extra,
        R<u64>(material+0x18)==R<u64>(Global(0x069ae968)),*name,body.previous_pose!=0);
    if (!key) return {};
    return ReadCachedForward(material,*key);
}
std::optional<ForwardVariant> ReadCachedForward(u64 material,const ColourKey& expected) {
    if (!material) return {};
    const auto v=R<u64>(material+0x1d0);
    if (!v || R<ColourKey>(v+0x20)!=expected) return {};
    ForwardVariant result{expected,R<u64>(v+8),R<u64>(v+0x18)};
    if (!result.vertex || !result.pixel) return {};
    result.program={static_cast<u32>(ShadowLive::ReadShaderHash(result.vertex)),
                    static_cast<u32>(ShadowLive::ReadShaderHash(result.pixel))};
    if (!result.program.vertex || !result.program.pixel || R<u64>(material+0x1d0)!=v ||
        R<ColourKey>(v+0x20)!=expected || R<u64>(v+8)!=result.vertex || R<u64>(v+0x18)!=result.pixel) return {};
    return result;
}
ColourAudit ResolveColours(Facts& f, int withheld) {
    ColourAudit stats;
    ColourChoices choices;
    struct Request { ColourKey key; ProgramName* destination; };
    std::vector<Request> requests;
    std::map<u64, u32> shaders;
    const auto special = R<u64>(Global(0x069ae968));
    std::map<u64, std::optional<u32>> names;
    const auto ready = [&](u64 slot, u64 variant, const ColourKey& key) {
        if (!variant || R<ColourKey>(variant + 0x20) != key) return ProgramName{};
        const auto pair = ReadPrograms(variant, shaders);
        if (R<u64>(slot) != variant || R<ColourKey>(variant + 0x20) != key) return ProgramName{};
        return pair;
    };
    for (BodyFact& b : f.bodies) {
        const auto& o = b.object;
        if (!o.detailed || !o.component || !o.state_low || o.path > 1 || o.group || !o.model) continue;
        const auto model = f.models.find(o.model);
        if (model == f.models.end() || !model->second.render_data) continue;
        if (o.path == 1) {
            const auto prior = f.models.find(b.previous_pose);
            if (!b.previous_pose || prior == f.models.end() || !prior->second.render_data || !prior->second.vertices.address) continue;
        }
        const auto layout = R<u32>(o.model + 0x78);
        // 01c76dc9 sets the extra-stream bit on holder presence. A
        // holder whose view is not ready cannot prove a plain layout.
        const u64 inner = R<u64>(R<u64>(o.model + 0x38) + 0x20);
        const u64 first = R<u32>(inner + 0x68) ? R<u64>(R<u64>(inner + 0x60)) : 0;
        const bool extra = first && first != R<u64>(R<u64>(R<u64>(Global(App)) + 0x38) + 0x20) && R<u64>(first + 0x38);
        if (extra != (model->second.streams[0].address != 0)) continue;
        for (std::size_t i = 0; i < o.sections.size(); ++i) {
            const auto& section = o.sections[i];
            const auto material = section.material;
            if (!material) continue;
            const auto& surface = f.surfaces.at(material).values;
            if (surface.code || surface.sub || LayerOf(surface) != Layer::Solid) continue;
            const auto [it, fresh] = names.try_emplace(material);
            if (fresh) it->second = MaterialName(material);
            if (!it->second) continue;
            const auto key = SolidColour(o, surface, R<u32>(material + 0x164),
                                          layout, extra, R<u64>(material + 0x18) == special, *it->second, b.previous_pose != 0);
            if (!key) continue;
            const u64 slot = section.id + 0x40, variant = R<u64>(slot);
            auto& pair = b.programs[i].colour;
            if (withheld >= 0 && int((section.id >> 6) & 1) == withheld) {
                if (pair.vertex && pair.pixel) {
                    if (ready(slot, variant, *key) != pair) ++stats.different;
                    const u64 cached = material + 0x1d0;
                    const auto other = ready(cached, R<u64>(cached), *key);
                    if (other.vertex && other.pixel) {
                        ++stats.cache_hits;
                        stats.different += other != pair;
                    }
                    requests.push_back({*key, &pair});
                }
            } else if (variant && pair.vertex && pair.pixel) {
                // Refuse a stale selection, a changed pointer or an incomplete pair.
                if (ready(slot, variant, *key) == pair) choices.See(*key, pair);
            } else if (withheld < 0 && !variant && pair == ProgramName{}) {
                // A material can serve several layouts. Never take its last
                // ready variant on pointer alone (01c82497). Exclude this
                // cache in the holdout test so it cannot leak the answer.
                const u64 cached = material + 0x1d0;
                choices.See(*key, ready(cached, R<u64>(cached), *key));
                requests.push_back({*key, &pair});
            }
        }
    }
    for (const auto& r : requests) {
        const auto found = choices.Lookup(r.key);
        if (!found.vertex) ++stats.unresolved;
        else if (withheld >= 0) ++stats.compared, stats.different += found != *r.destination;
        else {
            *r.destination = found;
            ++stats.filled;
            if (r.key[3]) ++stats.named;
            if (r.key[1] & 0x80000000u) ++stats.posed;
        }
    }
    return stats;
}
void ReadBodies(Facts& f, std::vector<ShadowLive::Signature>* states) {
    Spent spent;
    ReadShown(f);
    static const bool resolve = [] { const auto* p = std::getenv("TLG_GBUFFER_VARIANTS"); return p && *p == '1'; }();
    if (resolve) {
        const bool missing = std::any_of(f.bodies.begin(), f.bodies.end(), [](const BodyFact& b) {
            return b.object.detailed && b.object.path <= 1 && !b.object.group &&
                   std::any_of(b.programs.begin(), b.programs.end(), [](const SectionExtra& p) { return p.colour == ProgramName{}; });
        });
        if (missing) {
            const auto report = ResolveColours(f);
            static const bool trace = [] { const auto* p = std::getenv("TLG_GBUFFER_MISSES"); return p && *p == '1'; }();
            if (trace && (report.filled || report.unresolved))
                std::fprintf(stderr, "gb-colour frame=%llu filled=%u unresolved=%u named=%u posed=%u\n", (unsigned long long)f.frame, report.filled, report.unresolved, report.named, report.posed);
        }
    }
    spent(ReadTimes().batches);
    if (states == nullptr) return;
    states->clear();
    for (const BodyFact& b : f.bodies) if (b.object.detailed) states->push_back(ShadowLive::ReadSignature(b.object.id));
    spent(ReadTimes().states);
}
void ReadView(u64 frame_view, Facts& f) {
    Spent spent;
    ReadDrawingCamera(frame_view, f), ReadAtPass(f), spent(ReadTimes().clusters);
}
std::optional<Refusal> ReadFrame(u64 scene, u64 cull_view, u64 frame_view, Facts& f, u32& seen) {
    if (auto bad = ReadFirst(scene, cull_view, f, seen)) return bad;
    return ReadBodies(f, nullptr), ReadView(frame_view, f), std::nullopt;
}
void ReadClustersAgain(Facts& f) { f.clusters.clear(), ReadAtPass(f); }
void ReadCameraAgain(u64 frame_view, Facts& f) { ReadDrawingCamera(frame_view, f); }
SurfaceFact ReadSurfaceNow(u64 material) { return ReadSurface(material); }
bool ReadRings(const std::map<u64, ClusterFact>& planned, std::vector<RingNow>& out) {
    out.clear();
    for (const auto& [id, then] : planned) {
        ClusterFact now = ReadCluster(id);
        out.push_back({id, now.records, now.previous_records});
        now.records = then.records, now.previous_records = then.previous_records;
        if (!(now == then)) return false;
    }
    return true;
}
void ReadAtCull(u64 scene, u64 v, Facts& out) {
    ReadCullCamera(v, out.camera);
    const u32 n = R<u32>(scene + 0x90);
    for (u32 i = 0; i < n; ++i) {
        BodyFact b;
        b.object = ShadowLive::ReadObject(R<u64>(R<u64>(scene + 0x88) + 8ull * i));
        out.bodies.push_back(std::move(b));
    }
}
void ReadCameraNow(u64 v, Camera& c) {
    c.view = Floats<16>(v), c.clip = Floats<16>(v + 0x40), c.projection = Floats<16>(v + 0x80), c.previous_clip = Floats<16>(v + 0xc0);
    c.eye = Floats<4>(v + 0x140), c.forward = Floats<4>(v + 0x2a0), c.previous_eye = Floats<4>(v + 0x130), c.previous_back = Floats<4>(v + 0x120);
}
void ReadAtBatches(u64 v, Facts& f) { ReadDrawingCamera(v, f), ReadShown(f); }
void ReadAtPass(Facts& f) {
    for (const BodyFact& b : f.bodies) {
        if (!b.object.detailed || !b.object.component || b.object.state_low == 0) continue;
        if (const u64 g = b.object.group; g != 0 && !f.clusters.contains(g)) f.clusters[g] = ReadCluster(g);
    }
}
std::array<u64, 16> ReadSamplers(u64 rd) { return R<std::array<u64, 16>>(rd + 0x3ba0); }
} // namespace Core::GeometryLive
