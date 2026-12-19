// SPDX-License-Identifier: GPL-2.0-or-later
// Depth of field, Post 1 and Post 2 as the post stage's table decides them, without the game: post_stage DATASET (a recording made with
// TLG_SCENE_CAPTURE_POST=1). For every recorded interval:
//   - the interval's facts as the recording has them; where a decision depends on a version (the lit colour, the depth, the AA colour, the bloom)
//     the version comes from the recording's own pictures (snapshots around the late steps, the bloom chain's outputs), never from a texture name;
//   - the planner (native/post_live/plan.h) and the stage table (stage.h) are asked; every refusal it must give is asked too;
//   - the three async commands run in the table's order with the game's programs, each binding what the table names in each slot: x reads what y
//     made here, Post 1 what x made here. Post 2 reads the AA colour as recorded (an import) and the picture's bloom as recorded (the bloom stage's
//     output, linked byte for byte to its chain in the interval before). Every target starts as zeros, so each output proves it is written whole.
//     What the commands leave is held against what the game left, byte for byte;
//   - the lifetimes in the recording: T as Post 2 found it is what Post 1 left one interval before (and what AA read), T as Post 1 found it is what
//     Post 2 left and the display conversion read; nothing else wrote the two scratch targets between intervals;
//   - the interval declaration (PlanPostInterval) with the uses carried over from the interval before.
// Once per dataset the async half runs again as one connected command buffer with the planner's barriers (render_gpu/plan_barriers.h), and each
// barrier left out once has to be reported by the Khronos synchronization validation.
// Sensitivity controls (no verdict of their own unless stated): the picture's bloom replaced by this interval's (must change Post 2), the AA colour
// of the interval before (must change Post 2), the lit colour of the interval before (must change depth of field y), and, reported only, the fifth
// bloom level, the other motion texture and the fog picture.
// CORRUPT=1|2|4|8 (stage.h Fault): the table wrong on purpose; the run has to end in FAIL at the picture and nowhere else.
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include "dispatch.h"
#include "post_api.h"
#ifdef TLG_POST_LIBRARY
extern "C" { __thread void* runtime_fault_recover = nullptr; }
#endif
#include "render_gpu/plan_barriers.h"

