// SPDX-License-Identifier: GPL-2.0-or-later
// The occlusion stage as the running game's path decides it, without the game: occlusion_live LIB DATASET
// The built library's own table of the stage (native/occlusion_live/stage.h: StageFor) is asked for every recorded frame, with the frame's pictures, sizes and
// storage as the recording has them. Its four dispatches are then run on this device in the table's order with the game's own programs, each reading what the
// table names: a product of an earlier command is the one made here, never the recorded one; every target starts as nothing. What the stage leaves (tile list,
// capsule occlusion, both blur pictures) is held against what the game left, byte for byte.
// Not run: the stage's three draws. No recording holds what they read (the full depth, the last draw's other pictures and blocks); the screen occlusion's
// output is taken as the game left it. They are compared in the running game (TLG_M4_AO=check).
// CORRUPT=1|2 (stage.h Fault): the library's table wrong on purpose; has to end with FAIL at that comparison.
#include <dlfcn.h>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <set>
#include <string>
#include "dispatch.h"
#include "occlusion_live/stage.h"
extern "C" { __thread void* runtime_fault_recover = nullptr; }
namespace {
using dataset::u32, dataset::u64, dataset::u8, dataset::json;
namespace OO = Core::OcclusionOwn;
u32 checks = 0, failed = 0;
void Check(bool ok, const std::string& what) { ++checks; if (!ok) ++failed, std::printf("FAIL with %s\n", what.c_str()); }
void Picture(bool ok, const std::string& what) { ++checks; if (!ok) ++failed, std::printf("FAIL the picture, %s\n", what.c_str()); }
[[noreturn]] void End(const std::string& why) { std::printf("FAIL with %s\n", why.c_str()), std::fflush(stdout), std::_Exit(2); }
u64 Differing(const std::vector<u8>& a, const std::vector<u8>& b) {
    if (a.size() != b.size()) return std::max<u64>(a.size(), b.size());
    u64 n = 0;
    for (std::size_t i = 0; i < a.size(); ++i) n += a[i] != b[i];
    return n;
}
constexpr u64 Buffer = 1ull << 62; ///< a buffer's storage: its address in a range no texture number has
} // namespace

