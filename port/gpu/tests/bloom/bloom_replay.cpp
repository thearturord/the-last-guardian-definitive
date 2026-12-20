// SPDX-License-Identifier: GPL-2.0-or-later
// The bloom stage of native/bloom/plan.h over a recording, with the game's own programs: bloom_replay DATASET
// For every recorded interval that holds the twelve bloom dispatches whole:
//   1. the planner plans the stage from the interval's facts (shapes, levels, storage);
//   2. each command of the table runs in the table's order with OUR 16-byte block (built from the table: the output level's size and the
//      levels it samples), targets started as zeros, and every input pyramid holding only what the table says the program samples:
//      the level must come from this run. Missing levels are poisoned. Every other level is scrambled. Each level made is held against the game's, byte for byte;
//   3. across the frame mark: the bloom made here is what the next interval's Post 2 read (levels 0..3), byte for byte.
// Then, once (CORRUPT unset): which levels each program really samples, by scrambling one level of one input at a time with all else as
// recorded, for the twelve dispatches of one interval and for every Post 2.
// CORRUPT=1|2|4 (plan.h Fault): the table wrong on purpose; has to end with FAIL at the picture.
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include "scene_replay/dispatch.h"
#include "scene_replay/post_api.h"
#include "m5/published.h"
extern "C" { __thread void* runtime_fault_recover = nullptr; }
namespace {
using dataset::u32, dataset::u64, dataset::u8, dataset::json;
u32 checks = 0, failed = 0;
void Check(bool ok, const std::string& what) { ++checks; if (!ok) ++failed, std::printf("FAIL with %s\n", what.c_str()); }
void Picture(bool ok, const std::string& what) { ++checks; if (!ok) ++failed, std::printf("FAIL the picture, %s\n", what.c_str()); }
[[noreturn]] void End(const std::string& why) { std::printf("FAIL with %s\n", why.c_str()), std::fflush(stdout), std::_Exit(2); }
constexpr u64 PostTwo = 0xcc9d059f;
u64 Differing(const std::vector<u8>& a, const std::vector<u8>& b) {
    if (a.size() != b.size() || a.empty()) return std::max<u64>(std::max(a.size(), b.size()) / 4, 1);
    u64 n = 0;
    for (std::size_t i = 0; i < a.size(); i += 4) n += std::memcmp(a.data() + i, b.data() + i, 4) != 0;
    return n;
}
/// A level's place in a kept view's bytes: parts are [start, aspect, mip, layer, width, height, depth], one per level of the view
std::pair<std::size_t, std::size_t> LevelOf(const json& view, u32 level) {
    for (const json& p : view.at("parts")) {
        if (p.at(2).get<u32>() + view.at("base_mip").get<u32>() == level) return {p.at(0).get<std::size_t>(), p.at(4).get<std::size_t>() * p.at(5).get<std::size_t>() * 4};
    }
    return {0, 0};
}
void Scramble(std::vector<u8>& bytes, std::size_t at, std::size_t n, u32 seed) {
    for (std::size_t i = 0; i < n && at + i < bytes.size(); ++i) seed = seed * 1664525u + 1013904223u, bytes[at + i] = static_cast<u8>(seed >> 24);
}
std::vector<u8> Block(const std::array<u32, 4>& words) {
    std::vector<u8> b(16);
    std::memcpy(b.data(), words.data(), 16);
    return b;
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 2) return std::puts("bloom_replay DATASET"), 2;
    const u32 corrupt = std::getenv("CORRUPT") != nullptr ? static_cast<u32>(std::atoi(std::getenv("CORRUPT"))) : 0;
    const auto& api = LoadPostStages();
    dataset::Set set;
    if (const std::string why = set.Open(argv[1]); !why.empty()) End(why);
    dataset::Content content;
    content.d.Open(headless::Pick::Gpu, true, headless::Programs::Materials);
    const auto size = content.d.gpu.getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceSubgroupSizeControlProperties>().get<vk::PhysicalDeviceSubgroupSizeControlProperties>();
    const bool asks = size.maxSubgroupSize >= 64 && (size.requiredSubgroupSizeStages & vk::ShaderStageFlagBits::eCompute), always = size.minSubgroupSize == 64 && size.maxSubgroupSize == 64;
    dataset::Again again(set, content, asks || always ? 64 : 0, asks);