namespace {
using dataset::u32, dataset::u64, dataset::u8, dataset::json;
namespace PO = Core::PostOwn;
using frame_passes::PostFacts, frame_passes::FinishFacts, frame_passes::PostPicture, frame_passes::NotKnown;
u32 checks = 0, failed = 0;
void Check(bool ok, const std::string& what) { ++checks; if (!ok) ++failed, std::printf("FAIL with %s\n", what.c_str()); }
void Picture(bool ok, const std::string& what) { ++checks; if (!ok) ++failed, std::printf("FAIL the picture, %s\n", what.c_str()); }
[[noreturn]] void End(const std::string& why) { std::printf("FAIL with %s\n", why.c_str()), std::fflush(stdout), std::_Exit(2); }
u64 Differing(const std::vector<u8>& a, const std::vector<u8>& b, u32 texel) {
    if (a.size() != b.size() || a.empty()) return std::max<u64>(std::max(a.size(), b.size()) / texel, 1);
    u64 n = 0;
    for (std::size_t i = 0; i < a.size(); i += texel) n += std::memcmp(a.data() + i, b.data() + i, std::min<std::size_t>(texel, a.size() - i)) != 0;
    return n;
}
constexpr u32 Hash(const std::string& program) { return static_cast<u32>(std::stoull(program, nullptr, 16)); }
constexpr u32 BloomY = 0x4a263042u;
struct Interval {
    u64 frame{};
    std::map<u32, const dataset::Dispatch*> of; ///< the four programs of the stage
    std::map<u32, const dataset::Dispatch*> bloom; ///< bloom y by the mip it writes (the chain's last step for that level)
    const json* late{};
};
PostPicture Pic(const json& x) {
    return {{x["size"][0].get<u32>(), x["size"][1].get<u32>(), x["format"].get<u32>(), x["depth"].get<u32>()}, x["texture"].get<u64>(), x["size"][2].get<u32>(), NotKnown};
}
std::string Snapshot(const json& late, const char* step) {
    const json& s = late["snapshots"][step];
    return s.is_array() && !s.empty() ? s[0]["piece"].get<std::string>() : std::string{};
}
std::string InputPiece(const json& late, const char* step, u64 texture) {
    const json& t = late["inputs"][step]["device"]["textures"];
    if (t.is_array()) for (const json& x : t) if (x["texture"].get<u64>() == texture) return x["piece"];
    return {};
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 2) return std::puts("post_stage DATASET"), 2;
    const u32 corrupt = std::getenv("CORRUPT") != nullptr ? static_cast<u32>(std::atoi(std::getenv("CORRUPT"))) : 0;
    const auto& api = LoadPostStages();
    dataset::Set set;
    if (const std::string why = set.Open(argv[1]); !why.empty()) End(why);
    if (!set.about.value("post_capture", false)) End("the recording was made without TLG_SCENE_CAPTURE_POST=1: no post verdict");
    dataset::Content content;
    content.d.Open(headless::Pick::Gpu, true, headless::Programs::Materials, true);
    const auto size = content.d.gpu.getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceSubgroupSizeControlProperties>().get<vk::PhysicalDeviceSubgroupSizeControlProperties>();
    const bool asks = size.maxSubgroupSize >= 64 && (size.requiredSubgroupSizeStages & vk::ShaderStageFlagBits::eCompute), always = size.minSubgroupSize == 64 && size.maxSubgroupSize == 64;
    dataset::Again again(set, content, asks || always ? 64 : 0, asks);
    const u64 burst = set.about.at("frames_a_burst").get<u64>();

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
    Check(!intervals.empty(), "intervals that hold the stage");
    // (an interval the recorder did not keep whole: all four programs and the bloom chain's four levels)
    const auto complete = [&](const Interval& in) { return in.of.size() == PO::Commands && in.bloom.size() == 4; };
    const u64 leftOut = set.about.at("dispatches").value("left_out", u64{0});
    const auto previous = [&](u64 frame) -> const Interval* {
        if (frame == 0 || frame / burst != (frame - 1) / burst) return nullptr;
        const auto it = intervals.find(frame - 1);
        return it == intervals.end() || !complete(it->second) ? nullptr : &it->second;
    };
    const auto next = [&](u64 frame) -> const Interval* {
        if ((frame + 1) / burst != frame / burst) return nullptr;
        const auto it = intervals.find(frame + 1);
        return it == intervals.end() ? nullptr : &it->second;
    };
    const auto bytesOf = [&](const json& x, const char* which) { return set.Bytes(dataset::Set::Of(x[which])); };
    const auto writtenOf = [](const dataset::Dispatch& d) -> const json& {
        for (const json& x : d.whole["images"]) if (x["written"].get<bool>()) return x;
        End("a dispatch of the stage that writes nothing");
    };
    // the bloom as Post 2 read it, with mips 0..3 from a chain's outputs (the same layout as the recorded five-level view)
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

