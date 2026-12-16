// SPDX-License-Identifier: GPL-2.0-or-later
// Shadow scene census (read-only, default off): see native_shadow_census.h. Output folder TLG_SHADOW_CENSUS_DIR: cull.jsonl, batches.jsonl, spot.jsonl
// (one JSON object a line, flushed per line). TLG_SHADOW_CENSUS_FULL_AFTER (default 150 uncached light views), _FULL_EVERY (6, in CullViews calls: every light of the call), _FULL_CAP (60): which
// light views also get their whole category-0 membership with every object's facts and primitives (the replay input); the other views get a compact line.
#include "native/native_shadow_census.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include "native/native_draw.h"
#include "native/native_guest.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_fixed_state.h"

namespace Core::ShadowCensus {
using namespace Core::NativeGuest;
using json = nlohmann::json;
namespace {

u64 EnvU64(const char* name, u64 fallback) {
    const char* v = std::getenv(name);
    return v != nullptr && *v != 0 ? std::strtoull(v, nullptr, 0) : fallback;
}
struct Out {
    std::mutex mutex;
    std::FILE* cull{};
    std::FILE* batches{};
    std::FILE* spot{};
    std::atomic<u64> seq{0}, light_views{0}, full_views{0}, faults{0}, spot_passes{0}, calls{0};
    std::unordered_set<u64> materials_seen, fixed_seen, srv_seen, shader_seen, group_seen; // (dedupe keys: pointer ^ content hash)
    u64 full_after{150}, full_every{6}, full_cap{60};
};
Out& O() {
    static Out* o = [] {
        auto* out = new Out;
        const char* dir = std::getenv("TLG_SHADOW_CENSUS_DIR");
        if (dir != nullptr && *dir != 0) {
            const std::string d = dir;
            out->cull = std::fopen((d + "/cull.jsonl").c_str(), "w");
            out->batches = std::fopen((d + "/batches.jsonl").c_str(), "w");
            out->spot = std::fopen((d + "/spot.jsonl").c_str(), "w");
        }
        out->full_after = EnvU64("TLG_SHADOW_CENSUS_FULL_AFTER", 150);
        out->full_every = EnvU64("TLG_SHADOW_CENSUS_FULL_EVERY", 6);
        out->full_cap = EnvU64("TLG_SHADOW_CENSUS_FULL_CAP", 60);
        return out;
    }();
    return *o;
}
u64 Now() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
/// An address inside the game image as its ghidra address (stable between runs), else the raw value
u64 Rel(u64 p) {
    const u64 base = NativeDraw::ImageBase();
    return p >= base && p < base + 0x10000000 ? p - base + 0x1000000 : p;
}
u64 Fnv(const void* data, size_t n, u64 h = 0xcbf29ce484222325ull) {
    const auto* b = static_cast<const u8*>(data);
    for (size_t i = 0; i < n; ++i) {
        h = (h ^ b[i]) * 0x100000001b3ull;
    }
    return h;
}
std::string Hex(const void* data, size_t n) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string s(n * 2, '0');
    const auto* b = static_cast<const u8*>(data);
    for (size_t i = 0; i < n; ++i) {
        s[2 * i] = digits[b[i] >> 4];
        s[2 * i + 1] = digits[b[i] & 15];
    }
    return s;
}
json Floats(u64 at, u32 n) {
    json a = json::array();
    for (u32 i = 0; i < n; ++i) {
        a.push_back(R<float>(at + 4ull * i));
    }
    return a;
}
void Line(std::FILE* f, const json& j) {
    if (f == nullptr) {
        return;
    }
    const std::string s = j.dump(-1, ' ', false, json::error_handler_t::replace);
    std::fwrite(s.data(), 1, s.size(), f);
    std::fputc('\n', f);
    std::fflush(f);
}
/// Run `fn` under the fault guard; a fault drops the record
template <class F>
bool Guarded(F&& fn) {
    struct A {
        F* f;
    } a{&fn};
    const bool ok = NativeDraw::GuardedCall([](void* p) { (*static_cast<A*>(p)->f)(); }, &a);
    if (!ok) {
        O().faults.fetch_add(1, std::memory_order_relaxed);
    }
    return ok;
}

/// A material's facts (BuildBatches' surface kinds and flags, ReadMaterial's key words), written once per (pointer, contents) to `extra`
json MaterialFacts(u64 m) {
    json j;
    j["p"] = m;
    j["cls"] = Rel(R<u64>(m + 0x18));
    for (const u32 off : {0x24u, 0x28u, 0xd0u, 0xd4u, 0x158u, 0x15cu, 0x160u, 0x164u, 0x1bcu}) {
        j[fmt::format("w{:x}", off)] = R<u32>(m + off);
    }
    j["ro"] = R<u64>(m + 0x38) != 0;
    if (const u64 c = R<u64>(m + 0x48); c != 0) {
        j["c24"] = R<u32>(c + 0x24), j["c28"] = R<u32>(c + 0x28), j["c48"] = R<u32>(c + 0x48);
    }
    return j;
}
/// The translation cache's name of a shader object's program (object + 0xb8: the code's byte address, as ShaderClassCompile reads it; the hash in the footer
/// after the code, found as VkbAmdGpu::SearchBinaryInfo does), 0 when not found
u64 ShaderHash(u64 object) {
    const u64 code = R<u64>(object + 0xb8);
    if (code == 0 || (code & 3) != 0) {
        return 0;
    }
    if (R<u32>(code) == 0xBEEB03FF) {
        const u64 at = code + (u64{R<u32>(code + 4)} + 1) * 8;
        if (R<u32>(at) == 0x5362724f && (R<u32>(at + 4) & 0xffffff) == 0x726468) {
            return R<u64>(at + 16);
        }
    }
    for (u32 i = 0; i < 16384; ++i) {
        if (R<u32>(code + 4ull * i) == 0x5362724f && (R<u32>(code + 4ull * i + 4) & 0xffffff) == 0x726468) { // "OrbShdr"
            return R<u64>(code + 4ull * i + 16);
        }
    }
    return 0;
}
void NoteMaterial(u64 m, json& extra) {
    if (m == 0) {
        return;
    }
    json f = MaterialFacts(m);
    const std::string s = f.dump();
    const u64 key = Fnv(s.data(), s.size(), m);
    if (O().materials_seen.insert(key).second) {
        f["t"] = "mat";
        extra.push_back(std::move(f));
    }
}

/// One category-0 object with everything the replay needs (InstanceRec inputs, the primitive list, group facts)
json ObjectFacts(u64 o, json& extra) {
    json j;
    j["p"] = o;
    j["cls"] = Rel(R<u64>(o + 0x18));
    j["state"] = R<u64>(o + 0x30);
    j["f"] = R<u32>(o + 0x38);
    const u64 d = R<u64>(o + 0x28);
    j["d"] = d;
    if (d != 0) {
        j["d21c"] = R<u32>(d + 0x21c);
        j["d24"] = R<u8>(d + 0x24);
        j["box"] = Floats(d + 0x170, 8); // lo xyz, (pad), hi xyz, occluder weight (+ 0x18c)
        j["world"] = Floats(d + 0x190, 16);
    }
    const u64 grp = R<u64>(o + 0xa0);
    j["grp"] = grp;
    if (grp != 0) {
        j["grp_c8"] = R<u32>(o + 0xc8), j["grp_d8"] = R<u32>(o + 0xd8);
        if (const u64 go = R<u64>(grp + 0x38); go != 0) {
            j["go"] = go;
            const u64 g28 = R<u64>(go + 0x28);
            j["go_inst"] = g28 != 0 ? R<u32>(g28 + 0x48) : 0u;
            j["go_ring"] = R<s32>(go + 0x20);
            j["go_views"] = R<u32>(go + 0xe0);
            j["go_args"] = R<u64>(go + 0x110);
        }
        j["grp40"] = R<u32>(grp + 0x40);
        j["grp_sim"] = json::array({R<u32>(grp + 0xa0), R<u32>(grp + 0xa4)}); // compute that writes the records each frame (0: none)
        j["grp_cull"] = R<u32>(grp + 0xac);                                    // the per-pass cull (0: the default, table index 0x33)
    }
    j["o18c"] = R<u32>(o + 0x18c);
    j["o188"] = R<u32>(o + 0x188);
    const u64 src = R<u64>(o + 0x98);
    const bool via_src = src != 0 && R<u64>(src + 0x38) == o;
    j["src"] = via_src ? src : 0;
    j["src_cls"] = via_src ? Rel(R<u64>(src)) : 0;
    const u64 model = R<u64>(R<u64>(o + 0x88) != 0 ? o + 0x88 : o + 0x80);
    j["model"] = model;
    if (model != 0) {
        j["model_rd"] = R<u64>(model + 0x38);
        if (const u64 m48 = R<u64>(model + 0x48); m48 != 0) {
            j["model_id"] = R<u32>(m48 + 0x48);
        }
    }
    const u32 flags = R<u32>(o + 0x38);
    if ((flags & 0x40) == 0) {
        if (const u64 p = R<u64>(o + 0xa8); p != 0) {
            j["matov"] = model != 0 && R<u64>(model + 0x48) != 0 && R<u32>(p + 0x48) == R<u32>(R<u64>(model + 0x48) + 0x48);
        }
    }
    j["kind"] = R<u32>(o + 0x50);
    j["o34"] = R<u32>(o + 0x34);
    j["o3a"] = R<u8>(o + 0x3a);
    j["o40"] = R<u8>(o + 0x40);
    j["objmask"] = R<u32>(o + 0xb0);
    j["lods"] = R<u32>(o + 0xe8);
    j["o64"] = R<float>(o + 0x64);
    j["ofc"] = R<float>(o + 0xfc);
    if (R<u32>(o + 0x34) == 1) {
        j["skin_rd"] = R<u64>(o + 0x1e0 + 8ull * (R<u32>(o + 0x1f0) ^ 1));
        j["skin160"] = R<u32>(o + 0x160);
    }
    if (!via_src) {
        const u32 n = R<u32>(o + 0x70);
        json prims = json::array();
        for (u32 i = 0; i < n && i < 256; ++i) {
            const u64 e = R<u64>(R<u64>(o + 0x68) + 8ull * i);
            const u64 sub = R<u64>(e + 0x50);
            u64 mat = R<u64>(R<u64>(e + 0x38) != 0 ? e + 0x38 : e + 0x28);
            if (mat == 0 && sub != 0) {
                mat = R<u64>(sub + 0x50);
            }
            NoteMaterial(mat, extra);
            json p = {{"e", e}, {"mat", mat}, {"sub", sub}, {"e58", R<u8>(e + 0x58)}, {"first", R<u32>(e + 0x5c)}, {"tris", R<u32>(e + 0x60)}};
            if (sub != 0) {
                p["sub78"] = R<u8>(sub + 0x78), p["sub70"] = R<u64>(sub + 0x70), p["sub40"] = R<u64>(sub + 0x40);
            }
            prims.push_back(std::move(p));
        }
        j["prims"] = std::move(prims);
        j["nprims"] = n;
    }
    return j;
}

/// Compact features of one caster (an object of the engine's output list)
void CasterFeatures(u64 o, json& counts) {
    const auto add = [&](const char* k, u64 n = 1) { counts[k] = counts.value(k, u64{0}) + n; };
    add("casters");
    const u64 state = R<u64>(o + 0x30);
    if ((state >> 32) == 1) add("skinned");
    if (R<u64>(o + 0xa0) != 0) add("group");
    const u64 src = R<u64>(o + 0x98);
    const bool via_src = src != 0 && R<u64>(src + 0x38) == o;
    if (via_src) {
        add("sourced");
        return;
    }
    const u32 flags = R<u32>(o + 0x38);
    if ((flags & 0x20) != 0) add("flag20");
    if ((flags & 0x40) == 0 && R<u64>(o + 0xa8) != 0) add("matov_ptr");
    const u32 n = R<u32>(o + 0x70);
    add("prims", n);
    for (u32 i = 0; i < n && i < 256; ++i) {
        const u64 e = R<u64>(R<u64>(o + 0x68) + 8ull * i);
        const u64 sub = R<u64>(e + 0x50);
        u64 mat = R<u64>(R<u64>(e + 0x38) != 0 ? e + 0x38 : e + 0x28);
        if (mat == 0 && sub != 0) {
            mat = R<u64>(sub + 0x50);
        }
        if (mat == 0) {
            add("prim_nomat");
            continue;
        }
        const u32 mf = R<u32>(mat + 0xd4);
        if ((mf & 0x200) != 0) add("prim_mf200");
        if ((mf & 0x800) != 0) add("prim_mf800");
        if ((mf & 1) != 0) add("prim_mf1");
        add(fmt::format("prim_surf{}_{}", R<u32>(mat + 0x15c), R<u32>(mat + 0x158) != 0 ? 1 : 0).c_str());
        if (sub != 0) add("prim_sub");
    }
}
} // namespace

