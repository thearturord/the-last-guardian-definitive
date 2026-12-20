// SPDX-License-Identifier: GPL-2.0-or-later
// The fog stage as the running game's path decides it, without the game: fog_live LIB DATASET
// The built library's own table of the stage (native/fog_live/stage.h: StageFor) is asked for every recorded frame, with the
// frame's pictures, sizes and storage as the recording has them. Its dispatches are then run on this device in the table's order
// with the game's own programs, each binding what the table names in each slot:
//   - the volume reads the previous frame's volume. For the first recorded frame that is the game's (as recorded); for every
//     later frame it is the volume this run made one frame before (the history pair), never the recorded one;
//   - the rasterize reads the volume made here, the aberration the picture made here;
//   - every target starts as zeros. So each output proves that it is written whole.
// What the stage leaves (the volume, both pictures) is held against what the game left, byte for byte.
// The recording itself is checked for the history: the previous volume a fog read is the one the fog before it left, with
// nothing between them (frame to frame), and the pair changes places every frame.
// A recording without the two followers (m4ref1: the recorder kept them whole only from 21 Dec, m4fog1) runs the volume only and
// says so.
// CORRUPT=1|2|4 (stage.h Fault): the library's table wrong on purpose; has to end with FAIL at that comparison.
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
#include "fog_live/stage.h"
extern "C" { __thread void* runtime_fault_recover = nullptr; }
namespace {
using dataset::u32, dataset::u64, dataset::u8, dataset::json;
namespace FO = Core::FogOwn;
u32 checks = 0, failed = 0;
void Check(bool ok, const std::string& what) { ++checks; if (!ok) ++failed, std::printf("FAIL with %s\n", what.c_str()); }
void Picture(bool ok, const std::string& what) { ++checks; if (!ok) ++failed, std::printf("FAIL the picture, %s\n", what.c_str()); }
[[noreturn]] void End(const std::string& why) { std::printf("FAIL with %s\n", why.c_str()), std::fflush(stdout), std::_Exit(2); }
/// texels of `texel` bytes that are not the same (a size difference: all of them)
u64 Differing(const std::vector<u8>& a, const std::vector<u8>& b, u32 texel) {
    if (a.size() != b.size() || a.empty()) return std::max<u64>(std::max(a.size(), b.size()) / texel, 1);
    u64 n = 0;
    for (std::size_t i = 0; i < a.size(); i += texel) n += std::memcmp(a.data() + i, b.data() + i, std::min<std::size_t>(texel, a.size() - i)) != 0;
    return n;
}
constexpr u64 Buffer = 1ull << 62; ///< a buffer's storage: its address in a range no texture number has
/// The slot each recorded image of a program stands for: SRV n, or 100 for UAV 0 (the order in which the recorded programs bind
/// them: frame_passes/work.h)
u32 SlotOf(u32 program, std::size_t image) {
    switch (program) {
    case 0x572b61b9u: return image < 4 ? 4 + static_cast<u32>(image) : image < 8 ? static_cast<u32>(image) - 4 : image == 8 ? 11 : 100;
    case 0x8bcef68bu: return image == 0 ? 100 : image == 1 ? 1 : 3;
    case 0x8d146043u: return image == 0 ? 100 : 0;
    default: return ~0u;
    }
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 3) return std::puts("fog_live LIB DATASET"), 2;
    const u32 corrupt = std::getenv("CORRUPT") != nullptr ? static_cast<u32>(std::atoi(std::getenv("CORRUPT"))) : 0;
    void* const lib = dlopen(argv[1], RTLD_LAZY | RTLD_GLOBAL);
    if (lib == nullptr) End(dlerror());
    using Facts = frame_passes::FogFacts;
    auto* stage_for = reinterpret_cast<std::optional<FO::Stage> (*)(const Facts&, const char*&, u32)>(dlsym(lib, "_ZN4Core6FogOwn8StageForERKN12frame_passes8FogFactsERPKcj"));
    auto* storage_of = reinterpret_cast<u64 (*)(const Facts&, FO::Role)>(dlsym(lib, "_ZN4Core6FogOwn9StorageOfERKN12frame_passes8FogFactsENS0_4RoleE"));
    if (stage_for == nullptr || storage_of == nullptr) End("the library has no fog stage (Core::FogOwn::StageFor, StorageOf)");
    dataset::Set set;
    if (const std::string why = set.Open(argv[2]); !why.empty()) End(why);
    dataset::Content content;
    content.d.Open(headless::Pick::Gpu, true, headless::Programs::Materials, true);
    auto* probe = dlopen("./fog_issue.so", RTLD_NOW | RTLD_LOCAL);
    if (!probe) End(dlerror());
    using Images = std::vector<std::pair<vk::Image, bool>>;
    using Command = std::function<void(vk::CommandBuffer)>;
    const auto rollback = reinterpret_cast<bool (*)()>(dlsym(probe, "FogRollback"));
    const auto depthWrite = reinterpret_cast<bool (*)(vk::CommandBuffer, vk::Image, vk::ImageView, bool)>(dlsym(probe, "FogDepth"));
    const auto record = reinterpret_cast<bool (*)(vk::CommandBuffer, const Images*, const Command*, u32, int)>(dlsym(probe, "FogRecord"));
    if (!rollback || !record || !depthWrite || !rollback()) End("graphics or async private command rollback failed");
    std::puts("private issue: graphics draw, graphics dispatch and async dispatch rollback passed");
    u32 batches = 0, rescues = 0, hazards = 0;
    const auto size = content.d.gpu.getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceSubgroupSizeControlProperties>().get<vk::PhysicalDeviceSubgroupSizeControlProperties>();
    const bool asks = size.maxSubgroupSize >= 64 && (size.requiredSubgroupSizeStages & vk::ShaderStageFlagBits::eCompute), always = size.minSubgroupSize == 64 && size.maxSubgroupSize == 64;
    dataset::Again again(set, content, asks || always ? 64 : 0, asks);

