// SPDX-License-Identifier: GPL-2.0-or-later
// The display stage connected, without the game: display_replay DATASET (a recording made with TLG_SCENE_CAPTURE_POST=1 and
// TLG_SCENE_CAPTURE_EFFECTS=1: m4ref1, m4aoown1, s21cap2, s21cap3). For every interval f whose interval before is whole in the recording:
//   1. our depth of field and Post 1 of interval f-1 and f from the post stage's table (post_live/stage.h), each held against the game's bytes;
//   2. the facts of interval f from the recording: identities by texture number where the recording has one, by content where it has only a
//      view (the AA target, the overlay target), versions by content (never by name), the published white level, routes and overlay counts read
//      from the recorded memory; the display stage planned (native/display_stage/plan.h) and its command table (commands.h);
//   3. one command buffer on this device: our Post 1 picture of f-1 put in T, the game's clears of the edges and weights, our three SMAA draws, our
//      Post 2 (S from our blend, the picture's bloom: our bloom stage's level zero when TLG_TEST_BLOOM_DIR holds it, all other levels poisoned),
//      the overlay step (empty in these recordings: checked, not run), our HDR conversion into an A2R10G10B10 image through an A2B10G10R10 view,
//      every barrier from the planner and nothing else between the steps. S and the display image start poisoned, so a pixel not written fails.
//      Held against the game: the edges (R and G: the program leaves B undefined), the weights, S, T after Post 2, the display image, byte for byte;
//   4. sensitivity controls: AA from this interval's Post 1 (a picture too new), Post 2 with this interval's bloom, a 32x16 overlay block in T
//      before the conversion, half the white level: each must change the display image.
// For each connected pair (CORRUPT unset): repeat and split from the async half of f-1 (Post 1 writes T, the edges read
// it, with the carried barrier the planner gives), then once per dataset each planned barrier left out has to be reported by the Khronos
// synchronization validation.
// CORRUPT=1|2|4|8|16 (commands.h Fault): the table wrong on purpose; the run has to end in FAIL at the picture and nowhere else.
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include "dispatch.h"
#include "m5/published.h"
#include "post_api.h"
#include "display_stage/api.h"
#include "render_gpu/plan_barriers.h"
#include "m4/sweep.h"
#include "m4/display_stage/gpu.h"
#ifdef TLG_POST_LIBRARY
extern "C" { __thread void* runtime_fault_recover = nullptr; }
#endif

namespace {
using dataset::u32, dataset::u64, dataset::u8, dataset::json;
using namespace display_gpu;
namespace PO = Core::PostOwn;
namespace DS = display_stage;
using frame_passes::PostFacts, frame_passes::FinishFacts, frame_passes::PostPicture, frame_passes::NotKnown;
constexpr u64 Bytes = 4ull * W * H;
u32 checks = 0, failed = 0;
std::vector<std::string> report;
void Check(bool ok, const std::string& what) { ++checks; if (!ok) ++failed, std::printf("FAIL with %s\n", what.c_str()); }
void Picture(bool ok, const std::string& what) { ++checks; if (!ok) ++failed, std::printf("FAIL the picture, %s\n", what.c_str()); }
[[noreturn]] void End(const std::string& why) { std::printf("FAIL with %s\n", why.c_str()), std::fflush(stdout), std::_Exit(2); }
u64 Differing(const u8* a, const u8* b, u64 n, u32 mask = ~0u) {
    u64 k = 0;
    for (u64 i = 0; i + 4 <= n; i += 4) {
        u32 x, y;
        std::memcpy(&x, a + i, 4), std::memcpy(&y, b + i, 4);
        k += ((x ^ y) & mask) != 0;
    }
    return k;
}
constexpr u32 Hash(const std::string& program) { return static_cast<u32>(std::stoull(program, nullptr, 16)); }
constexpr u32 BloomY = 0x4a263042u;
struct Interval {
    u64 frame{};
    std::map<u32, const dataset::Dispatch*> of;
    std::map<u32, const dataset::Dispatch*> bloom;
    const json* late{};
};
PostPicture Pic(const json& x) {
    return {{x["size"][0].get<u32>(), x["size"][1].get<u32>(), x["format"].get<u32>(), x["depth"].get<u32>()}, x["texture"].get<u64>(), x["size"][2].get<u32>(), NotKnown};
}
std::string Snapshot(const json& late, const char* step) {
    const json& s = late["snapshots"][step];
    return s.is_array() && !s.empty() ? s[0]["piece"].get<std::string>() : std::string{};
}
/// What the recorded memory says at the frame's G-buffer moment
struct Published {
    bool read{};
    float white{};
    bool hdr{}, checkerboard{}, display{};
    u32 block{};
    DS::OverlayFacts overlays;
    std::string overlayWhy;
};
std::map<u64, Published> ReadPublished(const dataset::Set& set) {
    std::map<u64, Published> out;
    std::map<u64, u64> order;
    for (const auto& f : set.passes) if (f.line.at("pass") == "gbuffer") order.emplace(dataset::Set::Order(f.line, "memory_pass"), f.Number());
    m4_test::SweepReader mem(set);
    for (const auto& [at, runs] : set.memory) {
        mem.add(runs);
        const auto n = order.find(at);
        if (n == order.end()) continue;
        Published p;
        try {
            const u64 rd = mem.read<u64>(set.about.at("image_base").get<u64>() + 0x0689eed8 - 0x01000000);
            p.hdr = mem.read<u8>(rd + 0x18a51) != 0, p.checkerboard = mem.read<u64>(rd + 0x8930) != 0, p.display = mem.read<u32>(rd + 0x3c8) != 0;
            p.block = mem.read<u32>(mem.read<u64>(rd + 0x18a70) + 0x180);
            p.white = mem.read<float>(rd + 0x18a60);
            p.read = true;
            const json& whole = set.about.at("whole_frames");
            for (const json& w : whole) if (w.at("n") == n->second) {
                const u64 view = w.at("late").at("view");
                auto& o = p.overlays;
                try {
                    const auto u = [&](u64 off) { return mem.read<u32>(view + off); };
                    o.items = u(0x690), o.slotPasses = (u(0x618) != 0) + (u(0x630) != 0), o.lists = u(0x648) + u(0x5d0) + u(0x5e8);
                    o.extra = u(0x3d0) != 0 && (mem.read<u8>(rd + 0x12c) & 0x20) != 0;
                    o.uiList = u(0x600), o.sprites = u(0x678);
                    o.known = true;
                } catch (const std::exception& e) { p.overlayWhy = e.what(); }
            }
        } catch (const std::exception& e) { p.overlayWhy = e.what(); }
        out[n->second] = p;
    }
    return out;
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 2) return std::puts("display_replay DATASET"), 2;
    const u32 corrupt = std::getenv("CORRUPT") != nullptr ? static_cast<u32>(std::atoi(std::getenv("CORRUPT"))) : 0;
    const char* bloomDir = std::getenv("TLG_TEST_BLOOM_DIR");
#ifdef TLG_POST_LIBRARY
    const auto& planner = LoadPostTable<DS::Planners>("TlgDisplayStagesV1");
    if (!planner.display || !planner.interval || !planner.commands)
        return std::puts("FAIL incomplete display library table"), 2;
    std::puts("Library display planners: TlgDisplayStagesV1");
#else
    const DS::Planners planner;
#endif
    const auto& api = LoadPostStages();
    dataset::Set set;
    if (const std::string why = set.Open(argv[1]); !why.empty()) End(why);
    if (!set.about.value("post_capture", false) || !set.about.value("effects_capture", false))
        End("the recording was made without TLG_SCENE_CAPTURE_POST=1 and TLG_SCENE_CAPTURE_EFFECTS=1: no display verdict");
    dataset::Content content;
    content.d.Open(headless::Pick::Gpu, true, headless::Programs::Materials, true);
    auto& device = content.d;
    const auto size = device.gpu.getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceSubgroupSizeControlProperties>().get<vk::PhysicalDeviceSubgroupSizeControlProperties>();
    const bool asks = size.maxSubgroupSize >= 64 && (size.requiredSubgroupSizeStages & vk::ShaderStageFlagBits::eCompute), always = size.minSubgroupSize == 64 && size.maxSubgroupSize == 64;
    dataset::Again again(set, content, asks || always ? 64 : 0, asks);
    Programs programs(set, content);
    if (!programs.Wave64()) End("the SMAA and conversion programs need waves of 64");
    const u64 burst = set.about.at("frames_a_burst").get<u64>();
    if (!burst) End("invalid burst length");
    const auto published = ReadPublished(set);