    u32 blocks = 0, gaps = 0, asyncRun = 0, finishRun = 0, imported = 0, refusals = 0, intervalPlans = 0, carried = 0, links = 0, controls = 0;
    u32 batches = 0, omittedDetected = 0;
    u64 texels = 0;
    std::map<u64, std::vector<u8>> post1Made; // frame -> T as our Post 1 left it
    std::optional<render::FramePlan> lastInterval;
    u64 lastIntervalFrame = NotKnown;
    std::vector<std::string> report;
    std::string mip4First;
    u32 mip4Same = 0, mip4Zero = 0;
    for (auto& [frame, in] : intervals) {
        const std::string where = "frame " + std::to_string(frame);
        const auto at = [&](u32 step) -> const dataset::Dispatch* { const auto it = in.of.find(PO::Programs[step]); return it == in.of.end() ? nullptr : it->second; };
        const dataset::Dispatch *dy = at(PO::DofYStep), *dx = at(PO::DofXStep), *p1 = at(PO::Post1Step), *p2 = at(PO::Post2Step);
        if (!complete(in)) { // a gap of the recording (the recorder says it left dispatches out) is no verdict; anything else fails
            Check(leftOut > 0, where + ": the four programs of the stage and the bloom chain are not all whole");
            ++gaps;
            report.push_back(where + ": not whole in the recording (it left " + std::to_string(leftOut) + " dispatches out): no verdict, and the next interval's bloom is unproven");
            continue;
        }
        const json &yi = dy->whole["images"], &xi = dx->whole["images"], &i1 = p1->whole["images"], &i2 = p2->whole["images"];
        const json& late = *in.late;
        const Interval* before = previous(frame);
        const Interval* after = next(frame);

        // ---- the async half's facts
        PostFacts a;
        a.interval = frame;
        a.lit = Pic(yi[0]), a.depth = Pic(yi[1]), a.dofY = Pic(yi[2]), a.dofX = Pic(xi[2]), a.target = Pic(i1[0]), a.motion = Pic(i1[2]), a.fog = Pic(i1[4]);
        a.block = dy->bindings.at(0).address, a.blockBytes = dy->bindings.at(0).bytes;
        Check(dx->bindings.at(0).address == a.block && p1->bindings.at(0).address == a.block && dx->bindings.at(0).piece == dy->bindings.at(0).piece &&
                  p1->bindings.at(0).piece == dy->bindings.at(0).piece, where + ": one post block for the three async programs");
        Check(xi[1]["texture"] == yi[1]["texture"] && i1[3]["texture"] == yi[1]["texture"] && xi[1]["before"] == yi[1]["before"] && i1[3]["before"] == yi[1]["before"],
              where + ": one depth version for the three");
        // versions: the lit colour is the one S21 left in this interval; the depth the one the lighting (S20) saw in this interval
        if (yi[0]["before"].get<std::string>() == Snapshot(late, "after21") && Snapshot(late, "after21") == Snapshot(late, "before23")) a.lit.made = frame;
        if (const auto piece = InputPiece(late, "after20", a.depth.storage); !piece.empty() && piece == yi[1]["before"].get<std::string>()) a.depth.made = frame;
        Check(a.lit.made == frame, where + ": depth of field reads the colour lit in its own interval");
        Check(a.depth.made == frame, where + ": the depth read is the one the interval's lighting saw");
        for (const Interval* n : {before, after}) if (n && n->of.contains(PO::Programs[0])) {
            const u64 other = n->of.at(PO::Programs[0])->whole["images"][1]["texture"];
            if (other != a.depth.storage && !a.otherDepth) a.otherDepth = other;
        }
        Check(a.otherDepth != 0 || (!before && !after), where + ": the depth pair changes places");
        // ---- Post 2's facts (finishing the picture of the interval before)
        FinishFacts b;
        b.interval = frame, b.picture = frame == 0 ? NotKnown : frame - 1;
        b.colour = Pic(i2[1]), b.bloom = Pic(i2[2]), b.remap0 = Pic(i2[3]), b.remap1 = Pic(i2[4]), b.target = Pic(i2[0]);
        b.block = p2->bindings.at(0).address, b.blockBytes = p2->bindings.at(0).bytes;
        if (i2[1]["before"].get<std::string>() == Snapshot(late, "after24")) b.colour.made = frame;
        Check(b.colour.made == frame, where + ": Post 2 reads the AA output of its own interval");
        if (before) {
            const auto chain = bloomFrom(i2[2], *before);
            Check(chain.has_value(), where + ": the bloom chain of the interval before is recorded whole");
            if (chain && *chain == bytesOf(i2[2], "before")) b.bloom.made = frame - 1, ++links;
            Check(b.bloom.made == frame - 1, where + ": Post 2's bloom (mips 0..3) is byte for byte what the chain of the interval before left");
        } else ++imported; // (a burst's first interval: the bloom's producer ran before the recording)
        {   // the fifth level: written by nobody in the recording
            const json& part = i2[2]["parts"][4];
            const auto all = bytesOf(i2[2], "before");
            const std::vector<u8> level(all.begin() + static_cast<std::ptrdiff_t>(part[0].get<u64>()),
                                        all.begin() + static_cast<std::ptrdiff_t>(part[0].get<u64>() + u64{part[4]} * u64{part[5]} * 4));
            const std::string name = replay::NameOf(level).Text();
            if (mip4First.empty()) mip4First = name;
            mip4Same += name == mip4First;
            mip4Zero += std::all_of(level.begin(), level.end(), [](u8 v) { return v == 0; });
        }
        // ---- the lifetimes in the recording
        Check(i1[0]["before"] == i2[0]["after"] && Snapshot(late, "hdrRead") == i2[0]["after"].get<std::string>(),
              where + ": T as Post 1 found it is what Post 2 left and what the display conversion read");
        if (before && before->of.contains(PO::Programs[PO::Post1Step])) {
            const json& t = before->of.at(PO::Programs[PO::Post1Step])->whole["images"][0];
            const bool aa = InputPiece(late, "after24", b.target.storage) == t["after"].get<std::string>() && Snapshot(late, "before24") == t["after"].get<std::string>();
            Check(i2[0]["before"] == t["after"] && aa, where + ": T as AA and Post 2 found it is what Post 1 left one interval before");
            if (const auto m = post1Made.find(frame - 1); m != post1Made.end()) {
                const bool same = m->second == bytesOf(i2[0], "before");
                Picture(same, where + ": T as Post 2 found it is byte for byte our Post 1's of the interval before"), links += same;
            }
            const json& oy = before->of.at(PO::Programs[0])->whole["images"][2];
            const json& ox = before->of.at(PO::Programs[1])->whole["images"][2];
            Check(yi[2]["before"] == oy["after"] && xi[2]["before"] == ox["after"], where + ": nothing else wrote the two scratch targets since the interval before");
        }
        Check(xi[0]["before"] == yi[2]["after"] && i1[1]["before"] == xi[2]["after"], where + ": x reads what y wrote, Post 1 what x wrote (recorded)");
        if (before && before->of.contains(PO::Programs[PO::Post1Step])) {
            // the constants: Post 2's block (the graphics context's own range) is the picture's, the block the async half of the interval
            // before used, but for word 99 (a value of its own each pass); it is not this interval's
            const auto words = [&](const dataset::Dispatch& d) { return set.Bytes(d.bindings.at(0).piece); };
            const auto mine = words(*p2), picture = words(*before->of.at(PO::Programs[PO::Post1Step])), current = words(*p1);
            std::vector<u32> differ, differNow;
            for (u32 w = 0; w * 4 + 4 <= std::min(mine.size(), picture.size()); w++) {
                if (std::memcmp(&mine[w * 4], &picture[w * 4], 4) != 0) differ.push_back(w);
                if (std::memcmp(&mine[w * 4], &current[w * 4], 4) != 0) differNow.push_back(w);
            }
            Check(mine.size() == 608 && picture.size() == 608 && differ == std::vector<u32>{99} && differNow.size() > 1,
                  where + ": Post 2's constants are its picture's (the async block of the interval before but for word 99), " + std::to_string(differ.size()) +
                      " words differ from the picture's, " + std::to_string(differNow.size()) + " from this interval's");
            blocks += differ == std::vector<u32>{99};
        }
        if (i2[0]["after"].get<std::string>() != Snapshot(late, "ui28") || Snapshot(late, "before26") != i2[0]["after"].get<std::string>())
            report.push_back(where + ": the late draws changed T between Post 2 and the display conversion");

        // ---- the planner, the table and its refusals
        const char* why = nullptr;
        const auto sa = api.async(a, why, corrupt & 7);
        if (!sa) { Check(false, where + ": the async half plans nothing: " + std::string(why ? why : "?")); continue; }
        const auto sb = api.finish(b, why, corrupt & 8);
        if (!sb && before) Check(false, where + ": Post 2 plans nothing: " + std::string(why ? why : "?"));
        if (!sb && !before) Check(why && std::string(why) == (frame == 0 ? "not_the_next_interval" : "bloom_not_of_the_picture"), where + ": Post 2 after no recorded interval is refused for its unproven bloom");
        if (sb && !before) Check(false, where + ": Post 2 planned without a recorded producer of its bloom");
        if (corrupt == 0) {
            const auto refusedA = [&](auto change, const char* expected) {
                PostFacts g = a;
                change(g);
                const char* text = nullptr;
                const bool ok = !api.async(g, text, 0) && text && std::string{text} == expected;
                Check(ok, where + ": async refuses " + expected + ", says " + (text ? text : "nothing")), refusals += ok;
            };
            refusedA([&](PostFacts& g) { g.lit.made = frame - 1; }, "lit_not_this_interval");
            refusedA([&](PostFacts& g) { g.depth.storage = g.otherDepth ? g.otherDepth : g.depth.storage; g.depth.made = frame - 1; }, "depth_not_this_interval");
            refusedA([](PostFacts& g) { g.dofX.storage = g.dofY.storage; }, "targets_share_storage");
            refusedA([](PostFacts& g) { g.target.storage = g.lit.storage; }, "target_is_an_input");
            refusedA([](PostFacts& g) { g.fog.shape.width *= 2; }, "shape_without_a_rule");
            refusedA([](PostFacts& g) { g.blockBytes = 16; }, "block_size");
            if (sb) {
                const auto refusedB = [&](auto change, const char* expected) {
                    FinishFacts g = b;
                    change(g);
                    const char* text = nullptr;
                    const bool ok = !api.finish(g, text, 0) && text && std::string{text} == expected;
                    Check(ok, where + ": Post 2 refuses " + expected + ", says " + (text ? text : "nothing")), refusals += ok;
                };
                refusedB([&](FinishFacts& g) { g.bloom.made = frame; }, "bloom_not_of_the_picture");
                refusedB([&](FinishFacts& g) { g.colour.made = frame - 1; }, "colour_not_this_interval");
                refusedB([](FinishFacts& g) { g.target.storage = g.colour.storage; }, "target_is_an_input");
                refusedB([](FinishFacts& g) { g.bloom.levels = 4; }, "shape_without_a_rule");
            }
        }
        // ---- the interval declaration, with what the interval before left
        if (sb && corrupt == 0) {
            const bool chained = lastInterval && lastIntervalFrame + 1 == frame;
            const auto plan = api.interval(a, b, why, chained ? lastInterval->after : render::Carried{}, {});
            Check(plan.has_value(), where + ": the interval plans: " + std::string(why ? why : ""));
            if (plan) {
                ++intervalPlans;
                if (chained) {
                    const auto& s = plan->frame.steps[frame_passes::IntervalAa];
                    const bool waits = std::ranges::any_of(s.before, [](const render::PlannedBarrier& x) { return x.resource == frame_passes::post_detail::KeyOf(frame_passes::post_detail::Target); });
                    Check(waits, where + ": AA waits for the interval before's Post 1"), carried += waits;
                }
                lastInterval = plan->frame, lastIntervalFrame = frame;
            }
        }

        // ---- the commands, from the table
        std::map<u64, json> byTexture;
        for (const Interval* n : {static_cast<const Interval*>(&in), before, after}) if (n) for (const auto& [h, d] : n->of) for (const json& x : d->whole["images"]) byTexture.try_emplace(x["texture"].get<u64>(), x);
        std::map<u64, std::vector<u8>> made;
        dataset::Again::Chain chain;
        const auto run = [&](const PO::Command& c, const dataset::Dispatch& rec, const PostFacts* fa, const FinishFacts* fb, const std::map<u64, std::vector<u8>>& supply,
                             dataset::Again::Chain* into) -> std::optional<dataset::Again::Outcome> {
            const std::string name = where + " " + PO::Names[c.step];
            dataset::Dispatch d = rec;
            d.groups = c.groups;
            dataset::Change change{.blank_targets = true, .scrub_written = true};
            json& images = d.whole["images"];
            for (std::size_t i = 0; i < images.size(); ++i) {
                const u32 slot = PO::SlotOf(c.program, static_cast<u32>(i));
                const PO::Role role = slot == 100 ? c.uav : slot < 8 ? c.srvs[slot] : PO::Role::None;
                const u64 want = PO::StorageOf(fa, fb, role);
                const u64 recorded = images[i]["texture"].get<u64>();
                const bool written = images[i]["written"].get<bool>();
                if (want == 0) { Check(false, name + ": the table gives nothing in slot " + std::to_string(slot) + " the program reads"); return {}; }
                if (want != recorded) { // (only a spoiled table binds another picture than the game did)
                    const auto it = byTexture.find(want);
                    if (it == byTexture.end() || written) { Check(false, name + ": the table binds a picture the recording does not hold in slot " + std::to_string(slot)); return {}; }
                    json other = it->second;
                    other["written"] = false;
                    images[i] = other;
                }
                if (written) continue;
                if (const auto s = supply.find(want); s != supply.end()) change.textures[want] = s->second;
                else if (const auto m = made.find(want); m != made.end()) change.textures[want] = m->second;
                else if (role == PO::Role::DofY || role == PO::Role::DofX) { Check(false, name + ": reads a product nothing made yet"); return {}; }
            }
            auto out = again.Run(d, change, into);
            if (!out.refused.empty()) { Check(false, name + " could not be run: " + out.refused); return {}; }
            texels += out.texels;
            return out;
        };
        const auto held = [&](const char* name, const dataset::Dispatch& rec, const std::vector<u8>& ours) {
            const u64 n = Differing(ours, bytesOf(writtenOf(rec), "after"), 4);
            Picture(n == 0, where + ", " + name + ": " + std::to_string(n) + " texels are not the game's");
            return n;
        };
        const std::array<const dataset::Dispatch*, 3> recs{dy, dx, p1};
        bool asyncOk = true;
        for (u32 n = 0; n < 3; n++) {
            const PO::Command& c = sa->commands[n];
            Check(c.step == n && c.program == Hash(recs[n]->program), where + ": the commands in the game's order");
            const auto out = run(c, *recs[n], &a, nullptr, {}, corrupt == 0 && batches == 0 ? &chain : nullptr);
            if (!out) { asyncOk = false; break; }
            const u64 target = PO::StorageOf(&a, nullptr, c.uav);
            made[target] = out->left.at(target);
            asyncOk &= held(PO::Names[n], *recs[n], made[target]) == 0;
        }
        if (asyncOk) ++asyncRun, post1Made[frame] = made[a.target.storage];
        // Post 2
        if (sb) {
            std::map<u64, std::vector<u8>> supplied;
            if (const char* path = std::getenv("TLG_TEST_BLOOM_DIR")) {
                // Consume only the previous chain's output. Poison all other levels.
                auto& bytes = supplied[b.bloom.storage];
                bytes.resize(bytesOf(i2[2], "before").size(), 0xad);
                const auto& mip = i2[2].at("parts").at(0);
                const auto n = mip[4].get<u64>() * mip[5].get<u64>() * 4;
                if (mip[0] != 0 || !n || n > bytes.size()) End("unexpected bloom level size");
                std::ifstream file(std::string(path) + "/" + std::to_string(b.picture), std::ios::binary);
                if (!file.read(reinterpret_cast<char*>(bytes.data()), n) || file.peek() != EOF) End("missing or wrong-size bloom output");
            }
            const auto out = run(sb->command, *p2, nullptr, &b, supplied, nullptr);
            if (out) {
                const auto& t = out->left.at(b.target.storage);
                if (held("post 2", *p2, t) == 0) ++finishRun;
                Picture(replay::NameOf(t).Text() == Snapshot(late, "hdrRead"), where + ", post 2: our T is what the display conversion read");
                if (corrupt == 0) {
                    // sensitivity: this interval's bloom (its chain runs after Post 2), the AA colour of the interval before, the fifth level
                    if (const auto own = bloomFrom(i2[2], in)) {
                        const auto o = run(sb->command, *p2, nullptr, &b, {{b.bloom.storage, *own}}, nullptr);
                        const u64 n = o ? Differing(o->left.at(b.target.storage), t, 4) : 0;
                        Check(n > 0, where + ": Post 2 with this interval's bloom changes the picture"), controls += n > 0;
                        if (n) report.push_back(where + ": this interval's bloom instead of the picture's: " + std::to_string(n) + " texels of Post 2 differ");
                    }
                    if (before && before->of.contains(PO::Programs[PO::Post2Step])) {
                        const auto old = bytesOf(before->of.at(PO::Programs[PO::Post2Step])->whole["images"][1], "before");
                        const auto o = run(sb->command, *p2, nullptr, &b, {{b.colour.storage, old}}, nullptr);
                        const u64 n = o ? Differing(o->left.at(b.target.storage), t, 4) : 0;
                        Check(n > 0, where + ": Post 2 with the AA colour of the interval before changes the picture"), controls += n > 0;
                    }
                    for (const u8 fill : {u8{0}, u8{0x40}}) {
                        auto bloom = bytesOf(i2[2], "before");
                        const json& part = i2[2]["parts"][4];
                        std::fill_n(bloom.begin() + static_cast<std::ptrdiff_t>(part[0].get<u64>()), u64{part[4]} * u64{part[5]} * 4, fill);
                        const auto o = run(sb->command, *p2, nullptr, &b, {{b.bloom.storage, bloom}}, nullptr);
                        const u64 n = o ? Differing(o->left.at(b.target.storage), t, 4) : ~0ull;
                        report.push_back(where + ": the fifth bloom level filled with " + std::to_string(fill) + ": " + std::to_string(n) + " texels of Post 2 differ");
                    }
                }
            }
        }
        if (corrupt == 0 && asyncOk) {
            if (before && before->of.contains(PO::Programs[0])) { // the lit colour of the interval before must change depth of field y
                const auto old = bytesOf(before->of.at(PO::Programs[0])->whole["images"][0], "before");
                const auto o = run(sa->commands[0], *dy, &a, nullptr, {{a.lit.storage, old}}, nullptr);
                const u64 n = o ? Differing(o->left.at(a.dofY.storage), made[a.dofY.storage], 4) : 0;
                Check(n > 0, where + ": depth of field with the lit colour of the interval before changes its output"), controls += n > 0;
            }
            for (const Interval* n : {before, after}) if (n && n->of.contains(PO::Programs[PO::Post1Step])) { // the other motion texture of the pair (report)
                const json& m = n->of.at(PO::Programs[PO::Post1Step])->whole["images"][2];
                if (m["texture"].get<u64>() == a.motion.storage) continue;
                const auto o = run(sa->commands[2], *p1, &a, nullptr, {{a.motion.storage, bytesOf(m, "before")}}, nullptr);
                report.push_back(where + ": Post 1 with the motion of frame " + std::to_string(n->frame) + ": " +
                                 std::to_string(o ? Differing(o->left.at(a.target.storage), made[a.target.storage], 4) : ~0ull) + " texels differ");
                break;
            }
            const auto o = run(sa->commands[2], *p1, &a, nullptr, {{a.fog.storage, std::vector<u8>(bytesOf(i1[4], "before").size(), 0)}}, nullptr);
            report.push_back(where + ": Post 1 with a black fog picture: " + std::to_string(o ? Differing(o->left.at(a.target.storage), made[a.target.storage], 4) : ~0ull) + " texels differ");
        }

        // ---- once: the async half as one command buffer with the planner's barriers, and each barrier left out
        if (corrupt == 0 && asyncOk && batches == 0) {
            if (chain.commands.size() != 3 || chain.products.size() != 3) End("incomplete connected chain");
            const auto home = [&](render::Key k) {
                using namespace frame_passes::post_detail;
                const u64 storage = k == KeyOf(YScratch) ? a.dofY.storage : k == KeyOf(XScratch) ? a.dofX.storage : k == KeyOf(Target) ? a.target.storage : 0;
                if (!chain.products.contains(storage)) End("a planned barrier on a resource the chain does not make");
                return render::gpu::Home{.image = chain.products.at(storage), .aspect = vk::ImageAspectFlagBits::eColor};
            };
            const auto& steps = sa->plan.frame.steps;
            u32 planned = 0;
            for (const auto& s : steps) planned += static_cast<u32>(s.before.size());
            Check(planned >= 2, "the planner orders the chain with barriers");
            auto& device = content.d;
            const auto record = [&](vk::CommandBuffer cb, int omit) {
                headless::Device::Everything(cb);
                for (auto [id, image] : chain.products)
                    cb.clearColorImage(image, vk::ImageLayout::eGeneral, vk::ClearColorValue{}, vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1});
                headless::Device::Everything(cb);
                int k = 0;
                for (u32 i = 0; i < 3; i++) {
                    render::gpu::BarrierBatch batch;
                    for (const auto& x : steps[i].before) if (k++ != omit) batch.Add(x, home);
                    batch.Record(cb);
                    chain.commands[i](cb);
                }
            };
            device.Run([&](vk::CommandBuffer cb) { record(cb, -1); headless::Device::Everything(cb); });
            for (u32 i = 0; i < 3; i++) {
                const json& x = writtenOf(*recs[i]);
                Picture(again.Read(chain.products.at(x["texture"].get<u64>()), x) == bytesOf(x, "after"), where + " connected " + PO::Names[i]);
            }
            for (int omit = 0; omit < static_cast<int>(planned); omit++) {
                const int start = device.readAfterWrite;
                device.expectReadAfterWrite = true;
                device.Rehearse([&](vk::CommandBuffer cb) { record(cb, omit); });
                device.expectReadAfterWrite = false;
                const bool seen = device.readAfterWrite > start;
                Check(seen, "Khronos reports the planned barrier " + std::to_string(omit) + " left out"), omittedDetected += seen;
            }
            ++batches;
        }
    }