bool On() {
    static const bool on = [] {
        const char* d = std::getenv("TLG_SHADOW_CENSUS_DIR");
        return d != nullptr && *d != 0;
    }();
    return on;
}

void NoteCull(u64 scene) {
    Out& o = O();
    u32 index = 0;
    bool call_full = false, decided = false;
    for (u64 w = R<u64>(scene + 0x1bb38); w != 0; w = R<u64>(w), ++index) {
        json j;
        json extra = json::array();
        bool skip = false;
        std::scoped_lock lock{o.mutex};
        const bool ok = Guarded([&] {
            const u64 light = R<u64>(R<u64>(w + 0x198));
            const u8 l238 = R<u8>(light + 0x238);
            if ((l238 & 8) != 0) {
                skip = true; // cached (refused by the new path; its two views are not this census' subject)
                return;
            }
            const u64 n = o.light_views.fetch_add(1, std::memory_order_relaxed);
            if (!decided) { // (per call: every n-th view would always be the same light of a pair)
                const u64 call = o.calls.fetch_add(1, std::memory_order_relaxed);
                call_full = n >= o.full_after && call % o.full_every == 0 && o.full_views.load() < o.full_cap;
                decided = true;
            }
            const bool full = call_full;
            j["t"] = "cull";
            j["seq"] = o.seq.fetch_add(1, std::memory_order_relaxed);
            j["ns"] = Now();
            j["n"] = n;
            j["view"] = w;
            j["index"] = index;
            j["light"] = light;
            j["l238"] = l238;
            j["l241"] = R<u8>(light + 0x241);
            j["kind6d0"] = R<u32>(w + 0x6d0);
            j["eye"] = Floats(w + 0x150, 3);
            j["clip"] = Floats(w + 0x10, 16);
            j["planes"] = Floats(w + 0xd0, 24);
            const u32 nocc = R<u32>(w + 0x190);
            j["nocc"] = nocc;
            const u32 cat0 = R<u32>(scene + 0x90);
            j["cat0"] = cat0;
            const u32 nout = R<u32>(w + 0x1b8);
            json out = json::array();
            json counts = json::object();
            for (u32 i = 0; i < nout; ++i) {
                const u64 e = R<u64>(w + 0x1b0) + 16ull * i;
                const u64 obj = R<u64>(e);
                out.push_back(json::array({obj, R<float>(e + 8)}));
                CasterFeatures(obj, counts);
            }
            j["out"] = std::move(out);
            j["counts"] = std::move(counts);
            if (full) {
                o.full_views.fetch_add(1, std::memory_order_relaxed);
                j["full"] = true;
            }
        });
        if (skip) {
            continue;
        }
        if (ok && call_full) { // (every occluder and object under its own guard: one bad read costs that one, and it is marked)
            json occ = json::array();
            for (u32 r = 0, nocc = j["nocc"].get<u32>(); r < nocc && r < 256; ++r) {
                json one;
                if (!Guarded([&] {
                        const u64 rec = R<u64>(w + 0x160) + 0x38ull * r;
                        const u32 np = R<u32>(rec + 8), ns = R<u32>(rec + 0x20);
                        one["np"] = np, one["ns"] = ns;
                        one["planes"] = Floats(R<u64>(rec), 4 * std::min(np, 64u));
                        json open = json::array();
                        for (u32 si = 0; si < ns && si < 64; ++si) {
                            const u64 sub = R<u64>(rec + 0x18) + 0x20ull * si;
                            open.push_back(Floats(R<u64>(sub), 4 * std::min(R<u32>(sub + 8), 64u)));
                        }
                        one["open"] = std::move(open);
                    })) {
                    one["fault"] = true;
                }
                occ.push_back(std::move(one));
            }
            j["occ"] = std::move(occ);
            json objs = json::array();
            for (u32 i = 0, cat0 = j["cat0"].get<u32>(); i < cat0; ++i) {
                json one;
                if (!Guarded([&] { one = ObjectFacts(R<u64>(R<u64>(scene + 0x88) + 8ull * i), extra); })) {
                    one = json{{"fault", true}, {"i", i}};
                }
                objs.push_back(std::move(one));
            }
            j["objs"] = std::move(objs);
        }
        if (!ok) {
            Line(o.cull, json{{"t", "fault"}, {"view", w}});
            continue;
        }
        for (const auto& e : extra) {
            Line(o.cull, e);
        }
        Line(o.cull, j);
    }
}