    std::map<u64, Interval> intervals;
    for (const dataset::Dispatch& d : set.whole) {
        const u32 h = Hash(d.program);
        const bool stage = std::find(PO::Programs.begin(), PO::Programs.end(), h) != PO::Programs.end();
        if (!stage && h != BloomY) continue;
        const u64 frame = d.whole.at("frame").get<u64>();
        auto& in = intervals[frame];
        in.frame = frame, in.late = &set.about.at("whole_frames").at(frame).at("late");
        if (stage) Check(in.of.emplace(h, &d).second, "one " + d.program + " in frame " + std::to_string(frame));
        else in.bloom[d.whole["images"][1]["base_mip"].get<u32>()] = &d;
    }
    const auto complete = [&](const Interval& in) { return in.of.size() == PO::Commands && in.bloom.size() == 4; };
    const auto bytesOf = [&](const json& x, const char* which) { return set.Bytes(dataset::Set::Of(x[which])); };
    const auto snapshotBytes = [&](const json& late, const char* step) { return set.Bytes(dataset::Set::Of(Snapshot(late, step))); };
    const auto writtenOf = [](const dataset::Dispatch& d) -> const json& {
        for (const json& x : d.whole["images"]) if (x["written"].get<bool>()) return x;
        End("a dispatch of the stage that writes nothing");
    };
    const auto bloomFrom = [&](const json& view, const Interval& chain) -> std::optional<std::vector<u8>> {
        auto bytes = bytesOf(view, "before");
        for (u32 m = 0; m < 4; m++) {
            const auto it = chain.bloom.find(m);
            if (it == chain.bloom.end()) return {};
            const auto level = bytesOf(writtenOf(*it->second), "after");
            const json& part = view["parts"][m];
            if (part[2].get<u32>() != m || level.size() != u64{part[4]} * u64{part[5]} * 4 || u64{part[0]} + level.size() > bytes.size()) return {};
            std::copy(level.begin(), level.end(), bytes.begin() + static_cast<std::ptrdiff_t>(part[0].get<u64>()));
        }
        return bytes;
    };

    // ---- the async half of an interval from the post stage's table (images by slot and role, never by recorded order)
    struct Async {
        PostFacts facts;
        std::optional<PO::AsyncStage> stage;
        std::vector<u8> t; ///< T as our Post 1 left it
    };
    const auto asyncFacts = [&](const Interval& in) {
        const auto at = [&](u32 step) { return in.of.at(PO::Programs[step]); };
        const json &yi = at(PO::DofYStep)->whole["images"], &xi = at(PO::DofXStep)->whole["images"], &i1 = at(PO::Post1Step)->whole["images"];
        const json& late = *in.late;
        PostFacts a;
        a.interval = in.frame;
        a.lit = Pic(yi[0]), a.depth = Pic(yi[1]), a.dofY = Pic(yi[2]), a.dofX = Pic(xi[2]), a.target = Pic(i1[0]), a.motion = Pic(i1[2]), a.fog = Pic(i1[4]);
        a.block = at(PO::DofYStep)->bindings.at(0).address, a.blockBytes = at(PO::DofYStep)->bindings.at(0).bytes;
        if (yi[0]["before"].get<std::string>() == Snapshot(late, "after21") && Snapshot(late, "after21") == Snapshot(late, "before23")) a.lit.made = in.frame;
        const json& t = late["inputs"]["after20"]["device"]["textures"];
        for (const json& x : t) if (x["texture"].get<u64>() == a.depth.storage && x["piece"] == yi[1]["before"]) a.depth.made = in.frame;
        return a;
    };
    std::map<u64, Async> asyncs;
    u32 asyncRun = 0;
    const auto runAsync = [&](const Interval& in, dataset::Again::Chain* chain) -> const Async* {
        const bool matched=m5_test::Active() && (in.frame+1)%burst;
        Async out;
        out.facts = asyncFacts(in);
        const char* why = nullptr;
        out.stage = api.async(out.facts, why, 0);
        const std::string where = "frame " + std::to_string(in.frame);
        if (!out.stage) { Check(false, where + ": the async half plans nothing: " + (why ? why : "?")); return nullptr; }
        std::map<u64, std::vector<u8>> made;
        if(matched)made[out.facts.lit.storage]=m5_test::Read(in.frame,"matched",Bytes);
        for (u32 n = 0; n < 3; n++) {
            const PO::Command& c = out.stage->commands[n];
            const dataset::Dispatch& rec = *in.of.at(PO::Programs[n]);
            dataset::Dispatch d = rec;
            d.groups = c.groups;
            dataset::Change change{.blank_targets = true, .scrub_written = true};
            const json& images = d.whole["images"];
            for (std::size_t i = 0; i < images.size(); ++i) {
                const u32 slot = PO::SlotOf(c.program, static_cast<u32>(i));
                const PO::Role role = slot == 100 ? c.uav : slot < 8 ? c.srvs[slot] : PO::Role::None;
                const u64 want = PO::StorageOf(&out.facts, nullptr, role), recorded = images[i]["texture"].get<u64>();
                if (want != recorded) { Check(false, where + " " + PO::Names[n] + ": the table binds another picture in slot " + std::to_string(slot)); return nullptr; }
                if (!images[i]["written"].get<bool>()) if (const auto m = made.find(want); m != made.end()) change.textures[want] = m->second;
            }
            const auto o = again.Run(d, change, chain);
            if (!o.refused.empty()) { Check(false, where + " " + PO::Names[n] + " could not be run: " + o.refused); return nullptr; }
            const u64 target = PO::StorageOf(&out.facts, nullptr, c.uav);
            made[target] = o.left.at(target);
            auto want = bytesOf(writtenOf(rec), "after");
            if(matched)want=m5_test::Read(in.frame,n==PO::DofYStep?"dofy":n==PO::DofXStep?"dofx":"post1",want.size());
            Picture(made[target] == want, where + ", " + PO::Names[n] + ": our command left the game's bytes");
        }
        out.t = made.at(out.facts.target.storage);
        if (chain) return nullptr;
        ++asyncRun;
        return &(asyncs[in.frame] = std::move(out));
    };

