// SPDX-License-Identifier: GPL-2.0-or-later
// Compiled three times: in the game (memory as it is), in the game through a trace (reader_traced.cpp: SHADOW_READER_TRACED) and in the replay tool over a
// capture at the same addresses (SHADOW_READER_OFFLINE). Every read goes through R.
#include "render_core/leave_out.h"
#include "shadow_live/reader.h"
#include <algorithm>
#include <cstring>
#ifdef SHADOW_READER_OFFLINE
#include "scene_replay/guest.h"
#else
#include "native/native_guest.h"
#endif

namespace Core::ShadowLive {
using namespace Core::NativeGuest;
#ifdef SHADOW_READER_TRACED
namespace traced {
template <class T>
T R(u64 address) {
    T v;
    ReadTraced(address, &v, sizeof v);
    return v;
}
#endif
using namespace shadow;
using namespace shadow::live;
namespace {
template <std::size_t N>
std::array<float, N> Floats(u64 at) {
    return R<std::array<float, N>>(at);
}
std::vector<Plane> Planes(u64 at, u32 n) {
    std::vector<Plane> v(std::min(n, 64u));
    for (std::size_t i = 0; i < v.size(); ++i) {
        const auto p = Floats<4>(at + 16 * i);
        v[i] = {{p[0], p[1], p[2]}, p[3]};
    }
    return v;
}
} // namespace
/// A shader resource view object's buffer (its descriptor at + 0x78)
BufferFact View(u64 view) {
    return view != 0 ? DecodeBuffer(R<std::array<u32, 4>>(view + 0x78)) : BufferFact{};
}
namespace {
u64 ModelOf(u64 o) {
    return R<u64>(R<u64>(o + 0x88) != 0 ? o + 0x88 : o + 0x80);
}
} // namespace

void ReadObjectHead(u64 o, ObjectFact& f) {
    f.id = o, f.detailed = false;
    f.state_low = R<u32>(o + 0x30), f.state_high = R<u32>(o + 0x34), f.path = f.state_high, f.flags = R<u32>(o + 0x38);
    if (render::leave_out::Hidden(R<u64>(o + 0x28))) f.state_low = 0; // (test: as if not shown)
    if (const u64 d = R<u64>(o + 0x28); d != 0) {
        f.component = true, f.component_active = R<u32>(d + 0x21c) != 0, f.component_bypass = (R<u8>(d + 0x24) & 0x10) != 0;
        f.box = Floats<8>(d + 0x170), f.world = Floats<16>(d + 0x190);
    } else {
        f.component = f.component_active = f.component_bypass = false, f.box = {}, f.world = {};
    }
    f.group = R<u64>(o + 0xa0);
    f.skin_ready = R<u32>(o + 0x18c) != 0, f.skin_force = (R<u32>(o + 0x188) >> 31) != 0;
    const u64 src = R<u64>(o + 0x98);
    f.source = src != 0 && R<u64>(src + 0x38) == o;
    f.model = ModelOf(o), f.material_override = false;
    if (f.model != 0 && (f.flags & 0x40) == 0) {
        const u64 p = R<u64>(o + 0xa8), id = R<u64>(f.model + 0x48);
        f.material_override = p != 0 && id != 0 && R<u32>(p + 0x48) == R<u32>(id + 0x48);
    }
    f.detail_lists = R<u32>(o + 0xe8) != 0 && R<u32>(o + 0xb0) >= 2;
    f.may_skip = (R<u8>(o + 0x3a) & 1) != 0;
    f.base_vertex = R<u32>(o + 0x50);
    f.section_list = R<u64>(o + 0x68), f.section_count = R<u32>(o + 0x70);
}
void ReadSections(u64 o, ObjectFact& f) {
    f.sections.clear(), f.detailed = true;
    if (f.source) return; // (its primitives come from virtual calls: refused by the planner)
    const u32 n = std::min(R<u32>(o + 0x70), 4096u);
    for (u32 i = 0; i < n; ++i) {
        const u64 e = R<u64>(R<u64>(o + 0x68) + 8ull * i), sub = R<u64>(e + 0x50);
        u64 mat = R<u64>(R<u64>(e + 0x38) != 0 ? e + 0x38 : e + 0x28);
        if (mat == 0 && sub != 0) mat = R<u64>(sub + 0x50);
        f.sections.push_back({e, mat, R<u32>(e + 0x5c), R<u32>(e + 0x60)});
    }
}
ObjectFact ReadObject(u64 o) {
    ObjectFact f;
    ReadObjectHead(o, f), ReadSections(o, f);
    return f;
}
bool SameObject(const ObjectFact& f) {
    return (R<u64>(f.id + 0x28) != 0) == f.component && ModelOf(f.id) == f.model && R<u64>(f.id + 0xa0) == f.group && R<u32>(f.id + 0x50) == f.base_vertex;
}
u64 OwnVertexShader(u64 primitive) {
    const u64 variant = primitive != 0 ? R<u64>(primitive + 0x48) : 0;
    return variant != 0 ? R<u64>(variant + 8) : 0;
}
namespace {
void ReadLightView(u64 w, ViewFacts& out) {
    out.eye = Floats<3>(w + 0x150), out.clip_from_world = Floats<16>(w + 0x10);
    out.cached = (R<u8>(R<u64>(R<u64>(w + 0x198)) + 0x238) & 8) != 0;
    out.occluders = ReadOccluders(w);
}
} // namespace
std::vector<OccluderVolume> ReadOccluders(u64 w) {
    std::vector<OccluderVolume> all;
    for (u32 r = 0, n = std::min(R<u32>(w + 0x190), 256u); r < n; ++r) {
        const u64 rec = R<u64>(w + 0x160) + 0x38ull * r;
        OccluderVolume v;
        v.planes = Planes(R<u64>(rec), R<u32>(rec + 8));
        for (u32 s = 0, ns = std::min(R<u32>(rec + 0x20), 64u); s < ns; ++s) {
            const u64 sub = R<u64>(rec + 0x18) + 0x20ull * s;
            v.openings.push_back(Planes(R<u64>(sub), R<u32>(sub + 8)));
        }
        all.push_back(std::move(v));
    }
    return all;
}
void ReadView(u64 scene, u64 w, ViewFacts& out) {
    ReadLightView(w, out);
    const u32 n = R<u32>(scene + 0x90);
    out.objects.reserve(n);
    for (u32 i = 0; i < n; ++i) out.objects.push_back(ReadObject(R<u64>(R<u64>(scene + 0x88) + 8ull * i)));
}
void Prefetch(u64 at) {
    __builtin_prefetch(reinterpret_cast<const void*>(at));
}
void PrefetchObject(u64 o) {
    for (const u32 at : {0x28u, 0x68u, 0xa8u, 0xe8u, 0x18cu}) Prefetch(o + at);
}
void ReadHeads(u64 scene, const std::function<void(u32)>& size, const std::function<ObjectFact&(u32)>& at) {
    const u32 n = R<u32>(scene + 0x90);
    const u64 list = R<u64>(scene + 0x88);
    size(n);
    // the objects lie apart in memory: most of the time here is waiting for them. Two are asked for ahead, then their components (a prefetch never faults)
    for (u32 i = 0; i < n; ++i) {
        if (i + 12 < n) PrefetchObject(R<u64>(list + 8ull * (i + 12)));
        if (i + 6 < n) {
            if (const u64 d = R<u64>(R<u64>(list + 8ull * (i + 6)) + 0x28); d != 0) for (const u32 to : {0x24u, 0x170u, 0x1b0u, 0x21cu}) Prefetch(d + to);
        }
        ReadObjectHead(R<u64>(list + 8ull * i), at(i));
    }
}
void ReadLightOnly(u64 w, ViewFacts& out) {
    out.occluders.clear();
    ReadLightView(w, out);
}
void ReadViewHeads(u64 scene, u64 w, ViewFacts& out) {
    ReadLightOnly(w, out);
    ReadHeads(scene, [&](u32 n) { out.objects.resize(n); }, [&](u32 i) -> ObjectFact& { return out.objects[i]; });
}
std::vector<u64> ReadEngineSelection(u64 w) {
    std::vector<u64> v(std::min(R<u32>(w + 0x1b8), 65536u));
    for (std::size_t i = 0; i < v.size(); ++i) v[i] = R<u64>(R<u64>(w + 0x1b0) + 16 * i);
    return v;
}
void ReadCamera(u64 v, ViewFacts& out) {
    out.camera = LightCamera{Floats<16>(v), Floats<16>(v + 0x80), Floats<3>(v + 0x140), Floats<16>(v + 0x40)};
    if (const u64 owner = R<u64>(v + 0x290); owner != 0) out.list_owner = R<s32>(owner + 0x40);
    out.view_bits = R<u8>(v + 0xa40);
}
std::array<float, 16> ReadWorld(u64 object) {
    return Floats<16>(R<u64>(object + 0x28) + 0x190);
}
ModelFact ReadModel(u64 model) {
    ModelFact m;
    const u64 render = model != 0 ? R<u64>(model + 0x38) : 0, inner = render != 0 ? R<u64>(render + 0x20) : 0;
    if (inner == 0) return m;
    m.render_data = true;
    m.vertices = View(R<u64>(R<u64>(R<u64>(inner + 0x48) + 0x38) + 0x28));
    if (const u64 holder = R<u64>(inner + 0x50); holder != 0) {
        if (const u64 view = R<u64>(R<u64>(holder + 0x38) + 0x20); view != 0) {
            const u64 size = R<u32>(view + 0x180), most = u64{R<u32>(view + 0x68)} * 2; // (the buffer object's own size, as the port binds it)
            // (+ 0x68 is in bytes, live own12: 5,112 for sections of 960 and 1,596 indices. Read as a count it made a range twice the buffer, which no
            // buffer of the engine's holds: the indices were then read in place, not from the copy the game's path draws from)
            m.indices = {u64{R<u32>(view + 0x64) & 0xffu} << 32 | (R<u32>(view + 0x60) & 0xfffffffeu), size != 0 ? std::min(size, most) : most, 2};
        }
    }
    const u64 none = R<u64>(R<u64>(R<u64>(Global(App)) + 0x38) + 0x20), entries = R<u64>(inner + 0x60); // (the default object fills a hole)
    const u32 count = std::min({R<u32>(inner + 0x68), R<u32>(model + 0x68), 16u});
    for (std::size_t s = 0; s < StreamEntry.size(); ++s) {
        if (StreamEntry[s] >= count) continue;
        const u64 entry = R<u64>(entries + 8ull * StreamEntry[s]);
        const u64 holder = entry != 0 && entry != none ? R<u64>(entry + 0x38) : 0;
        if (holder != 0) m.streams[s] = View(R<u64>(holder + 0x28));
    }
    m.streams_known = true;
    return m;
}
bool ReadMaterial(u64 material, MaterialFact& m) {
    m.surface_code = R<u32>(material + 0x15c), m.surface_sub = R<u32>(material + 0x158), m.flags = R<u32>(material + 0xd4), m.word_d0 = R<u32>(material + 0xd0);
    const u64 own = R<u64>(material + 0x48);
    m.own_word = own != 0 ? R<u32>(own + 0x28) : 0;
    // its parameters: the engine copies up to 7 vectors of them to constant slot 12 of every draw whose material has an object at + 0x48
    const u64 parameters = R<u64>(material + 0x178);
    const u32 vectors = R<u32>(material + 0x180);
    if (own != 0 && parameters != 0 && vectors >= 2) m.columns = R<float>(parameters + 0x18);
    const u64 object = R<u64>(material + 0x38);
    if (object == 0) return true; // (no render object yet: no constants, no texture)
    const u64 index = R<u64>(object + 0x440);
    const u64 buffer = R<u64>(object + 0xc0 + (index & 0xffffffffu) * 0xb0);
    if (const u64 view = R<u64>(object + 0x450); view != 0) m.texture = R<u64>(view + 0x10);
    m.constants_from = buffer;
    if (buffer == 0) return R<u64>(object + 0x440) == index;
    const BufferFact b = DecodeBuffer(R<std::array<u32, 4>>(buffer + 0x60));
    if (b.address == 0 || b.bytes < sizeof(float) * 40) return R<u64>(object + 0x440) == index;
    m.constants = Floats<40>(b.address);
    const BufferFact again = DecodeBuffer(R<std::array<u32, 4>>(buffer + 0x60));
    return R<u64>(object + 0x440) == index && again == b;
}
GroupFact ReadGroup(u64 group, u32 view_type) {
    GroupFact g;
    g.cull = R<s32>(group + 0xac);
    const u64 go = R<u64>(group + 0x38);
    if (go == 0) return g;
    const u64 count = R<u64>(go + 0x28);
    g.instances = count != 0 ? R<u32>(count + 0x48) : 0;
    const s32 ring = R<s32>(go + 0x20);
    if (ring == 0 || ring == 1) g.records = View(R<u64>(go + 0x1f8 + 8ull * static_cast<u32>(ring)));
    g.list = View(R<u64>(go + 0x1b0 + 8ull * view_type));
    if (const u64 args = R<u64>(go + 0x110); args != 0) {
        const u64 packed = R<u64>(args + 0x30);
        g.args = {(packed & 0xfffffff8ull) | (packed >> 32 & 0xff) << 32, R<u32>(args + 0x180), 0};
    }
    return g;
}
Signature ReadSignature(u64 o) {
    return {.component = R<u64>(o + 0x28), .model = ModelOf(o), .group = R<u64>(o + 0xa0), .source = R<u64>(o + 0x98), .material = R<u64>(o + 0xa8), .sections = R<u64>(o + 0x68),
            .path = R<u32>(o + 0x34), .flags = R<u32>(o + 0x38), .base_vertex = R<u32>(o + 0x50), .count = R<u32>(o + 0x70), .details = R<u32>(o + 0xe8)};
}
bool ReadPlainView(u64 v) {
    const u64 owner = R<u64>(v + 0x290), light = R<u64>(v + 0x2c8);
    return (owner == 0 || R<s32>(owner + 0x40) > 1) && (R<u8>(v + 0xa41) & 3) == 0 && light != 0 && R<float>(light + 0xc) <= 1.f;
}
std::array<float, 16> ReadBatchMatrix(u64 batch) {
    return Floats<16>(R<u64>(R<u64>(R<u64>(batch + 0x68) + 0x130) + 0x30) + 0x10);
}
u32 ReadBatchBase(u64 batch) {
    return R<u32>(R<u64>(R<u64>(R<u64>(batch + 0x68) + 0x130) + 0x30) + 52 * 4);
}
u64 ReadShaderHash(u64 object) {
    const u64 code = R<u64>(object + 0xb8);
    if (code == 0 || (code & 3) != 0) return 0;
    const auto footer = [](u64 at) { return R<u32>(at) == 0x5362724f && (R<u32>(at + 4) & 0xffffff) == 0x726468; }; // "OrbShdr"
    if (R<u32>(code) == 0xBEEB03FF) {
        if (const u64 at = code + (u64{R<u32>(code + 4)} + 1) * 8; footer(at)) return R<u64>(at + 16);
    }
    for (u32 i = 0; i < 16384; ++i) if (footer(code + 4ull * i)) return R<u64>(code + 4ull * i + 16);
    return 0;
}

void ReadAtCull(u64 scene, u64 light_view, ViewFacts& out, std::vector<u64>& engine_selection) {
    ReadView(scene, light_view, out);
    engine_selection = ReadEngineSelection(light_view);
}
u32 ReadAtBatches(u64 frame_view, ViewFacts& v) {
    ReadCamera(frame_view, v);
    std::map<u64, u64> own; // vertex shader object -> hash
    u32 torn = 0;
    for (ObjectFact& o : v.objects) {
        if (o.component && o.state_low != 0) o.world = ReadWorld(o.id);
        if (o.model != 0 && !v.models.contains(o.model)) v.models[o.model] = ReadModel(o.model);
        for (const SectionFact& sec : o.sections) {
            if (sec.material == 0) continue;
            auto [it, fresh] = v.materials.try_emplace(sec.material);
            MaterialFact& m = it->second;
            if (fresh) {
                bool whole = false;
                for (u32 t = 0; t < 4 && !whole; ++t) m = {}, whole = ReadMaterial(sec.material, m);
                if (!whole) ++torn, m.constants.reset();
            }
            if (!m.Own() || m.own_vertex_program != 0) continue;
            if (const u64 vs = OwnVertexShader(sec.id); vs != 0) {
                const auto [h, unseen] = own.try_emplace(vs);
                if (unseen) h->second = ReadShaderHash(vs);
                m.own_vertex_program = static_cast<u32>(h->second);
            }
        }
    }
    return torn;
}
void ReadAtPass(u64 pass_block, u32 view_type, ViewFacts& v) {
    v.pass = view_type, v.slot = view_type - 1;
    v.second_reference = R<float>(pass_block + 0x1a0);
    for (const ObjectFact& o : v.objects) if (o.group != 0 && !v.groups.contains(o.group)) v.groups[o.group] = ReadGroup(o.group, view_type);
}
#ifdef SHADOW_READER_TRACED
} // namespace traced
#endif
} // namespace Core::ShadowLive