void NoteBatches(u64 view, u64 frame_view) {
    Out& o = O();
    json j;
    std::scoped_lock lock{o.mutex};
    const bool ok = Guarded([&] {
        const u64 light = R<u64>(R<u64>(view + 0x198));
        j["t"] = "batches";
        j["seq"] = o.seq.fetch_add(1, std::memory_order_relaxed);
        j["ns"] = Now();
        j["view"] = view;
        j["light"] = light;
        j["l238"] = R<u8>(light + 0x238);
        j["fv"] = frame_view;
        const u64 owner = R<u64>(frame_view + 0x290);
        j["owner"] = owner;
        j["owner40"] = owner != 0 ? R<s32>(owner + 0x40) : -1000;
        j["a40"] = R<u8>(frame_view + 0xa40);
        json lists;
        for (const auto& [name, at] : {std::pair<const char*, u32>{"l0", 0x478}, {"special", 0x6b8}, {"near", 0x6d0}, {"far", 0x6e8}, {"k1", 0x700}, {"k3", 0x718},
                                       {"sorted0", 0x760}, {"sorted1", 0x778}, {"flag20", 0x640}, {"flag1000", 0x610}, {"flag100000", 0x628}}) {
            lists[name] = R<u32>(frame_view + at + 8);
        }
        j["lists"] = std::move(lists);
    });
    if (ok) {
        Line(o.batches, j);
    }
}