    // ---- the private pictures of the stage (one of each; T as a storage image for Post 2)
    using U = vk::ImageUsageFlagBits;
    const auto tPic = MakePicture(device, DS::SceneFormat, DS::SceneFormat, U::eSampled | U::eStorage);
    const auto ePic = MakePicture(device, DS::SceneFormat, DS::SceneFormat, U::eSampled | U::eColorAttachment);
    const auto wPic = MakePicture(device, DS::WeightsFormat, DS::WeightsFormat, U::eSampled | U::eColorAttachment);
    const auto sPic = MakePicture(device, DS::SceneFormat, DS::SceneFormat, U::eSampled | U::eColorAttachment);
    const auto dPic = MakePicture(device, DS::DisplayStorageFormat, DS::DisplayViewFormat, U::eColorAttachment);
    render::gpu::HostBuffer upload, back, metrics, white, overlay;
    if (!upload.Make(device.vma, Bytes, render::gpu::HostBuffer::For::Writing) || !back.Make(device.vma, 5 * Bytes, render::gpu::HostBuffer::For::Reading) ||
        !metrics.Make(device.vma, 32, render::gpu::HostBuffer::For::Shaders) || !white.Make(device.vma, 16, render::gpu::HostBuffer::For::Shaders) ||
        !overlay.Make(device.vma, 32 * 16 * 4, render::gpu::HostBuffer::For::Writing))
        End("no memory");
    std::fill_n(overlay.As<u32>(), 32 * 16, 0xffffffffu); // (a white block, as a UI sprite would leave)
    const auto clip = content.Blank(256);
    using T = vk::DescriptorType;
    const std::array poolSizes{vk::DescriptorPoolSize{T::eStorageBuffer, 64}, vk::DescriptorPoolSize{T::eSampledImage, 64}, vk::DescriptorPoolSize{T::eSampler, 32}};
    const auto pool = headless::Vk(device.device.createDescriptorPool({.maxSets = 16, .poolSizeCount = 3, .pPoolSizes = poolSizes.data()}));
    constexpr auto colour = vk::ImageAspectFlagBits::eColor;
    constexpr auto general = vk::ImageLayout::eGeneral;
    const vk::ImageSubresourceRange all{colour, 0, 1, 0, 1};