int main(int argc, char** argv) {
    if (argc < 3) return std::puts("occlusion_live LIB DATASET"), 2;
    const u32 corrupt = std::getenv("CORRUPT") != nullptr ? static_cast<u32>(std::atoi(std::getenv("CORRUPT"))) : 0;
    void* const lib = dlopen(argv[1], RTLD_LAZY | RTLD_GLOBAL);
    if (lib == nullptr) End(dlerror());
    using Facts = frame_passes::OcclusionFacts;
    auto* stage_for = reinterpret_cast<std::optional<OO::Stage> (*)(const Facts&, const char*&, u32)>(dlsym(lib, "_ZN4Core12OcclusionOwn8StageForERKN12frame_passes14OcclusionFactsERPKcj"));
    auto* storage_of = reinterpret_cast<u64 (*)(const Facts&, OO::Role)>(dlsym(lib, "_ZN4Core12OcclusionOwn9StorageOfERKN12frame_passes14OcclusionFactsENS0_4RoleE"));
    if (stage_for == nullptr || storage_of == nullptr) End("the library has no occlusion stage (Core::OcclusionOwn::StageFor, StorageOf)");
    dataset::Set set;
    if (const std::string why = set.Open(argv[2]); !why.empty()) End(why);
    dataset::Content content;
    content.d.Open(headless::Pick::Gpu, true, headless::Programs::Materials);
    const auto size = content.d.gpu.getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceSubgroupSizeControlProperties>().get<vk::PhysicalDeviceSubgroupSizeControlProperties>();
    const bool asks = size.maxSubgroupSize >= 64 && (size.requiredSubgroupSizeStages & vk::ShaderStageFlagBits::eCompute), always = size.minSubgroupSize == 64 && size.maxSubgroupSize == 64;
    dataset::Again again(set, content, asks || always ? 64 : 0, asks);

    // the stage's four dispatches of every recorded frame
    constexpr std::array<u32, 4> Programs{0xb3400085u, 0x1930bb5eu, 0xa78f138eu, 0x3face583u};
    std::map<u64, std::map<u32, const dataset::Dispatch*>> frames;
    for (const dataset::Dispatch& d : set.whole) {
        const u32 hash = static_cast<u32>(std::stoull(d.program, nullptr, 16));
        if (std::find(Programs.begin(), Programs.end(), hash) == Programs.end()) continue;
        Check(frames[d.whole.at("frame").get<u64>()].emplace(hash, &d).second, "one stage a frame: a second " + d.program + " in frame " + d.whole.at("frame").dump());
    }
    std::erase_if(frames, [](const auto& f) { return f.second.size() != 4; }); // (a frame the recording began or ended in)
    Check(!frames.empty(), "frames that hold the stage's four dispatches whole");
    u32 ran = 0, refusals = 0, inherited = 0;
    u64 texels = 0;
    for (const auto& [frame, of] : frames) {
        const auto at = [&](u32 program) -> const dataset::Dispatch& { return *of.at(program); };
        const std::string where = "frame " + std::to_string(frame);
        // the frame's facts, as the recording has them
        Facts f;
        const auto picture = [](const json& x) { return Facts::Picture{{x["size"][0], x["size"][1], x["format"], x["size"][2]}, x["texture"].get<u64>()}; };
        for (const json& x : at(Programs[1]).whole["images"]) {
            const Facts::Picture p = picture(x);
            (x["written"].get<bool>() ? f.capsules : p.shape.format == 130 ? f.halfDepth : p.shape.format == 64 ? f.normals : p.shape.width == 90 ? f.tables[0] : f.tables[1]) = p;
        }
        for (const json& x : at(Programs[2]).whole["images"]) f.blur[x["written"].get<bool>() ? 1 : 0] = picture(x);
        for (const auto& b : at(Programs[1]).bindings) {
            if (b.bytes == 4416) f.constantBytes = b.bytes; // (ours is a copy of our own: no storage to name)
            if (b.bytes == 480) f.tileBytes = b.bytes, f.tiles = Buffer | b.address;
        }
        // what no dispatch of the stage binds, and so no recording has: the full depth, the picture and the last draw's other inputs. Named here, apart from all the rest
        f.depth = {{f.halfDepth.shape.width * 2, f.halfDepth.shape.height * 2, 130, 1}, Buffer | 0xd0};
        f.lit = {{f.depth.shape.width, f.depth.shape.height, 43, 1}, Buffer | 0xd1};
        f.lighting = {Buffer | 0xe0, Buffer | 0xe1, Buffer | 0xe2, Buffer | 0xe3, Buffer | 0xe4};
        f.occluders = true;
        const char* why = nullptr;
        const auto stage = stage_for(f, why, corrupt);
        if (!stage) { Check(false, where + ": the library plans no stage from the recording's facts: " + (why != nullptr ? why : "?")); continue; }
        // what the library must refuse: the same facts with one thing wrong (asked of the library, like the stage itself)
        if (corrupt == 0) {
            const auto refused = [&](auto change, const char* expected) {
                Facts g = f;
                change(g);
                const char* text = nullptr;
                const bool ok = !stage_for(g, text, 0) && text != nullptr && std::string{text} == expected;
                Check(ok, where + ": the library has to refuse " + expected + " and says " + (text != nullptr ? text : "nothing")), refusals += ok;
            };
            refused([](Facts& g) { g.occluders = false; }, "no_capsule_samples");
            refused([](Facts& g) { g.blur[1].storage = g.blur[0].storage; }, "targets_share_storage");
            refused([](Facts& g) { g.capsules.storage = g.blur[0].storage; }, "targets_share_storage");
            refused([](Facts& g) { g.halfDepth.storage = g.depth.storage; }, "target_is_an_input");
            refused([](Facts& g) { g.blur[0].storage = g.normals.storage; }, "target_is_an_input");
            refused([](Facts& g) { g.lit.storage = g.lighting[2]; }, "target_is_an_input");
            refused([](Facts& g) { g.blur[1].shape.width /= 2; }, "target_shape");
            refused([](Facts& g) { g.tileBytes *= 2; }, "block_size");
            refused([](Facts& g) { g.lighting[0] = 0; }, "storage_unknown");
        }
        // the stage, in the table's order
        std::map<u64, std::vector<u8>> made; // storage -> what this run's commands left in it
        const u64 blur_a = f.blur[0].storage, blur_b = f.blur[1].storage;
        {   // (the screen occlusion's draw is not run: its target as the game left it, which is what the first blur read)
            const json& in = at(Programs[2]).whole["images"][0];
            made[blur_a] = set.Bytes(dataset::Set::Of(in["before"]));
        }
        const std::array<u64, 4> products{f.tiles, f.capsules.storage, blur_a, blur_b};
        const auto product = [&](u64 storage) { return std::find(products.begin(), products.end(), storage) != products.end(); };
        u32 draws = 0, before = ~0u;
        for (u32 n = 0; n < stage->count; ++n) {
            const OO::Command& c = stage->commands[n];
            Check(before == ~0u || c.step > before, where + ": the commands are in the game's order"), before = c.step;
            if (c.draw) { ++draws; continue; }
            if (!of.contains(c.program)) { Check(false, where + ": the table names a program the stage does not have"); continue; }
            dataset::Dispatch d = at(c.program);
            d.groups = c.groups;
            std::set<u64> reads, writes;
            for (u32 i = 0; i < c.read_count; ++i) reads.insert(storage_of(f, c.reads[i]));
            for (u32 i = 0; i < c.write_count; ++i) writes.insert(storage_of(f, c.writes[i]));
            dataset::Change change{.blank_targets = true, .scrub_written = true};
            // every picture and block the game's program binds has to be one the table gives this command, in the right direction
            const json& images = d.whole["images"];
            for (std::size_t i = 0; i < images.size(); ++i) {
                const u64 texture = images[i]["texture"];
                const bool written = images[i]["written"];
                Check(written ? writes.contains(texture) : reads.contains(texture) || writes.contains(texture),
                      where + " " + OO::Names[c.step] + ": the table does not give the program its picture " + std::to_string(i));
                if (written || !product(texture)) continue;
                if (const auto it = made.find(texture); it != made.end()) change.textures[texture] = it->second;
                else change.image = static_cast<int>(i); // (a product nothing has made yet: nothing)
            }
            for (std::size_t i = 0; i < d.bindings.size(); ++i) {
                const auto& b = d.bindings[i];
                if (b.bytes == 4416) { Check(c.constants, where + " " + OO::Names[c.step] + ": the program reads the stage's block and the table does not give it"); continue; }
                if ((Buffer | b.address) != f.tiles) { ++inherited; continue; } // (a block of the device context that is not the stage's: as recorded)
                Check(b.written ? writes.contains(f.tiles) : reads.contains(f.tiles), where + " " + OO::Names[c.step] + ": the table does not give the program the tile list");
                if (b.written) continue;
                if (const auto it = made.find(f.tiles); it != made.end()) change.buffers[static_cast<int>(i)] = it->second;
                else change.buffer = static_cast<int>(i);
            }
            const auto out = again.Run(d, change);
            if (!out.refused.empty()) { Check(false, where + " " + OO::Names[c.step] + " could not be run: " + out.refused); continue; }
            ++ran, texels += out.texels;
            for (const auto& [texture, bytes] : out.left) made[texture] = bytes;
            for (std::size_t i = 0; i < d.bindings.size(); ++i) if (d.bindings[i].written) made[Buffer | d.bindings[i].address] = out.wrote.at(i);
        }
        Check(draws == 3, where + ": three draws in the table");
        // what the stage leaves, against what the game left
        const auto left = [&](u64 storage) { const auto it = made.find(storage); return it != made.end() ? it->second : std::vector<u8>{}; };
        const auto after = [&](u32 program) {
            for (const json& x : at(program).whole["images"]) if (x["written"].get<bool>()) return set.Bytes(dataset::Set::Of(x["after"]));
            return std::vector<u8>{};
        };
        std::vector<u8> list;
        for (const auto& b : at(Programs[1]).bindings) if ((Buffer | b.address) == f.tiles) list = set.Bytes(b.piece);
        const auto held = [&](const char* name, const std::vector<u8>& ours, const std::vector<u8>& game, const char* unit) {
            const u64 n = game.empty() ? 1 : Differing(ours, game);
            Picture(n == 0, where + ", " + name + ": " + std::to_string(n) + " " + unit + " are not the game's");
        };
        held("the tile list", left(f.tiles), list, "bytes");
        held("the capsule occlusion", left(f.capsules.storage), after(Programs[1]), "texels");
        held("the first blur", left(blur_b), after(Programs[2]), "texels");
        held("the blurred occlusion the last draw reads", left(blur_a), after(Programs[3]), "texels");
    }
    Check(content.d.validation == 0, "no message of the validation layer");
    std::printf("%s the occlusion stage of the built library over a dataset: %zu frames, %u dispatches run in the table's order, %llu texels written, %u refusals of the planner, %u checks, %u failed "
                "(the three draws are not run: no recording holds their inputs; %u bindings of other stages' blocks as recorded)\n",
                failed == 0 ? "PASS" : "FAIL with", frames.size(), ran, static_cast<unsigned long long>(texels), refusals, checks, failed, inherited);
    std::fflush(stdout);
    std::_Exit(failed == 0 ? 0 : 1);
}