    // the stage's dispatches of every recorded frame (by the frame's place in the recording)
    std::map<u64, std::map<u32, const dataset::Dispatch*>> frames;
    for (const dataset::Dispatch& d : set.whole) {
        const u32 hash = static_cast<u32>(std::stoull(d.program, nullptr, 16));
        if (std::find(FO::Programs.begin(), FO::Programs.end(), hash) == FO::Programs.end()) continue;
        Check(frames[d.whole.at("frame").get<u64>()].emplace(hash, &d).second, "one stage a frame: a second " + d.program + " in frame " + d.whole.at("frame").dump());
    }
    std::erase_if(frames, [](const auto& f) { return !f.second.contains(FO::Programs[FO::VolumeStep]); });
    Check(!frames.empty(), "frames that hold the fog volume whole");
    u32 with_followers = 0;
    for (const auto& [frame, of] : frames) with_followers += of.size() == FO::Commands ? 1 : 0;
    const bool followers = with_followers > 0;
    if (followers) Check(with_followers == frames.size(), "the two followers in every frame that holds the volume, or in none");
    if ((corrupt & FO::Fault::OldVolume) != 0 && !followers) End("the fault of the rasterize needs a recording that holds it (m4fog1)");

    u32 ran = 0, refusals = 0, links = 0, chained = 0;
    u64 texels = 0;
    std::map<u64, std::vector<u8>> volumes;   // texture -> the volume this run made (the history of the next frame)
    std::optional<u64> previous_frame;
    std::string previous_volume_after;        // the recorded volume of the frame before (its piece)
    u64 previous_volume_texture = 0;
    for (const auto& [frame, of] : frames) {
        const auto at = [&](u32 step) -> const dataset::Dispatch& { return *of.at(FO::Programs[step]); };
        const std::string where = "frame " + std::to_string(frame);
        const json& vi = at(FO::VolumeStep).whole["images"];
        if (vi.size() != 10) { Check(false, where + ": the volume binds " + std::to_string(vi.size()) + " images, not 10"); continue; }
        // the frame's facts, as the recording has them (images in the order the program binds them: SlotOf)
        Facts f;
        const auto picture = [](const json& x) { return Facts::Picture{{x["size"][0], x["size"][1], x["format"], x["depth"]}, x["texture"].get<u64>()}; };
        for (u32 k = 0; k < 4; ++k) f.shadows[k] = picture(vi[k]), f.shafts[k] = picture(vi[4 + k]);
        f.history = picture(vi[8]), f.volume = picture(vi[9]);
        Check(!vi[8]["written"].get<bool>() && vi[9]["written"].get<bool>(), where + ": the volume writes its last image and only that one");
        const auto& vb = at(FO::VolumeStep).bindings;
        if (vb.size() != 6) { Check(false, where + ": the volume binds " + std::to_string(vb.size()) + " buffers, not 6"); continue; }
        f.viewBytes = vb[0].bytes, f.postBytes = vb[1].bytes, f.constantBytes = vb[2].bytes, f.lightBytes = vb[3].bytes, f.spotBytes = vb[4].bytes, f.goboBytes = vb[5].bytes;
        f.spots = Buffer | vb[4].address, f.gobos = Buffer | vb[5].address;
        f.shadowed = true, f.followers = true;
        if (followers) {
            const json& ri = at(FO::Rasterize).whole["images"];
            const json& ai = at(FO::Aberration).whole["images"];
            f.raster = picture(ri[0]), f.depth = picture(ri[1]), f.aberrated = picture(ai[0]);
        } else { // (what no dispatch of a recording without the followers binds: named here, apart from all the rest)
            f.depth = {{320, 180, 130, 1}, Buffer | 0xd0};
            f.raster = {{160, 90, 122, 1}, Buffer | 0xd1};
            f.aberrated = {{160, 90, 122, 1}, Buffer | 0xd2};
        }
        // The history in the recording: the previous volume this fog read is what the fog before it left (frame to frame, nothing
        // between), and the pair changed places
        if (previous_frame && *previous_frame + 1 == frame) {
            const bool pair = f.history.storage == previous_volume_texture && f.volume.storage != previous_volume_texture;
            const bool same = vi[8]["before"].get<std::string>() == previous_volume_after;
            Check(pair, where + ": the history is the other texture of the pair, the one the fog before wrote");
            Check(same, where + ": the history read is byte for byte what the fog of the frame before left");
            links += pair && same ? 1 : 0;
        }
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
            refused([](Facts& g) { g.shadowed = false; }, "not_shadowed");
            refused([](Facts& g) { g.followers = false; }, "pixel_branch");
            refused([](Facts& g) { g.goboBytes *= 2; }, "block_size");
            refused([](Facts& g) { g.history.shape.depth = 64; }, "volume_shape");
            refused([](Facts& g) { g.aberrated.shape.width /= 2; }, "picture_shape");
            refused([](Facts& g) { g.depth.shape.format = 126; }, "depth_shape");
            refused([](Facts& g) { g.shafts[3].shape.format = 44; }, "shape_without_a_rule");
            refused([](Facts& g) { g.history.storage = g.volume.storage; }, "history_is_the_volume");
            refused([](Facts& g) { g.volume.storage = g.shadows[2].storage; }, "target_is_an_input");
            refused([](Facts& g) { g.raster.storage = g.depth.storage; }, "target_is_an_input");
            refused([](Facts& g) { g.aberrated.storage = g.raster.storage; }, "targets_share_storage");
            refused([](Facts& g) { g.spots = 0; }, "storage_unknown");
        }
        // every recorded image of this frame, by texture: what a slot the table changes is bound to
        std::map<u64, json> by_texture;
        for (const auto& [hash, d] : of) for (const json& x : d->whole["images"]) by_texture.try_emplace(x["texture"].get<u64>(), x);
        std::map<u64, std::vector<u8>> made; // texture -> what this frame's commands left in it
        dataset::Again::Chain chain;
        const auto run = [&](const FO::Command& c) -> bool {
            const std::string name = where + " " + FO::Names[c.step];
            dataset::Dispatch d = *of.at(c.program);
            d.groups = c.groups;
            dataset::Change change{.blank_targets = true, .scrub_written = true};
            json& images = d.whole["images"];
            for (std::size_t i = 0; i < images.size(); ++i) {
                const u32 slot = SlotOf(c.program, i);
                const FO::Role role = slot == 100 ? c.uav : slot < c.srv_count ? c.srvs[slot] : FO::Role::None;
                const u64 want = storage_of(f, role);
                const u64 recorded = images[i]["texture"].get<u64>();
                const bool written = images[i]["written"].get<bool>();
                Check(want != 0, name + ": the table gives nothing in slot " + std::to_string(slot) + " the program reads");
                if (want == 0) return false;
                if (want != recorded) { // (the table binds another picture than the game did: only a spoiled table does)
                    const auto it = by_texture.find(want);
                    if (it == by_texture.end() || written) { Check(false, name + ": the table binds a picture the recording does not hold in slot " + std::to_string(slot)); return false; }
                    json other = it->second;
                    other["written"] = false;
                    images[i] = other;
                }
                if (written) continue;
                // a product: the one made here (this frame's, or the volume of the frame before), never the recorded one
                if (const auto m = made.find(want); m != made.end()) change.textures[want] = m->second;
                else if (const auto v = volumes.find(want); v != volumes.end() && role == FO::Role::History) change.textures[want] = v->second, ++chained;
                else if (role == FO::Role::Volume || role == FO::Role::Raster) { Check(false, name + ": reads a product nothing made yet"); return false; }
            }
            const auto out = again.Run(d, change, followers && !corrupt ? &chain : nullptr);
            if (!out.refused.empty()) { Check(false, name + " could not be run: " + out.refused); return false; }
            ++ran, texels += out.texels;
            for (const auto& [texture, bytes] : out.left) made[texture] = bytes;
            return true;
        };
        const auto after = [&](u32 step) {
            for (const json& x : at(step).whole["images"]) if (x["written"].get<bool>()) return set.Bytes(dataset::Set::Of(x["after"]));
            return std::vector<u8>{};
        };
        const auto held = [&](const char* name, u64 storage, u32 step, u32 texel) {
            const auto it = made.find(storage);
            const u64 n = it == made.end() ? 1 : Differing(it->second, after(step), texel);
            Picture(n == 0, where + ", " + name + ": " + std::to_string(n) + " texels are not the game's");
        };
        u32 before = ~0u;
        for (u32 n = 0; n < stage->count; ++n) {
            const FO::Command& c = stage->commands[n];
            Check(before == ~0u || c.step > before, where + ": the commands are in the game's order"), before = c.step;
            if (c.step != FO::VolumeStep && !followers) continue;
            if (!run(c)) continue;
            if (c.step == FO::VolumeStep) held("the volume", f.volume.storage, FO::VolumeStep, 8);
            if (c.step == FO::Rasterize) held("the rasterized fog", f.raster.storage, FO::Rasterize, 4);
            if (c.step == FO::Aberration) held("the fog picture", f.aberrated.storage, FO::Aberration, 4);
        }
        if (followers && !corrupt) {
            if (chain.commands.size() != 3 || chain.products.size() != 3) End("incomplete connected fog");
            auto& device = content.d;
            if (!batches) {
                const auto depth = again.Bind(at(FO::Rasterize).whole["images"][1]);
                if (!depth.image || depth.image != chain.accesses.at(1).at(1).first) End("wrong raster depth");
                for (bool omit : {false, true}) {
                    const int start = device.readAfterWrite;
                    device.expectReadAfterWrite = omit;
                    device.Rehearse([&](vk::CommandBuffer cb) {
                        if (!depthWrite(cb, depth.image, depth.view, omit)) End("no graphics-to-fog wait");
                        chain.commands.at(1)(cb);
                    });
                    device.expectReadAfterWrite = false;
                    if (omit && device.readAfterWrite <= start) End("Khronos missed the removed depth wait");
                    if (omit) ++hazards;
                }
                for (u32 omit : {1u, 2u}) {
                    const int start = device.readAfterWrite;
                    device.expectReadAfterWrite = true;
                    device.Rehearse([&](vk::CommandBuffer cb) {
                        if (!record(cb, chain.accesses.data(), chain.commands.data(), omit, -1)) End("bad staging control");
                    });
                    device.expectReadAfterWrite = false;
                    if (device.readAfterWrite <= start) End("Khronos missed a removed fog wait");
                    ++hazards;
                }
            }
            for (int drop = -1; drop < (batches ? 0 : 3); ++drop) {
                device.Run([&](vk::CommandBuffer cb) {
                    headless::Device::Everything(cb);
                    for (auto [id, image] : chain.products) {
                        cb.clearColorImage(image, vk::ImageLayout::eGeneral, vk::ClearColorValue{},
                                           vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1});
                    }
                    headless::Device::Everything(cb);
                    if (!record(cb, chain.accesses.data(), chain.commands.data(), ~0u, drop)) End("fog issue or recovery");
                    headless::Device::Everything(cb);
                });
                for (u32 step = 0; step < 3; ++step) {
                    for (const json& x : at(step).whole["images"]) if (x["written"].get<bool>()) {
                        const auto image = chain.products.at(x["texture"].get<u64>());
                        Picture(again.Read(image, x) == after(step), where + " connected " + FO::Names[step] + " rollback=" + std::to_string(drop));
                    }
                }
                if (drop >= 0) ++rescues;
            }
            ++batches;
        }
        if (const auto it = made.find(f.volume.storage); it != made.end()) volumes[f.volume.storage] = it->second;
        previous_frame = frame, previous_volume_texture = f.volume.storage;
        previous_volume_after = vi[9]["after"].get<std::string>();
    }
    Check(links + 1 >= frames.size(), "the history linked frame to frame in every pair of recorded frames");
    Check(content.d.validation == 0, "no message of the validation layer");
    if (!corrupt && followers)
        std::printf("connected fog: %u frames, %u private discards recovered, %u omitted barriers detected\n", batches, rescues, hazards);
    std::printf("%s the fog stage of the built library over a dataset: %zu frames, %u dispatches run in the table's order, %llu texels written, %u histories "
                "linked in the recording, %u volumes read from this run's frame before, %u refusals of the planner, %u checks, %u failed%s\n",
                failed == 0 ? "PASS" : "FAIL with", frames.size(), ran, static_cast<unsigned long long>(texels), links, chained, refusals, checks, failed,
                followers ? "" : " (the volume only: this recording does not hold the two followers)");
    std::fflush(stdout);
    std::_Exit(failed == 0 ? 0 : 1);
}