    u32 displayed = 0, imported = 0, gaps = 0, refusals = 0, controls = 0, omittedDetected = 0, omittedCovered = 0, omittedPlanned = 0, connectedFull = 0, links = 0;
    u32 overlaysByMemory = 0, overlaysByPictures = 0, rawEdgeB = 0;
    u32 repeated = 0, split = 0;
    for (auto& [frame, in] : intervals) {
        const std::string where = "frame " + std::to_string(frame);
        if (!complete(in)) {
            Check(set.about.at("dispatches").value("left_out", u64{0}) > 0, where + ": the stage is not whole although the recorder left nothing out");
            ++gaps;
            report.push_back(where + ": not whole in the recording: no verdict, and the next interval's display has no Post 1 of ours");
            continue;
        }
        const Async* now = runAsync(in, nullptr);
        if (!now) continue;
        const bool sameBurst = frame > 0 && frame / burst == (frame - 1) / burst;
        const auto prev = sameBurst ? asyncs.find(frame - 1) : asyncs.end();
        if (prev == asyncs.end()) {
            ++imported;
            report.push_back(where + ": no Post 1 of ours of the interval before (a burst's first, or a gap): the display stage is not planned");
            continue;
        }
        const Interval& before = intervals.at(frame - 1);
        const json& late = *in.late;
        const dataset::Dispatch& p2 = *in.of.at(PO::Programs[PO::Post2Step]);
        const json& i2 = p2.whole["images"];
        const json& aaIn = late["inputs"]["after24"];
        const json& aaRef = aaIn["reference"];
        const json& hdrIn = late["inputs"]["hdrAfter"];
        const json& hdrRef = hdrIn["reference"];
        if (aaIn.contains("error") || hdrIn.contains("error") || aaRef["unread"] != 0 || hdrRef["unread"] != 0 || aaRef["draws"].size() != 3 || hdrRef["draws"].size() != 1)
            { Check(false, where + ": the AA or conversion draws are not recorded whole"); continue; }
        const auto pub = published.find(frame);
        if (pub == published.end() || !pub->second.read) { Check(false, where + ": the render device was not in the recorded memory"); continue; }
        const Published& mem = pub->second;

        // ---- the facts
        DS::DisplayFacts f;
        f.interval = frame, f.picture = frame - 1;
        auto& a = f.aa;
        a.mode = late["modes"]["before24"].get<u32>();
        a.checkerboard = mem.checkerboard;
        std::map<DS::Role, json> aaTex;
        for (json x : aaIn["device"]["textures"]) {
            const auto role = x["view"] == late["targets"]["before24"] ? DS::Role::T : x["format"] == 16 ? DS::Role::Area : x["format"] == 9 ? DS::Role::Search
                              : x["format"] == 37 ? DS::Role::Weights : DS::Role::Edges;
            Check(aaTex.emplace(role, x).second, where + ": one AA image a role");
        }
        if (aaTex.size() != 5) { Check(false, where + ": five AA images"); continue; }
        a.source = Pic(aaTex[DS::Role::T]), a.area = Pic(aaTex[DS::Role::Area]), a.search = Pic(aaTex[DS::Role::Search]);
        a.edges = Pic(aaTex[DS::Role::Edges]), a.weights = Pic(aaTex[DS::Role::Weights]);
        // T as AA reads it: our Post 1 of the interval before, byte for byte what the game's AA read
        const auto before24 = m5_test::Active()?m5_test::Read(frame-1,"post1",Bytes):snapshotBytes(late,"before24");
        const bool tLink = prev->second.t == before24 && aaTex[DS::Role::T]["piece"] == Snapshot(late, "before24");
        Picture(tLink, where + ": T as AA reads it is our Post 1 of frame " + std::to_string(frame - 1));
        links += tLink;
        if (tLink) a.source.made = frame - 1;
        // S: the recording names the blend's target by view only (after24); it is what Post 2 samples by content
        const json& s24 = late["snapshots"]["after24"][0];
        const bool sLink = s24["piece"] == i2[1]["before"] && aaRef["draws"][2]["targets"][0] == late["targets"]["after24"];
        Check(sLink, where + ": the blend's target is what Post 2 samples (content), and the snapshot's view is the blend's target");
        a.target = {{s24["size"][0].get<u32>(), s24["size"][1].get<u32>(), s24["format"].get<u32>(), 1}, sLink ? i2[1]["texture"].get<u64>() : 0, 1, NotKnown};
        for (u32 i = 0; i < 3; i++) {
            const auto& spec = programs.Spec(aaRef["draws"][i]["program"].get<unsigned>());
            a.vertex[i] = Programs::Hash(spec.at("vs")), a.fragment[i] = Programs::Hash(spec.at("ps"));
        }
        a.kind = a.fragment[2] == 0x9337244fu ? 2 : 3; // (the kind 2 blend program into the final target; kind 3 has another and a resolve)
        auto& b = f.post2;
        b.interval = frame, b.picture = frame - 1;
        b.colour = Pic(i2[1]), b.bloom = Pic(i2[2]), b.remap0 = Pic(i2[3]), b.remap1 = Pic(i2[4]), b.target = Pic(i2[0]);
        b.block = p2.bindings.at(0).address, b.blockBytes = p2.bindings.at(0).bytes;
        // the picture's bloom: our bloom stage's level zero of picture f-1, or the recorded one proven against the chain of f-1
        std::vector<u8> bloomBytes = bytesOf(i2[2], "before");
        if (bloomDir) {
            std::ifstream file(std::string(bloomDir) + "/" + std::to_string(frame - 1), std::ios::binary);
            const json& mip = i2[2]["parts"][0];
            const u64 n = mip[4].get<u64>() * mip[5].get<u64>() * 4;
            std::fill(bloomBytes.begin(), bloomBytes.end(), u8{0xad});
            if (mip[0] == 0 && file.read(reinterpret_cast<char*>(bloomBytes.data()), static_cast<std::streamsize>(n)) && file.peek() == EOF) b.bloom.made = frame - 1;
            Check(b.bloom.made == frame - 1, where + ": our bloom stage left level zero of picture " + std::to_string(frame - 1));
        } else if (const auto chain = bloomFrom(i2[2], before); chain && *chain == bloomBytes) b.bloom.made = frame - 1;
        auto& o = f.overlays;
        const bool overlayPictures = Snapshot(late, "before26") == i2[0]["after"].get<std::string>() && Snapshot(late, "ui28") == Snapshot(late, "before26") &&
                                     Snapshot(late, "hdrRead") == Snapshot(late, "ui28") && Snapshot(late, "hdrScene") == Snapshot(late, "hdrRead");
        if (mem.overlays.known) o = mem.overlays, ++overlaysByMemory;
        else {
            report.push_back(where + ": overlay counts not in the recorded memory (" + mem.overlayWhy + "): known by the pictures only");
            o.known = overlayPictures, ++overlaysByPictures;
        }
        // the overlays' target: named by view only (before26, ui28); T by content after Post 2
        o.target = overlayPictures ? b.target.storage : 0;
        Check(overlayPictures, where + ": T after Post 2 is what S26 found, what S28 left and what the conversion read (no overlay changed it)");
        auto& h = f.hdr;
        h.route = mem.hdr && !mem.checkerboard, h.display = mem.display, h.upscaling = false, h.white = mem.white;
        Check(mem.block == 16, where + ": the conversion's block is 16 bytes");
        const json& hs = hdrIn["device"]["textures"];
        const json& hshot = late["snapshots"]["hdrAfter"][0];
        h.source = hs.size() == 1 ? Pic(hs[0]) : PostPicture{};
        h.display_image = {{hshot["size"][0].get<u32>(), hshot["size"][1].get<u32>(), hshot["format"].get<u32>(), 1}, 1ull << 40 | hshot["view"].get<u64>(), 1, NotKnown};
        h.view_format = DS::DisplayViewFormat; // (native_vkb_objects.cpp format 101; the trace check confirms the attachment view)
        Check(hdrRef["draws"][0]["targets"] == json::array({hshot["view"]}) && hshot["format"] == DS::DisplayStorageFormat &&
                  hs.size() == 1 && hs[0]["piece"] == Snapshot(late, "hdrRead") && hs[0]["texture"].get<u64>() == b.target.storage,
              where + ": the conversion samples T (texture " + std::to_string(b.target.storage) + ") and draws into the display image (58)");
        Check(a.source.storage == b.target.storage && a.edges.storage != a.source.storage, where + ": AA samples the texture Post 1 and Post 2 write");

        // ---- plan, refusals on the real facts, table
        const char* why = nullptr;
        const auto plan = planner.display(f, why, {});
        if (!plan) { Check(false, where + ": the display stage plans nothing: " + std::string(why ? why : "?") + " " + frame_passes::post_detail::Detail()); continue; }
        if (corrupt == 0) {
            const auto refused = [&](auto change, const char* expected) {
                DS::DisplayFacts g = f;
                change(g);
                const char* text = nullptr;
                const bool ok = !planner.display(g, text, {}) && text && std::string{text} == expected;
                Check(ok, where + ": refuses " + expected + ", says " + (text ? text : "nothing")), refusals += ok;
            };
            refused([&](DS::DisplayFacts& g) { g.aa.source.made = frame; }, "aa_source_not_the_picture");
            refused([&](DS::DisplayFacts& g) { g.post2.bloom.made = frame; }, "bloom_not_of_the_picture");
            refused([](DS::DisplayFacts& g) { g.aa.target.storage = 0; }, "storage_unknown");
            refused([](DS::DisplayFacts& g) { g.overlays.sprites = 1; }, "overlays_present");
            refused([](DS::DisplayFacts& g) { g.hdr.view_format = DS::DisplayStorageFormat; }, "display_format");
            refused([](DS::DisplayFacts& g) { g.hdr.source.storage = g.aa.target.storage; }, "hdr_source_not_t");
            refused([](DS::DisplayFacts& g) { g.hdr.upscaling = true; }, "hdr_upscaling");
        }
        // The schedule also covers the next Post 1, which overwrites this
        // interval's display input. Exercise its carry contract on real facts.
        const auto interval = planner.interval(f, now->facts, why, {}, {});
        Check(interval && interval->frame.steps.size() == DS::IntervalSteps, where + ": complete display interval");
        if (!corrupt) {
            Check(!planner.interval(f, now->facts, why, {}, {.target=false}), where + ": missing previous T refused");
            Check(!planner.interval(f, now->facts, why, {}, {.bloom=false}), where + ": missing previous bloom refused");
        }
        const auto table = planner.commands(*plan, f, why, corrupt);
        if (!table) { Check(false, where + ": no command table: " + std::string(why ? why : "?")); continue; }
        // The private Vulkan pipelines do not consume guest state pointers.
        // Check the library table separately against Smaa/HdrOutput's actual
        // writes to ctx + 0x46c8 (raster) and + 0x46e0 (depth/stencil).
        const auto& blendState = table->steps[DS::StepBlend];
        const auto& hdrState = table->steps[DS::StepHdr];
        Check(!blendState.raster.field && blendState.depth_stencil.base == DS::StateBase::Smaa && blendState.depth_stencil.field == 0xe8,
              where + ": SMAA blend depth state source");
        Check(hdrState.raster.field == 0x3bf8 && hdrState.depth_stencil.field == 0x3c20 &&
              hdrState.raster.base == DS::StateBase::Device && hdrState.depth_stencil.base == DS::StateBase::GlobalDevice,
              where + ": HDR raster and depth state sources");
        std::memcpy(metrics.As<u8>(), plan->smaa.constants.data(), 32);
        std::memcpy(white.As<u8>(), plan->hdr.constants.data(), 16);

        // ---- bindings: draws through descriptor sets (pixel stage first, as the programs number them), Post 2 through push descriptors
        Check(device.device.resetDescriptorPool(pool) == vk::Result::eSuccess, "descriptor pool");
        std::map<DS::Role, u64> recordedView{{DS::Role::T, aaTex[DS::Role::T]["view"]}, {DS::Role::Area, aaTex[DS::Role::Area]["view"]},
                                             {DS::Role::Search, aaTex[DS::Role::Search]["view"]}, {DS::Role::Edges, aaTex[DS::Role::Edges]["view"]},
                                             {DS::Role::Weights, aaTex[DS::Role::Weights]["view"]}};
        std::map<DS::Role, vk::ImageView> views{{DS::Role::T, tPic.view}, {DS::Role::Edges, ePic.view}, {DS::Role::Weights, wPic.view}, {DS::Role::S, sPic.view}};
        for (const auto role : {DS::Role::Area, DS::Role::Search}) {
            json x = aaTex[role];
            const auto& spec = programs.Spec(aaRef["draws"][1]["program"].get<unsigned>()).at("ps");
            const u32 k = role == DS::Role::Area ? 1 : 2;
            x["as"] = spec.at("images").at(k).at(5), x["written"] = false, x["before"] = x["piece"];
            views[role] = again.Bind(x).view;
            if (!views[role]) End("cannot make the " + std::string(DS::RoleNames[static_cast<u32>(role)]));
        }
        struct Drawn {
            const Pipeline* p{};
            vk::DescriptorSet set;
            const DS::Command* c{};
            vk::ImageView target;
        };
        std::array<Drawn, 4> draws{}; // edges, weights, blend, conversion
        bool bound = true;
        const auto bindDraw = [&](u32 n, const DS::Command& c, const json& draw, const json& ref, vk::ImageView target) {
            const unsigned id = draw["program"].get<unsigned>();
            const auto& spec = programs.Spec(id);
            if (Programs::Hash(spec.at("vs")) != c.vs || Programs::Hash(spec.at("ps")) != c.ps) return Check(false, where + ": the recorded program of " + DS::StepNames[c.step] + " is not the plan's"), false;
            std::string why2;
            const bool shortHdr = c.step == DS::StepHdr && (corrupt & DS::Fault::ShortHdr);
            const auto* p = programs.Draw(id, c.view_format, c.write_mask, shortHdr ? H / 2 : H, why2);
            if (!p) return Check(false, where + ": " + why2), false;
            const auto ds = headless::Vk(device.device.allocateDescriptorSets({.descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &p->desc})).at(0);
            u32 binding = 0;
            std::vector<vk::DescriptorBufferInfo> bufs;
            std::vector<vk::DescriptorImageInfo> imgs;
            bufs.reserve(16), imgs.reserve(16);
            std::vector<vk::WriteDescriptorSet> writes;
            for (const char* stage : {"ps", "vs"}) {
                const json& s = draw[stage];
                const json& sp = spec.at(stage);
                for (const char* k : {"buffers", "images", "samplers"}) if (s[k].size() != sp.at(k).size()) return Check(false, where + ": binding count of " + DS::StepNames[c.step]), false;
                // StageText records [source class, kind, slot, ...]. Compare
                // shader use, not the unrelated slots written during setup.
                const bool pixel = std::string_view(stage) == "ps";
                u32 mask = 0;
                for (const auto& sampler : sp.at("samplers")) {
                    if (sampler.at(0) != 0 || sampler.at(1) != 2 || sampler.at(2).get<u32>() >= 16)
                        return Check(false, where + ": unsupported sampler source"), false;
                    mask |= 1u << sampler.at(2).get<u32>();
                }
                Check(mask == (pixel ? c.samplers : 0u), where + ": sampler slots of " + DS::StepNames[c.step]);
                const auto block = pixel ? c.ps_block : c.vs_block;
                unsigned constantSlots = 0;
                for (const auto& buffer : sp.at("buffers")) {
                    if (buffer.at(0) != 0) continue; // flat user data and clip parameters
                    ++constantSlots;
                    Check(buffer.at(1) == 3 && buffer.at(2) == 2, where + ": display constant slot");
                }
                Check(constantSlots == (block != DS::Block::None ? 1u : 0u), where + ": constant reads of " + DS::StepNames[c.step]);
                for (const json& x : s["buffers"]) {
                    render::gpu::BufferBinding v;
                    if (x[0] == "none") v = clip;
                    else if (x[0] == "constants") {
                        const auto raw = set.Bytes(dataset::Set::Of(x[4]));
                        const bool hdr = c.step == DS::StepHdr;
                        const u8* ours = hdr ? reinterpret_cast<const u8*>(plan->hdr.constants.data()) : reinterpret_cast<const u8*>(plan->smaa.constants.data());
                        Check(raw.size() == (hdr ? 16u : 32u) && !std::memcmp(raw.data(), ours, raw.size()), where + ": our " + (hdr ? "white level block" : "SMAA metric block") + " is the game's");
                        v = hdr ? render::gpu::BufferBinding{white.Handle(), 0, 16} : render::gpu::BufferBinding{metrics.Handle(), 0, 32};
                    } else {
                        if (!(c.ps_block2 == DS::Block::SmaaUser && x[0] == "flat" && x[3] == 144)) return Check(false, where + ": an unexpected block in " + DS::StepNames[c.step]), false;
                        v = content.Buffer(set, dataset::Set::Of(x[4]));
                    }
                    bufs.push_back({v.buffer, v.offset, v.bytes});
                    writes.push_back({.dstSet = ds, .dstBinding = binding++, .descriptorCount = 1, .descriptorType = T::eStorageBuffer, .pBufferInfo = &bufs.back()});
                }
                u32 k = 0;
                for (const json& x : s["images"]) {
                    if (k >= c.inputs) return Check(false, where + ": " + DS::StepNames[c.step] + " reads more images than the table gives"), false;
                    const DS::Role role = c.slots[c.descriptor_slot[k]];
                    // the table's role for this descriptor, by the game's slot; the recorded view of that descriptor must be the role's
                    const auto rv = recordedView.find(role);
                    if (rv == recordedView.end() || rv->second != x[1].get<u64>()) {
                        if (corrupt) report.push_back(where + ": " + DS::StepNames[c.step] + " descriptor " + std::to_string(k) + " binds the " + DS::RoleNames[static_cast<u32>(role)] + ", the game bound view " + x[1].dump());
                        else Check(false, where + ": " + DS::StepNames[c.step] + " descriptor " + std::to_string(k) + ": the table's " + DS::RoleNames[static_cast<u32>(role)] + " is not the view the game bound");
                    }
                    if (!views.contains(role)) return Check(false, where + ": no picture for the " + std::string(DS::RoleNames[static_cast<u32>(role)])), false;
                    imgs.push_back({{}, views.at(role), general});
                    writes.push_back({.dstSet = ds, .dstBinding = binding++, .descriptorCount = 1, .descriptorType = T::eSampledImage, .pImageInfo = &imgs.back()});
                    ++k;
                }
                if (std::string_view(stage) == "ps" && k != c.inputs) return Check(false, where + ": " + DS::StepNames[c.step] + " reads fewer images than the table gives"), false;
                for (const json& x : s["samplers"]) {
                    const json& list = ref["samplers"];
                    const auto it = std::find_if(list.begin(), list.end(), [&](const json& pr) { return pr[0] == x; });
                    if (it == list.end()) return Check(false, where + ": sampler of " + DS::StepNames[c.step]), false;
                    imgs.push_back({again.SamplerOf((*it)[1]), {}, vk::ImageLayout::eUndefined});
                    writes.push_back({.dstSet = ds, .dstBinding = binding++, .descriptorCount = 1, .descriptorType = T::eSampler, .pImageInfo = &imgs.back()});
                }
            }
            device.device.updateDescriptorSets(writes, {});
            draws[n] = {p, ds, &c, target};
            return true;
        };
        // the recorded draws' own state checks (a draw of three vertices, the full viewport and scissor, one target, no depth)
        for (u32 i = 0; i < 4; i++) {
            const json& ref = i < 3 ? aaRef : hdrRef;
            const json& draw = ref["draws"][i < 3 ? i : 0];
            const json& state = ref["states"][draw["state"].get<unsigned>()];
            Check(draw["submitted"] == true && draw["kind"] == 1 && draw["a"][0] == 3 && draw["first_vertex"] == 0 && draw["instances"] == 1 && draw["depth"] == 0 &&
                      draw["targets"].size() == 1 && state["viewport"] == json::array({0, H, W, -int(H), 0, 1}) && state["scissor"] == json::array({0, 0, W, H}) &&
                      state["color_enabled"] == true,
                  where + ": the recorded " + DS::StepNames[i < 3 ? i : DS::StepHdr] + " is one full-screen triangle");
        }
        bound &= bindDraw(0, table->steps[DS::StepEdges], aaRef["draws"][0], aaRef, ePic.view);
        bound &= bindDraw(1, table->steps[DS::StepWeights], aaRef["draws"][1], aaRef, wPic.view);
        bound &= bindDraw(2, table->steps[DS::StepBlend], aaRef["draws"][2], aaRef, sPic.view);
        bound &= bindDraw(3, table->steps[DS::StepHdr], hdrRef["draws"][0], hdrRef, dPic.view);
        if (!bound) continue;
        // Post 2: the recorded module, images by the table's slots
        std::string why3;
        const Pipeline* post2 = programs.Compute(p2, asks, why3);
        if (!post2) { Check(false, where + ": Post 2: " + why3); continue; }
        const PO::Command& pc = table->post2.command;
        Check(pc.program == Hash(p2.program), where + ": Post 2 is the recorded program");
        json bloomJson = i2[2];
        bloomJson["written"] = false;
        vk::ImageView bloomView = again.Bind(bloomJson, &bloomBytes).view;
        std::map<DS::Role, vk::ImageView> postViews{{DS::Role::Remap0, again.Bind(i2[3]).view}, {DS::Role::Remap1, again.Bind(i2[4]).view}};
        const auto block = content.Buffer(set, p2.bindings.at(0).piece);
        std::vector<u8> push = p2.whole["push"].get<std::vector<u8>>();
        std::fill_n(push.begin() + p2.whole["push_offsets"][0].get<int>(), p2.whole["push_offsets"][1].get<int>(), u8{0});
        for (std::size_t i = 0; i < i2.size(); ++i) {
            const u32 slot = PO::SlotOf(pc.program, static_cast<u32>(i));
            const PO::Role role = slot == 100 ? pc.uav : slot < 8 ? pc.srvs[slot] : PO::Role::None;
            Check(PO::StorageOf(nullptr, &b, role) == i2[i]["texture"].get<u64>(), where + ": Post 2's table names the recorded texture in slot " + std::to_string(slot));
        }

        // ---- one command buffer: the stage with the planner's barriers
        struct Variant {
            const std::vector<u8>* t{};        ///< what T holds before the stage (null: the full connected run, where Post 1 writes it)
            vk::ImageView bloom{};
            bool overlay{};
            int omit{-1};
            const dataset::Again::Chain* chain{};
            const render::FramePlan* asyncPlan{};
            const render::FramePlan* displayPlan{};
            vk::Image t_image{};
            vk::ImageView t_view{};
        };
        // M5: optional continuation buffers. Keep identical resource
        // versions and exactly the same planned barriers across cuts.
        const auto record = [&](vk::CommandBuffer cb, const Variant& v,
                                const vk::CommandBuffer* continuation = nullptr) {
            const vk::Image timage = v.t_image ? v.t_image : tPic.image;
            const vk::ImageView tview = v.t_view ? v.t_view : tPic.view;
            int k = 0;
            const auto home = [&](render::Key key) {
                namespace pd = frame_passes::post_detail;
                vk::Image image;
                if (key == DS::keys::T()) image = timage;
                else if (key == DS::keys::S()) image = sPic.image;
                else if (key == DS::keys::Of(DS::keys::Edges)) image = ePic.image;
                else if (key == DS::keys::Of(DS::keys::Weights)) image = wPic.image;
                else if (key == DS::keys::Display()) image = dPic.image;
                else if (v.chain && key == pd::KeyOf(pd::YScratch)) image = v.chain->products.at(asyncs.at(frame - 1).facts.dofY.storage);
                else if (v.chain && key == pd::KeyOf(pd::XScratch)) image = v.chain->products.at(asyncs.at(frame - 1).facts.dofX.storage);
                else End("a planned barrier on a resource the replay does not hold: " + std::to_string(key.index));
                return render::gpu::Home{.image = image, .aspect = colour};
            };
            const auto barriers = [&](const render::PlanStep& s) {
                render::gpu::BarrierBatch batch;
                for (const auto& x : s.before) if (k++ != v.omit) batch.Add(x, home);
                batch.Record(cb);
            };
            headless::Device::Everything(cb);
            if (v.t) {
                std::memcpy(upload.As<u8>(), v.t->data(), Bytes);
                cb.copyBufferToImage(upload.Handle(), timage, general, vk::BufferImageCopy{.imageSubresource = {colour, 0, 0, 1}, .imageExtent = {W, H, 1}});
            }
            // the game's clears of the edges and weights; S and the display poisoned
            cb.clearColorImage(ePic.image, general, vk::ClearColorValue{std::array<float, 4>{0, 0, 0, 0}}, all);
            cb.clearColorImage(wPic.image, general, vk::ClearColorValue{std::array<float, 4>{0, 0, 0, 0}}, all);
            cb.clearColorImage(sPic.image, general, vk::ClearColorValue{std::array<float, 4>{3.5f, 0.25f, 7.f, 1}}, all);
            cb.clearColorImage(dPic.image, general, vk::ClearColorValue{std::array<float, 4>{0.3f, 0.6f, 0.9f, 1}}, all);
            if (v.chain) for (const auto& [id, image] : v.chain->products) cb.clearColorImage(image, general, vk::ClearColorValue{}, all);
            headless::Device::Everything(cb);
            if (v.chain) for (u32 i = 0; i < 3; i++) barriers(v.asyncPlan->steps[i]), v.chain->commands[i](cb);
            const std::array<float, 32> pushDraw{W / 2.f, H / 2.f, W / 2.f, -H / 2.f};
            const auto draw = [&](const Drawn& d) {
                const vk::RenderingAttachmentInfo target{.imageView = d.target, .imageLayout = general, .loadOp = vk::AttachmentLoadOp::eLoad, .storeOp = vk::AttachmentStoreOp::eStore};
                cb.beginRendering({.renderArea = {{0, 0}, {W, H}}, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &target});
                cb.bindPipeline(vk::PipelineBindPoint::eGraphics, d.p->pipe);
                cb.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, d.p->layout, 0, d.set, {});
                cb.pushConstants(d.p->layout, Stages, 0, sizeof(pushDraw), pushDraw.data());
                cb.draw(3, 1, 0, 0);
                cb.endRendering();
            };
            const auto& steps = v.displayPlan->steps;
            for (u32 s = 0; s < DS::StepPresenter; s++) {
                if (continuation) cb = continuation[s];
                barriers(steps[s]);
                if (s <= DS::StepBlend) draw(draws[s]);
                else if (s == DS::StepPost2) {
                    std::vector<vk::DescriptorBufferInfo> bufs{{block.buffer, block.offset, p2.bindings.at(0).bytes}};
                    std::vector<vk::DescriptorImageInfo> imgs;
                    imgs.reserve(8);
                    std::vector<vk::WriteDescriptorSet> writes{{.dstBinding = 0, .descriptorCount = 1, .descriptorType = T::eStorageBuffer, .pBufferInfo = &bufs[0]}};
                    for (std::size_t i = 0; i < i2.size(); ++i) {
                        const u32 slot = PO::SlotOf(pc.program, static_cast<u32>(i));
                        const DS::Role role = DS::OfPost(slot == 100 ? pc.uav : pc.srvs[slot]);
                        const vk::ImageView view = role == DS::Role::T ? tview : role == DS::Role::S ? sPic.view : role == DS::Role::Bloom ? (v.bloom ? v.bloom : bloomView) : postViews.at(role);
                        imgs.push_back({{}, view, general});
                        writes.push_back({.dstBinding = static_cast<u32>(1 + i), .descriptorCount = 1, .descriptorType = slot == 100 ? T::eStorageImage : T::eSampledImage, .pImageInfo = &imgs.back()});
                    }
                    for (const json& smp : p2.whole["samplers"]) {
                        imgs.push_back({again.SamplerOf(smp), {}, vk::ImageLayout::eUndefined});
                        writes.push_back({.dstBinding = static_cast<u32>(writes.size()), .descriptorCount = 1, .descriptorType = T::eSampler, .pImageInfo = &imgs.back()});
                    }
                    cb.bindPipeline(vk::PipelineBindPoint::eCompute, post2->pipe);
                    cb.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, post2->layout, 0, writes);
                    cb.pushConstants(post2->layout, vk::ShaderStageFlagBits::eCompute, 0, static_cast<u32>(push.size()), push.data());
                    cb.dispatch(pc.groups[0], pc.groups[1], pc.groups[2]);
                } else if (s == DS::StepOverlays) {
                    if (v.overlay) { // (a control: a UI sprite's block drawn into T, as S28 would)
                        headless::Device::Everything(cb);
                        cb.copyBufferToImage(overlay.Handle(), timage, general, vk::BufferImageCopy{.imageSubresource = {colour, 0, 0, 1}, .imageOffset = {64, 40, 0}, .imageExtent = {32, 16, 1}});
                        headless::Device::Everything(cb);
                    }
                } else if (s == DS::StepHdr) draw(draws[3]);
            }
            barriers(steps[DS::StepPresenter]);
            headless::Device::Everything(cb); // (the readback stands for the presenter's read)
            u64 at = 0;
            for (const vk::Image image : {ePic.image, wPic.image, sPic.image, timage, dPic.image})
                cb.copyImageToBuffer(image, general, back.Handle(), vk::BufferImageCopy{.bufferOffset = at, .imageSubresource = {colour, 0, 0, 1}, .imageExtent = {W, H, 1}}), at += Bytes;
            headless::Device::Everything(cb);
        };
        if(m5_test::Active())std::printf("Published display input %llu\n",static_cast<unsigned long long>(frame-1));
        const auto plain = Variant{.t = &prev->second.t, .displayPlan = &plan->frame};
        const auto out = [&](u32 i) { return back.As<u8>() + i * Bytes; };
        // Ordinary runs use the game recording. The additional published
        // run checks the original commands on the matched input instead.
        auto edges = bytesOf(aaTex[DS::Role::Edges], "piece"), weights = bytesOf(aaTex[DS::Role::Weights], "piece");
        auto s = snapshotBytes(late, "after24"), t = bytesOf(i2[0], "after"), display = snapshotBytes(late, "hdrAfter");
        if(m5_test::Active()){
            if(!bloomDir)End("published comparison requires native bloom");
            edges=m5_test::Read(frame-1,"aa0",Bytes);
            weights=m5_test::Read(frame-1,"aa1",Bytes);
            s=m5_test::Read(frame-1,"aa2",Bytes);
            t=m5_test::Read(frame-1,"post2",Bytes);
            display=m5_test::Read(frame-1,"hdr",Bytes);
        }
        if (edges.size() != Bytes || weights.size() != Bytes || s.size() != Bytes || t.size() != Bytes || display.size() != Bytes) { Check(false, where + ": short recorded pictures"); continue; }
        const auto held = [&](const std::string& tag) {
            const u64 ne = Differing(out(0), edges.data(), Bytes, 0x003fffffu), nw = Differing(out(1), weights.data(), Bytes), ns = Differing(out(2), s.data(), Bytes),
                      nt = Differing(out(3), t.data(), Bytes), nd = Differing(out(4), display.data(), Bytes);
            Picture(ne == 0, where + tag + ", SMAA edges (R, G): " + std::to_string(ne) + " texels are not the game's");
            Picture(nw == 0, where + tag + ", SMAA weights: " + std::to_string(nw) + " texels are not the game's");
            Picture(ns == 0, where + tag + ", SMAA blend (S): " + std::to_string(ns) + " texels are not the game's");
            Picture(nt == 0, where + tag + ", post 2 (T): " + std::to_string(nt) + " texels are not the game's");
            Picture(nd == 0, where + tag + ", HDR conversion (display): " + std::to_string(nd) + " texels differ from the reference");
            return ne + nw + ns + nt + nd == 0;
        };
        device.Run([&](vk::CommandBuffer cb) { record(cb, plain); });
        if (held("")) ++displayed;
        rawEdgeB += Differing(out(0), edges.data(), Bytes);
        if (corrupt) continue;
        // ---- sensitivity controls: each must change the display image
        const std::vector<u8> ours(out(4), out(4) + Bytes);
        const auto control = [&](const Variant& v, const std::string& what) {
            device.Run([&](vk::CommandBuffer cb) { record(cb, v); });
            const u64 n = Differing(out(4), ours.data(), Bytes);
            Check(n > 0, where + ": " + what + " changes the display image"), controls += n > 0;
            report.push_back(where + ": " + what + ": " + std::to_string(n) + " display texels differ");
        };
        control(Variant{.t = &now->t, .displayPlan = &plan->frame}, "AA from this interval's Post 1 (a picture too new)");
        if (const auto own = bloomFrom(i2[2], in)) {
            json x = i2[2];
            x["written"] = false;
            control(Variant{.t = &prev->second.t, .bloom = again.Bind(x, &*own).view, .displayPlan = &plan->frame}, "Post 2 with this interval's bloom");
        }
        control(Variant{.t = &prev->second.t, .overlay = true, .displayPlan = &plan->frame}, "a 32x16 overlay block in T before the conversion");
        {
            const float half = plan->hdr.constants[0] * 0.5f;
            std::memcpy(white.As<u8>(), &half, 4);
            control(plain, "half the white level");
            std::memcpy(white.As<u8>(), plan->hdr.constants.data(), 16);
        }
        // ---- connected from the prior interval, on every available pair
        {
            auto chain = std::make_unique<dataset::Again::Chain>();
            runAsync(before, chain.get());
            const auto& async = asyncs.at(frame - 1);
            if (chain->commands.size() != 3 || !chain->products.contains(async.facts.target.storage)) { Check(false, "the async chain of the interval before"); continue; }
            const auto fullPlan = planner.display(f, why, async.stage->plan.frame.after);
            if (!fullPlan) { Check(false, where + ": the stage plans nothing on the carried async half: " + std::string(why ? why : "")); continue; }
            const vk::Image timage = chain->products.at(async.facts.target.storage);
            const vk::ImageView tview = headless::Vk(device.device.createImageView({.image = timage, .viewType = vk::ImageViewType::e2D, .format = vk::Format(DS::SceneFormat), .subresourceRange = all}));
            // the draws sample T through our view of the chain's image
            views[DS::Role::T] = tview;
            Check(device.device.resetDescriptorPool(pool) == vk::Result::eSuccess, "descriptor pool");
            bound = bindDraw(0, table->steps[DS::StepEdges], aaRef["draws"][0], aaRef, ePic.view) && bindDraw(1, table->steps[DS::StepWeights], aaRef["draws"][1], aaRef, wPic.view) &&
                    bindDraw(2, table->steps[DS::StepBlend], aaRef["draws"][2], aaRef, sPic.view) && bindDraw(3, table->steps[DS::StepHdr], hdrRef["draws"][0], hdrRef, dPic.view);
            if (!bound) continue;
            const Variant full{.chain = chain.get(), .asyncPlan = &async.stage->plan.frame, .displayPlan = &fullPlan->frame, .t_image = timage, .t_view = tview};
            Check(std::ranges::any_of(fullPlan->frame.steps[DS::StepEdges].before, [](const render::PlannedBarrier& x) { return x.resource == DS::keys::T(); }),
                  where + ": the edges wait for the carried Post 1 write of T");
            device.Run([&](vk::CommandBuffer cb) { record(cb, full); });
            if (held(" (connected from Post 1 of frame " + std::to_string(frame - 1) + ")")) ++connectedFull;
            // Reference is the captured HDR attachment. First prove A/A
            // repeatability on the unsplit encoder, then A/B on one queue
            // with no game, no intermediate waits and no captured Post 1
            // output. Both arms reinitialize the scratch images.
            const std::vector<u8> baseline(out(4), out(4) + Bytes);
            device.Run([&](vk::CommandBuffer cb) { record(cb, full); });
            if (held(" (repeat)") && std::equal(baseline.begin(), baseline.end(), out(4))) ++repeated;
            constexpr u32 count = DS::StepPresenter + 1;
            const auto buffers = headless::Vk(device.device.allocateCommandBuffers(
                {.commandPool=device.pool, .level=vk::CommandBufferLevel::ePrimary, .commandBufferCount=count}));
            for (auto cb : buffers) headless::Vk(cb.begin({.flags=vk::CommandBufferUsageFlagBits::eOneTimeSubmit}));
            record(buffers.front(), full, buffers.data()+1);
            for (auto cb : buffers) headless::Vk(cb.end());
            for (auto cb : buffers) {
                const vk::CommandBufferSubmitInfo one{.commandBuffer=cb};
                headless::Vk(device.queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount=1, .pCommandBufferInfos=&one}));
            }
            headless::Vk(device.queue.waitIdle());
            device.device.freeCommandBuffers(device.pool, buffers);
            if (held(" (separate submissions)") && std::equal(baseline.begin(), baseline.end(), out(4))) ++split;
            if (omittedPlanned) {
                device.device.destroyImageView(tview);
                continue;
            }
            // every planned barrier in recording order, with its step and the others of its batch
            struct Planned { std::string step; render::PlannedBarrier b; std::vector<render::PlannedBarrier> batch; };
            std::vector<Planned> list;
            for (u32 i = 0; i < 3; i++) for (const auto& x : async.stage->plan.frame.steps[i].before) list.push_back({PO::Names[i], x, async.stage->plan.frame.steps[i].before});
            for (u32 i = 0; i < DS::StepPresenter; i++) for (const auto& x : fullPlan->frame.steps[i].before) list.push_back({DS::StepNames[i], x, fullPlan->frame.steps[i].before});
            const int planned = static_cast<int>(list.size());
            // A write after a read needs only an execution dependency. Another barrier of the same batch from a stage that logically follows the
            // read's (a colour attachment write after a pixel shader read) already gives it; leaving such a barrier out cannot be seen.
            // A write after a write whose first write an earlier barrier of the list already made visible to a pixel shader read, which this batch
            // orders before the second write, is ordered by that chain too.
            const auto pixelAfter = [&](const Planned& p) {
                return std::ranges::any_of(p.batch, [&](const render::PlannedBarrier& o) {
                    return !(o.resource == p.b.resource && o.from == p.b.from && o.to == p.b.to) &&
                           (o.from & (render::Work(render::Stage::Pixel, false) | render::Work(render::Stage::ColorTarget, true)));
                });
            };
            const auto covered = [&](int at) {
                const Planned& p = list[at];
                if (!(p.b.from & render::AllWrites)) return (p.b.from & render::Work(render::Stage::Pixel, false)) && pixelAfter(p);
                const bool shown = std::any_of(list.begin(), list.begin() + at, [&](const Planned& e) {
                    return e.b.resource == p.b.resource && e.b.from == p.b.from && (e.b.to & render::Work(render::Stage::Pixel, false));
                });
                return (p.b.to & render::AllWrites) && shown && pixelAfter(p);
            };
            omittedPlanned = static_cast<u32>(planned);
            for (int omit = 0; omit < planned; omit++) {
                const int raw = device.readAfterWrite, other = device.validation;
                device.expectReadAfterWrite = true;
                Variant v = full;
                v.omit = omit;
                device.Rehearse([&](vk::CommandBuffer cb) { record(cb, v); });
                device.expectReadAfterWrite = false;
                const int seenRaw = device.readAfterWrite - raw, seenOther = device.validation - other;
                device.validation = other; // (the hazard was asked for)
                const auto& p = list[omit];
                const std::string what = "barrier " + std::to_string(omit) + " (before " + p.step + ", resource " + std::to_string(p.b.resource.index) + ", work " +
                                         std::to_string(p.b.from) + " -> " + std::to_string(p.b.to) + ")";
                const bool seen = seenRaw + seenOther > 0, redundant = !seen && covered(omit);
                Check(seen || redundant, "Khronos reports the planned " + what + " left out");
                omittedDetected += seen, omittedCovered += redundant;
                report.push_back(what + " left out: " + std::to_string(seenRaw) + " read-after-write and " + std::to_string(seenOther) + " other hazard reports" +
                                 (redundant ? " (covered: ordered by the other barriers of its batch and the chain before it)" : ""));
            }
            device.device.destroyImageView(tview);
        }
    }
    if (!corrupt) {
        Check(content.d.validation == 0, "no message of the validation layer");
        Check(intervals.size() == set.about.at("whole_frames").size() && links == displayed &&
              asyncRun + gaps == intervals.size() && imported + displayed == asyncRun, "display coverage");
        std::printf("M5 HDR: %u reference, %u repeat, %u separate submissions, %u texels each\n",
                    connectedFull, repeated, split, W*H);
        Check(displayed > 0 && connectedFull == displayed && repeated == displayed && split == displayed && omittedDetected + omittedCovered == omittedPlanned && omittedDetected > 0, "a connected display replay");
    } else report.push_back("CORRUPT=" + std::to_string(corrupt) + ": validation messages not judged (" + std::to_string(content.d.validation) + ")");
    for (const auto& r : report) std::printf("  %s\n", r.c_str());
    std::printf("overlay counts read from the recorded memory in %u intervals, by the pictures only in %u; raw edge words differing in B only: %u\n", overlaysByMemory,
                overlaysByPictures, rawEdgeB);
    std::printf("%s the display stage over %s: %zu intervals (%u not whole, %u without our Post 1 before them), %u async halves ours, %u displays connected byte for byte "
                "(T links %u), %u connected with Post 1 in the same command buffer, %u of %u planned barriers left out and reported (%u covered by their batch), "
                "%u refusals, %u controls, %u checks, %u failed\n",
                failed == 0 ? "PASS" : "FAIL with", argv[1], intervals.size(), gaps, imported, asyncRun, displayed, links, connectedFull, omittedDetected, omittedPlanned, omittedCovered,
                refusals, controls, checks, failed);
    std::fflush(stdout);
    std::_Exit(failed == 0 ? 0 : 1);
}