#ifdef TLG_POST_LIBRARY
    if (!corrupt) Check(std::getenv("TLG_TEST_BLOOM_DIR") && asyncRun == 6 && finishRun == 5 && intervalPlans == 5 && links == 10 &&
                        omittedDetected == 2, "incomplete connected post replay");
#endif
    Check(content.d.validation == 0, "no message of the validation layer");
    for (const auto& r : report) std::printf("  %s\n", r.c_str());
    std::printf("fifth bloom level: the same in %u of %zu intervals, all zero in %u\n", mip4Same, intervals.size(), mip4Zero);
    std::printf("constants: Post 2's block is its picture's in %u intervals\n", blocks);
    if (!corrupt) std::printf("connected post: %u command buffer, %u planned barriers left out and reported\n", batches, omittedDetected);
    std::printf("%s the post stage over %s: %zu intervals (%u not whole in the recording), %u async halves and %u Post 2 byte for byte the game's (targets started as zeros), %u Post 2 refused "
                "for a bloom of no recorded producer (after no recorded interval), %llu texels, %u links, %u interval plans (%u with the carried wait), %u refusals, %u controls, %u checks, %u failed\n",
                failed == 0 ? "PASS" : "FAIL with", argv[1], intervals.size(), gaps, asyncRun, finishRun, imported, static_cast<unsigned long long>(texels), links, intervalPlans,
                carried, refusals, controls, checks, failed);
    std::fflush(stdout);
    std::_Exit(failed == 0 ? 0 : 1);
}
