// SPDX-License-Identifier: GPL-2.0-or-later
// Every spotlight view the game has in a cave dataset's memory, frame by frame: what is the same and what is not between the one our pass draws (the first) and the others. lights DATASET
#include <cstdio>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include "dataset.h"
#include "scene_replay/guest.h"
#include "shadow_live/offline.h"
#include "shadow_live/reader.h"
namespace {
using dataset::u32, dataset::u64, dataset::u8;
template <class T> T R(u64 a) { T v; std::memcpy(&v, reinterpret_cast<const void*>(a), sizeof v); return v; }
/// The view planned from the whole memory as it stood at the frame's cull, as any light: its record is the first one's neighbour (0xa60 each), its pass slot + 1
void Plan(const dataset::Set&, const dataset::Frame& f, u64 scene, u64 w, u32 n) {
    const u64 record = f.line["frame_view"].get<u64>() + 0xa60ull * n;
    shadow::live::ViewFacts v;
    std::vector<u64> theirs;
    v.frame = f.Number() + 1;
    Core::ShadowLive::ReadAtCull(scene, w, v, theirs);
    std::printf(" record_is_its %d eye_same %d", R<u64>(record + 0x290) == R<u64>(w + 0x138), std::memcmp(reinterpret_cast<const void*>(record + 0x140), reinterpret_cast<const void*>(w + 0x150), 12) == 0);
    const u32 torn = Core::ShadowLive::ReadAtBatches(record, v);
    Core::ShadowLive::ReadAtPass(f.line["pass_block"], f.line["view_type"].get<u32>() + n, v);
    v.sampler = 1;
    shadow::live::OfflineView o;
    const std::string why = o.Make(v);
    std::set<u64> a(theirs.begin(), theirs.end()), b(o.caster_objects.begin(), o.caster_objects.end());
    std::printf(" torn %u plan '%s' casters_same %d", torn, why.c_str(), a == b);
    if (!why.empty()) return;
    std::map<u32, u32> variants;
    for (const auto& p : o.schedule->pass.packets) ++variants[static_cast<u32>(p.variant)];
    u32 have = 0, lack = 0, textures = 0, no_texture = 0;
    for (const auto& u : o.schedule->uses) {
        if (u.stage == render::Stage::DepthTarget) continue;
        if (u.stage == render::Stage::Pixel) { const auto t = f.textures.find(o.scene->textures.at(u.resource)); ++(t != f.textures.end() && t->second.piece.valid() ? textures : no_texture); continue; }
        const auto& x = o.scene->buffers.at(u.resource);
        const auto c = f.buffers.find({x.address, x.bytes});
        ++(c != f.buffers.end() && c->second.piece.valid() ? have : lack);
    }
    std::printf(" draws %zu buffers %u lacking %u textures %u lacking %u variants", o.schedule->pass.packets.size(), have, lack, textures, no_texture);
    for (const auto& [k, c] : variants) std::printf(" %u:%u", k, c);
}
} // namespace
int main(int, char** argv) {
    dataset::Set set;
    if (const std::string why = set.Open(argv[1]); !why.empty()) return std::printf("FAIL %s\n", why.c_str()), 1;
    replay::Mapped memory;
    Core::NativeGuest::g_image_base = set.about["image_base"];
    std::vector<replay::Range> places{{0x8'0000'0000ull, 0x8'4000'0000ull}, {0x10'0000'0000ull, 0x20'0000'0000ull}};
    for (const auto& f : set.frames) for (const replay::Run& r : set.Moment(f, "pass")) if (r.address < places[0].from) { places.push_back({r.address, r.address + replay::PageBytes}); break; } // (the pass's block: the port's own heap)
    std::sort(places.begin(), places.end(), [](const auto& a, const auto& b) { return a.from < b.from; });
    places.erase(std::unique(places.begin(), places.end(), [](const auto& a, const auto& b) { return a.from == b.from; }), places.end());
    if (const std::string why = memory.Reserve(places); !why.empty()) return std::printf("FAIL %s\n", why.c_str()), 1;
    const auto put = [&](const std::string& runs) { if (const std::string why = memory.Put(set.Runs(runs), set.pieces); !why.empty()) std::printf("FAIL %s\n", why.c_str()), std::exit(1); };
    put(set.about["base"]["runs"]);
    for (const auto& [order, runs] : set.memory) {
        put(runs);
        for (const auto& f : set.frames) {
            if (dataset::Set::Order(f.line) != order) continue;
            { // the pass's own block is not the game's memory: from its moment
                auto block = set.Moment(f, "pass");
                std::erase_if(block, [](const replay::Run& r) { return r.address >= 0x8'0000'0000ull; });
                if (const std::string why = memory.Put(block, set.pieces); !why.empty()) return std::printf("FAIL %s\n", why.c_str()), 1;
            }
            const u64 scene = f.line["scene"];
            std::vector<std::set<u64>> casters;
            const auto missing = memory.Guarded([&] {
                u32 n = 0;
                for (u64 w = R<u64>(scene + 0x1bb38); w != 0 && n < 16; w = R<u64>(w), ++n) {
                    const u64 light = R<u64>(R<u64>(w + 0x198));
                    const u32 count = R<u32>(w + 0x1b8);
                    const u64 list = R<u64>(w + 0x1b0);
                    std::set<u64> mine;
                    u32 kinds[4]{};
                    for (u32 i = 0; i < count; ++i) { const u64 o = R<u64>(list + 16ull * i); mine.insert(o), ++kinds[R<u64>(o + 0xa0) != 0 ? 1 : 0]; }
                    shadow::live::ViewFacts v;
                    Core::ShadowLive::ReadViewHeads(scene, w, v);
                    std::printf("VIEW %llu %u at %llx light %llx cached %d light_flags %08x view_flags %x eye %.3f %.3f %.3f casters %u groups %u occluders %zu", (unsigned long long)f.Number(), n, (unsigned long long)w, (unsigned long long)light, (R<u8>(light + 0x238) & 8) != 0,
                                R<u32>(light + 0x238), R<u32>(w + 0x5b8), R<float>(w + 0x150), R<float>(w + 0x154), R<float>(w + 0x158), count, kinds[1], v.occluders.size());
                    if (!casters.empty()) { u32 both = 0; for (const u64 o : mine) both += casters[0].contains(o); std::printf(" also_in_first %u", both); }
                    const bool plan = std::getenv("PLAN") != nullptr;
                    if (plan) Plan(set, f, scene, w, n);
                    std::printf(" extra %llx\n", (unsigned long long)R<u64>(w + 0x5b0));
                    casters.push_back(std::move(mine));
                }
            });
            // what leaving a view's preparation out could take from others: a section's history slots (+ 0xc8 now, + 0xd0 last, + 0xd8 before; -1: none) move on in every frame some view lists it
            if (std::getenv("HISTORY") != nullptr) (void)memory.Guarded([&] {
                std::set<u64> main;
                for (u64 w = R<u64>(scene + 0x1bb28); w != 0; w = R<u64>(w)) for (u32 i = 0, n = std::min(R<u32>(w + 0x1b8), 65536u); i < n; ++i) main.insert(R<u64>(R<u64>(w + 0x1b0) + 16ull * i));
                std::map<std::string, std::array<u32, 5>> by;
                std::set<u64> all = main;
                for (const auto& c : casters) all.insert(c.begin(), c.end());
                for (const u64 o : all) {
                    std::string who = main.contains(o) ? "main" : "";
                    for (std::size_t k = 0; k < casters.size(); ++k) if (casters[k].contains(o)) who += " light" + std::to_string(k);
                    auto& t = by[who];
                    ++t[0];
                    for (u32 i = 0, n = std::min(R<u32>(o + 0x70), 4096u); i < n; ++i) {
                        const u64 e = R<u64>(R<u64>(o + 0x68) + 8ull * i);
                        if (R<u32>(e + 0xc8) != ~0u) std::printf("SLOT query_flag %d value %u count_of_frames %d\n", R<u8>(o + 0x3a) & 1, R<u32>(e + 0xc8), R<u32>(e + 0xcc) - R<u32>(e + 0xd4));
                        ++t[1], t[2] += R<u32>(e + 0xc8) != ~0u, t[3] += R<u32>(e + 0xd0) != ~0u, t[4] += R<u32>(e + 0xd8) != ~0u;
                    }
                }
                for (const auto& [who, t] : by) std::printf("HISTORY %llu [%s] objects %u sections %u with a slot now %u last %u before %u\n", (unsigned long long)f.Number(), who.c_str(), t[0], t[1], t[2], t[3], t[4]);
            });
            if (missing) std::printf("the dataset lacks %llx\n", (unsigned long long)*missing);
        }
    }
}