void NoteSpot(u32 view, u32 slot, u32 coverage_kind, u32 view_type, u64 desc, const std::vector<Draw>& draws) {
    Out& o = O();
    json j;
    json extra = json::array();
    std::scoped_lock lock{o.mutex};
    const char* at = ""; // what was being read when a draw's capture faulted
    {
        j["t"] = "spot";
        j["seq"] = o.seq.fetch_add(1, std::memory_order_relaxed);
        j["pass"] = o.spot_passes.fetch_add(1, std::memory_order_relaxed);
        j["ns"] = Now();
        j["view"] = view, j["slot"] = slot, j["cov"] = coverage_kind, j["vt"] = view_type, j["desc"] = desc;
        json ds = json::array();
        std::vector<u64> new_shaders;
        for (const Draw& d : draws) {
            json x;
            const bool draw_ok = Guarded([&] { // (per draw: one bad read costs that one, and it is marked)
            at = "draw";
            const u64 obj = d.batch != 0 ? R<u64>(d.batch + 0x70) : 0;
            const u64 e = d.record != 0 ? R<u64>(d.record + 0x28) : 0;
            x = {{"k", d.kind}, {"obj", obj}, {"e", e}, {"mat", d.material}, {"fx", reinterpret_cast<u64>(d.fixed)}, {"vs", d.vs}, {"ps", d.ps},
                      {"ix", d.index_view}, {"ixf", d.index_format}, {"ixt", d.index_type}, {"tri", d.triangles}};
            if (d.kind == 2) {
                at = "group";
                x["args"] = d.args, x["aoff"] = d.args_offset;
                const u64 node = d.batch != 0 ? R<u64>(d.batch + 0x38) : 0;
                const u64 inner = node != 0 ? R<u64>(node + 8) : 0;
                const u64 go = inner != 0 ? R<u64>(inner + 0x38) : 0;
                x["go"] = go;
                if (go != 0) {
                    const u64 g28 = R<u64>(go + 0x28);
                    x["go_inst"] = g28 != 0 ? R<u32>(g28 + 0x48) : 0u;
                    if (!d.group_data.empty() && o.group_seen.insert(go).second && o.group_seen.size() <= 128) {
                        extra.push_back(json{{"t", "group"}, {"go", go}, {"bytes", Hex(d.group_data.data(), d.group_data.size())}, {"views", R<u32>(go + 0xe0)}});
                        // the group's shader resource views (instance data): descriptor words and the first bytes they name
                        const u64 arr = R<u64>(go + 0xd8);
                        for (u32 i = 0, nv = std::min(R<u32>(go + 0xe0), 45u); i < nv; ++i) {
                            const u64 holder = R<u64>(arr + 8ull * i);
                            const u64 view_obj = holder != 0 ? R<u64>(holder + 0x28) : 0;
                            if (view_obj == 0) continue;
                            u32 v[4];
                            std::memcpy(v, reinterpret_cast<const void*>(view_obj + 0x78), 16);
                            json gv = {{"t", "group_view"}, {"go", go}, {"i", i}, {"obj", view_obj}, {"cls", Rel(R<u64>(view_obj))}, {"v78", Hex(v, 16)},
                                       {"t58", Hex(reinterpret_cast<const void*>(view_obj + 0x58), 32)}};
                            extra.push_back(std::move(gv));
                        }
                    }
                }
            } else {
                x["n"] = d.count, x["first"] = d.first;
            }
            at = "srv";
            json srv = json::array();
            for (const auto& [s, obj_v] : d.srv0) {
                srv.push_back(json::array({s, obj_v}));
                if (obj_v != 0) {
                    u32 v[4];
                    std::memcpy(v, reinterpret_cast<const void*>(obj_v + 0x78), 16);
                    const u64 key = Fnv(v, 16, obj_v);
                    if (o.srv_seen.insert(key).second) {
                        extra.push_back(json{{"t", "srv"}, {"obj", obj_v}, {"cls", Rel(R<u64>(obj_v))}, {"v78", Hex(v, 16)},
                                             {"t58", Hex(reinterpret_cast<const void*>(obj_v + 0x58), 32)}});
                    }
                }
            }
            x["srv0"] = std::move(srv);
            x["ps_srv"] = d.ps_srv, x["ps_smp"] = d.ps_samplers;
            if (d.fixed != nullptr && o.fixed_seen.insert(reinterpret_cast<u64>(d.fixed)).second) {
                const auto& f = *static_cast<const VkbVulkan::FixedState*>(d.fixed);
                const auto& vp = f.viewports[0];
                const auto& sc = f.scissors[0];
                extra.push_back(json{{"t", "fixed"},
                                     {"fx", reinterpret_cast<u64>(d.fixed)},
                                     {"depth_target", f.depth_target},
                                     {"depth_test", f.depth_test},
                                     {"depth_write", f.depth_write},
                                     {"depth_clear", f.depth_clear},
                                     {"depth_compare", static_cast<u32>(f.depth_compare)},
                                     {"depth_bias", f.depth_bias},
                                     {"bias_const", f.depth_bias_constant},
                                     {"bias_clamp", f.depth_bias_clamp},
                                     {"bias_slope", f.depth_bias_slope},
                                     {"depth_clamp", f.depth_clamp},
                                     {"depth_clip", f.depth_clip},
                                     {"depth_bounds", f.depth_bounds_test},
                                     {"stencil_test", f.stencil_test},
                                     {"cull", static_cast<u32>(f.cull_mode)},
                                     {"front", static_cast<u32>(f.front_face)},
                                     {"polygon", static_cast<u32>(f.polygon_mode)},
                                     {"prim", static_cast<u32>(f.primitive_type)},
                                     {"restart", f.primitive_restart},
                                     {"discard", f.rasterizer_discard},
                                     {"color", f.color_enabled},
                                     {"no_color", f.NoColorTargets()},
                                     {"neg1", f.negative_one_to_one},
                                     {"clip_off", f.clip_disabled},
                                     {"vp_count", f.viewport_count},
                                     {"vp", json::array({vp.x, vp.y, vp.width, vp.height, vp.minDepth, vp.maxDepth})},
                                     {"sc", json::array({sc.offset.x, sc.offset.y, sc.extent.width, sc.extent.height})},
                                     {"xf", json::array({f.transform.x_offset, f.transform.x_scale, f.transform.y_offset, f.transform.y_scale})}});
            }
            at = "material";
            NoteMaterial(d.material, extra);
            });
            if (!draw_ok) {
                x["fault"] = at;
                if (!x.contains("vs")) {
                    x["k"] = d.kind, x["mat"] = d.material, x["vs"] = d.vs, x["ps"] = d.ps;
                }
            }
            for (const u64 sh : {d.vs, d.ps}) {
                if (sh != 0 && o.shader_seen.insert(sh).second) {
                    new_shaders.push_back(sh);
                }
            }
            ds.push_back(std::move(x));
        }
        j["draws"] = std::move(ds);
        for (const u64 sh : new_shaders) {
            json s = {{"t", "shader"}, {"obj", sh}};
            if (!Guarded([&] {
                    s["cls"] = Rel(R<u64>(sh));
                    s["head"] = Hex(reinterpret_cast<const void*>(sh), 0x40);
                    s["program"] = R<u64>(sh + 0xb8) >> 8; // (as /stats shader_names lists it)
                })) {
                s["fault"] = "object";
            } else if (u64 hash = 0; Guarded([&] { hash = ShaderHash(sh); })) {
                s["hash"] = hash;
            } else {
                s["fault"] = "code";
            }
            extra.push_back(std::move(s));
        }
    }
    for (const auto& e : extra) {
        Line(o.spot, e);
    }
    Line(o.spot, j);
}

void NoteSpotSkipped(const char* why, u32 view, u32 coverage_kind) {
    Out& o = O();
    std::scoped_lock lock{o.mutex};
    Line(o.spot, json{{"t", "skip"}, {"why", why != nullptr ? why : "?"}, {"view", view}, {"cov", coverage_kind}, {"ns", Now()}});
}
} // namespace Core::ShadowCensus