    std::map<u64, std::vector<const dataset::Dispatch*>> chains;
    std::map<u64, const dataset::Dispatch*> posts;
    for (const dataset::Dispatch& d : set.whole) {
        const u64 hash = std::stoull(d.program, nullptr, 16) & 0xffffffffull;
        const u64 frame = d.whole.at("frame").get<u64>();
        if (hash == bloom::Bright || hash == bloom::BlurX || hash == bloom::BlurY || hash == bloom::Add) chains[frame].push_back(&d);
        if (hash == PostTwo) Check(posts.emplace(frame, &d).second, "one Post 2 an interval");
    }
    std::erase_if(chains, [](const auto& c) { return c.second.size() != bloom::Steps; });
    if (chains.empty()) End("no interval holds the twelve bloom dispatches whole (a recording with TLG_SCENE_CAPTURE_POST=1)");
    u32 ran = 0, levels = 0, carried = 0, constants_ours = 0;
    u64 texels = 0;
    std::string bright_words;
    std::map<u64, std::map<u32, std::vector<u8>>> blooms; // frame -> level -> the bloom made here
    for (auto& [frame, list] : chains) {
        std::sort(list.begin(), list.end(), [](auto* a, auto* b) { return a->order < b->order; });
        const std::string where = "frame " + std::to_string(frame);
        const auto width=set.about.at("frames_a_burst").get<u64>();
        if(!width)End("empty burst");
        const bool matched=m5_test::Active() && (frame+1)%width;
        const auto prog = [](const dataset::Dispatch* d) { return std::stoull(d->program, nullptr, 16) & 0xffffffffull; };
        const auto written = [](const dataset::Dispatch* d) -> const json& {
            for (const json& x : d->whole.at("images")) if (x.at("written").get<bool>()) return x;
            throw std::runtime_error("a dispatch that writes nothing");
        };
        // the recorded dispatch of each (program, level written)
        std::map<std::pair<u64, u32>, const dataset::Dispatch*> by;
        for (auto* d : list) by[{prog(d), written(d).at("base_mip").get<u32>()}] = d;
        const dataset::Dispatch* bright = by.at({bloom::Bright, 0});
        // facts
        bloom::Facts f;
        const auto picture = [&](const json& x, u32 mips) { return bloom::Facts::Picture{{x["size"][0], x["size"][1], x["format"], x["depth"]}, mips, x["texture"].get<u64>()}; };
        const json& bi = bright->whole.at("images");
        const auto tex = [&](bloom::Tex t) -> bloom::Facts::Picture& { return f.tex[static_cast<u32>(t)]; };
        tex(bloom::Tex::Input2) = picture(bi[0], 1), tex(bloom::Tex::Scene) = picture(bi[1], 1), tex(bloom::Tex::Params) = picture(bi[2], 1);
        // a pyramid's shape: its five-level views as the blurs and adds read them
        std::map<u64, json> pyramids;
        for (auto* d : list) for (const json& x : d->whole.at("images")) if (!x.at("written").get<bool>() && x.at("parts").size() > 1) pyramids.try_emplace(x.at("texture").get<u64>(), x);
        const auto pyramid = [&](u64 texture) { const auto it = pyramids.find(texture); return it != pyramids.end() ? picture(it->second, static_cast<u32>(it->second.at("parts").size())) : bloom::Facts::Picture{}; };
        tex(bloom::Tex::B) = pyramid(bi[3].at("texture").get<u64>());
        tex(bloom::Tex::X) = pyramid(written(by.at({bloom::BlurX, 0})).at("texture").get<u64>());
        tex(bloom::Tex::A) = pyramid(written(by.at({bloom::Add, 0})).at("texture").get<u64>());
        tex(bloom::Tex::Y) = pyramid(written(by.at({bloom::BlurY, 0})).at("texture").get<u64>());
        f.brightBytes = {bright->bindings.at(0).bytes, bright->bindings.at(1).bytes};
        u32 k = 0;
        for (auto* d : list) if (d != bright && k < f.blurBytes.size()) f.blurBytes[k++] = d->bindings.at(0).bytes;
        const char* why = nullptr;
        const auto plan = api.pyramid(f, why, corrupt, {}, false);
        if (!plan) { Check(false, where + ": the planner plans no stage from the recording's facts: " + (why ? why : "?")); continue; }
        const auto storage = [&](bloom::Tex t) { return tex(t).storage; };
        std::map<std::pair<u64, u32>, std::vector<u8>> made; // (texture, level) -> what this run made
        for (const bloom::Step& s : plan->steps) {
            if (s.program == 0) continue;
            const std::string name = where + " " + bloom::TexNames[static_cast<u32>(s.out)] + " mip " + std::to_string(s.out_mip) +
                                     (s.program == bloom::Add ? " (add)" : s.program == bloom::BlurX ? " (blur x)" : s.program == bloom::BlurY ? " (blur y)" : " (bright pass)");
            const auto it = by.find({s.program, s.out_mip});
            if (it == by.end()) { Check(false, name + ": the recording has no such dispatch"); continue; }
            dataset::Dispatch d = *it->second;
            d.groups = s.groups;
            Check(it->second->groups == s.groups, name + ": the table's groups are the game's");
            // our block against the game's (the bright pass: its Width and Height; its two level words are not read, KB used = 0)
            const std::vector<u8> ours = Block(s.constants), theirs = set.Bytes(d.bindings.at(0).piece);
            const bool same = s.program == bloom::Bright ? std::equal(ours.begin(), ours.begin() + 8, theirs.begin()) : ours == theirs;
            if (corrupt == 0) Check(same, name + ": our 16-byte block is the game's");
            if (s.program == bloom::Bright && theirs.size() >= 16) {
                u32 w[4];
                std::memcpy(w, theirs.data(), 16);
                bright_words = std::to_string(w[0]) + " " + std::to_string(w[1]) + " " + std::to_string(w[2]) + " " + std::to_string(w[3]);
            }
            constants_ours += same ? 1 : 0;
            if (std::getenv("BLOOM_WORDS") != nullptr && frame == chains.begin()->first && theirs.size() >= 16) { // (diagnostics: the game's words beside ours)
                u32 w[4];
                std::memcpy(w, theirs.data(), 16);
                std::printf("words %s: game %u %u %u %u, ours %u %u %u %u\n", name.c_str(), w[0], w[1], w[2], w[3], s.constants[0], s.constants[1], s.constants[2], s.constants[3]);
            }
            dataset::Change change{.blank_targets = true, .scrub_written = true};
            change.buffers[0] = ours;
            json& images = d.whole["images"];
            std::map<u64, std::pair<bloom::Tex, u32>> outs; // the written view's texture -> (texture role, level)
            if (s.program == bloom::Bright) {
                if(matched)change.textures[storage(bloom::Tex::Scene)]=m5_test::Read(frame,"matched",320*180*4);
                constexpr std::array<u32,3> slots{4,0,2};
                const auto views = bloom::SlotsOf(s);
                for (u32 i = 0; i < slots.size(); ++i) {
                    const auto role = views.srv[slots[i]];
                    Check(s.reads[i].first == role && images.at(i).at("texture") == storage(role),
                          name + ": bright input assigned to the wrong game slot");
                }
                // four one-level views of one texture: each gets its own scratch name (the replay keeps one image per written texture)
                u64 scratch = ~u64{0};
                for (u32 i = 3; i < 7; ++i) {
                    Check(images[i].at("written").get<bool>() && images[i].at("base_mip").get<u32>() == i - 3, name + ": four levels written in order");
                    images[i]["texture"] = scratch;
                    outs[scratch--] = {bloom::Tex::B, i - 3};
                }
            } else {
                u32 r = 0;
                for (json& x : images) {
                    if (x.at("written").get<bool>()) { outs[x.at("texture").get<u64>()] = {s.out, s.out_mip}; continue; }
                    if (r >= s.read_count) { Check(false, name + ": the program reads more than the table names"); break; }
                    const auto [role, level] = s.reads[r++];
                    const u64 want = storage(role);
                    if (x.at("texture").get<u64>() != want) { // (the table binds another pyramid: only a spoiled table does)
                        const auto p = pyramids.find(want);
                        if (p == pyramids.end()) { Check(false, name + ": the table binds a pyramid the recording does not hold"); break; }
                        x = p->second;
                    }
                    // only the level the program samples, the rest scrambled
                    std::vector<u8> bytes = set.Bytes(dataset::Set::Of(x.at("before")));
                    for (const json& p : x.at("parts")) Scramble(bytes, p.at(0).get<std::size_t>(), p.at(4).get<std::size_t>() * p.at(5).get<std::size_t>() * 4, 0x5eed0000u + r);
                    const auto [at, n] = LevelOf(x, level);
                    if (n == 0) { Check(false, name + ": the view has no level " + std::to_string(level)); break; }
                    const auto m = made.find({want, level});
                    if (m != made.end()) {
                        Check(m->second.size() == n, name + ": a level of the size made");
                        std::copy(m->second.begin(), m->second.end(), bytes.begin() + static_cast<std::ptrdiff_t>(at));
                    } else if (!corrupt) End("missing level from an earlier bloom dispatch");
                    // Spoiled chains keep the scrambled bytes. Never repair with the game's output.
                    change.textures[want] = std::move(bytes);
                }
            }
            const auto out = again.Run(d, change);
            if (!out.refused.empty()) { Check(false, name + " could not be run: " + out.refused); continue; }
            ++ran, texels += out.texels;
            for (const auto& [texture, bytes] : out.left) {
                const auto o = outs.find(texture);
                if (o == outs.end()) continue;
                made[{storage(o->second.first), o->second.second}] = bytes;
            }
        }
        // every level made, against the game's
        for (auto* d : list) {
            for (const json& x : d->whole.at("images")) {
                if (!x.at("written").get<bool>()) continue;
                const u64 texture = x.at("texture").get<u64>();
                const u32 level = x.at("base_mip").get<u32>();
                const auto m = made.find({texture, level});
                auto expected=set.Bytes(dataset::Set::Of(x.at("after")));
                if(matched)expected=m5_test::Read(frame,m5_test::Mip(std::stoull(d->program,nullptr,16),level),expected.size());
                const u64 n = m == made.end() ? 1 : Differing(m->second, expected);
                const auto role = texture == storage(bloom::Tex::B) ? "bright" : texture == storage(bloom::Tex::X) ? "blur x" : texture == storage(bloom::Tex::A) ? "add" : "bloom";
                Picture(n == 0, where + ", " + role + " mip " + std::to_string(level) + (m == made.end() ? ": not made" : ": " + std::to_string(n) + " texels are not the game's"));
                ++levels;
            }
        }
        for (u32 m = 0; m < 4; ++m) if (const auto it = made.find({storage(bloom::Tex::Y), m}); it != made.end()) blooms[frame][m] = it->second;
    }
    const u64 burst = set.about.at("frames_a_burst").get<u64>();
    if (!burst) End("invalid burst length");
    // across the frame mark: the next interval's Post 2 reads the bloom made here
    for (const auto& [frame, levels_made] : blooms) {
        // Frame indices are dense even when the recorder skipped intervening game frames.
        if (frame / burst != (frame + 1) / burst) continue;
        const auto post = posts.find(frame + 1);
        if (post == posts.end()) continue;
        const json& images = post->second->whole.at("images");
        const json* view = nullptr;
        for (const json& x : images) if (!x.at("written").get<bool>() && x.at("parts").size() == 5) view = &x;
        if (view == nullptr) { Check(false, "Post 2 of frame " + std::to_string(frame + 1) + " reads no five-level view"); continue; }
        auto read = set.Bytes(dataset::Set::Of(view->at("before")));
        if(m5_test::Active())read=m5_test::Read(frame,"bloom",read.size());
        for (const auto& [m, bytes] : levels_made) {
            const auto [at, n] = LevelOf(*view, m);
            const bool same = n == bytes.size() && std::equal(bytes.begin(), bytes.end(), read.begin() + static_cast<std::ptrdiff_t>(at));
            Picture(same, "frame " + std::to_string(frame + 1) + ": Post 2 read bloom mip " + std::to_string(m) + (same ? "" : " other than the bloom made in frame " + std::to_string(frame)));
        }
        if (const char* path = std::getenv("TLG_TEST_BLOOM_DIR")) {
            const auto& base = levels_made.at(0);
            std::ofstream file(std::string(path) + "/" + std::to_string(frame), std::ios::binary);
            file.write(reinterpret_cast<const char*>(base.data()), base.size());
            file.close();
            if (!file) End("cannot carry bloom to Post 2");
        }
        ++carried;
    }
    // which levels the programs sample (once, with everything else as recorded)
    std::string matrix;
    if (corrupt == 0) {
        const auto sampled = [&](const dataset::Dispatch& d0) {
            std::string text;
            const json& images = d0.whole.at("images");
            for (std::size_t i = 0; i < images.size(); ++i) {
                const json& x = images[i];
                if (x.at("written").get<bool>() || x.at("parts").size() < 2) continue;
                std::vector<u32> read;
                for (const json& p : x.at("parts")) {
                    const u32 level = p.at(2).get<u32>() + x.at("base_mip").get<u32>();
                    dataset::Dispatch d = d0;
                    dataset::Change change;
                    std::vector<u8> bytes = set.Bytes(dataset::Set::Of(x.at("before")));
                    Scramble(bytes, p.at(0).get<std::size_t>(), p.at(4).get<std::size_t>() * p.at(5).get<std::size_t>() * 4, 0xabcd0000u + level);
                    change.textures[x.at("texture").get<u64>()] = std::move(bytes);
                    if ((std::stoull(d.program, nullptr, 16) & 0xffffffffull) == bloom::Bright) continue;
                    const auto out = again.Run(d, change);
                    if (!out.refused.empty()) { Check(false, "the level test could not run: " + out.refused); continue; }
                    if (out.differ != 0) read.push_back(level);
                }
                text += " input " + std::to_string(i) + ": {";
                for (u32 l : read) text += std::to_string(l) + (l == read.back() ? "" : ",");
                text += "}";
            }
            return text;
        };
        const auto& first = chains.begin()->second;
        for (auto* d : first) {
            const u64 h = std::stoull(d->program, nullptr, 16) & 0xffffffffull;
            if (h == bloom::Bright) continue;
            u32 out_mip = 0;
            for (const json& x : d->whole.at("images")) if (x.at("written").get<bool>()) out_mip = x.at("base_mip").get<u32>();
            const std::string text = sampled(*d);
            const std::string label = std::string(h == bloom::Add ? "add" : h == bloom::BlurX ? "blur x" : "blur y") + " mip " + std::to_string(out_mip);
            matrix += label + ":" + text + "\n";
            // the table's levels are exactly the sampled ones
            std::string expected;
            if (h == bloom::Add) expected = " input 0: {" + std::to_string(out_mip + 1) + "} input 1: {" + std::to_string(out_mip) + "}";
            else expected = " input 0: {" + std::to_string(out_mip) + "}";
            Check(text == expected, "the levels sampled by " + label + " (" + text + ") are the table's (" + expected + ")");
        }
        for (const auto& [frame, d] : posts) {
            const auto result = sampled(*d);
            Check(result == " input 2: {0}", "Post 2 must be sensitive to bloom level zero alone");
            matrix += "Post 2 frame " + std::to_string(frame) + ":" + result + "\n";
        }
    }
#ifdef TLG_POST_LIBRARY
    if (!corrupt) {
        // The original gate fixture is a single burst of six. A combined
        // recording may have several bursts. Their first intervals have
        // no observed prior bloom. Never chain across those gaps.
        const u64 bursts = set.about.at("bursts").get<u64>();
        const u64 frames = set.about.at("whole_frames").size();
        bool dense = frames && bursts && burst >= 2 && frames % burst == 0 &&
                     frames / burst == bursts && chains.size() == frames && posts.size() == frames;
        for (u64 n = 0; dense && n < frames; ++n) {
            const auto& item = set.about.at("whole_frames").at(n);
            dense = chains.contains(n) && posts.contains(n) && item.at("n") == n &&
                    item.at("seen_to_the_end") == true;
        }
        Check(dense && ran == frames * bloom::Steps && carried == frames - bursts &&
              levels == 15 * frames, "incomplete bloom replay");
    }
#endif
    Check(content.d.validation == 0, "no message of the validation layer");
    std::printf("%s", matrix.c_str());
    std::printf("%s the bloom stage of native/bloom/plan.h over a dataset: %zu intervals, %u dispatches run in the table's order with our blocks (%u the game's bytes; "
                "the bright pass's level words as recorded: %s), %u levels compared, %llu texels written, the bloom of %u intervals read by the next Post 2, "
                "%u checks, %u failed\n",
                failed == 0 ? "PASS" : "FAIL with", chains.size(), ran, constants_ours, bright_words.c_str(), levels, static_cast<unsigned long long>(texels), carried, checks, failed);
    std::fflush(stdout);
    std::_Exit(failed == 0 ? 0 : 1);
}
