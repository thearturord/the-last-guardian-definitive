// SPDX-License-Identifier: GPL-2.0-or-later
// M3, L0: the dispatches that light a frame, kept whole in a cave dataset, run again without the game by the game's own programs. lighting DATASET [--cpu] [--expect HASH[,HASH...]] [--programs]
// Every texel and byte they wrote has to come out the same. Each expected program is judged for itself (coverage.h): were all its dispatches kept, do they come out equal, and does the
// comparison notice when ITS inputs are spoiled. Exit: 0 PASS all of them; 1 FAIL something differs; 3 UNAVAILABLE nothing differs, but not everything was there to be looked at.
// One program, the tile cull, cannot be bit-equal even to itself (tile_lists.h). It is accepted only if the passes that read its lists leave the game's picture, bit for bit, with OUR lists;
// its raw differences are printed all the same.
// Then the frames connected: cull -> first -> indirect -> ambient, each on what OUR replay of the one before it left, not on the game's copy. Each step is compared.
// Then what is needed to own them: which of them stands on what was there before, and which takes up where the last one left off.
#include "facing_members.h"
#include <algorithm>
#include <cinttypes>
#include <functional>
#include <sstream>
#include "coverage.h"
#include "survivors.h"
#include "tile_lists.h"
#include "scene_replay/lighting_programs.h"
using dataset::json, dataset::u32, dataset::u64, dataset::u8;
namespace {
std::string Hex(u64 hash) { char t[24]; std::snprintf(t, sizeof t, "%016" PRIx64, hash); return t; }
std::string Join(const std::set<std::string>& s) { std::string t; for (const auto& x : s) t += (t.empty() ? "" : ", ") + x; return t; }
struct Sum {
    coverage::Seen seen;
    u64 texels{}, texels_changed{}, texels_differ{}, bytes{}, bytes_changed{}, bytes_differ{}, idle{}, controlled{}, keeps{}, keeps_texels{};
    std::map<std::string, u64> refusals, modules; ///< module -> its dispatches run
    u64 readers{}, lost{}, lost_seen{};            ///< reordered: readers run on our lists; on lists with one tile lost, and how many of those showed it
    std::map<u64, std::array<u64, 2>> in_frame;   ///< place in whole_frames -> kept, equal
};
constexpr char Cull[] = "00000000d3bcee20", First[] = "00000000c7bc26c4", Indirect[] = "00000000f3d1253d", Ambient[] = "00000000775d0654";
constexpr std::size_t Args = 0, Lists = 1; ///< of the cull's buffers
bool Equal(const dataset::Again::Outcome& o) { return o.refused.empty() && o.differ == 0 && o.bytes_differ == 0; }
/// The cull only: empty when its lists are the same but for the order and everything else is the game's
std::string ButForOrder(const dataset::Set& set, const dataset::Dispatch& d, const dataset::Again::Outcome& o) {
    if (d.program != Cull || d.bindings.size() <= Lists || !o.refused.empty() || o.differ != 0) return "not the cull, or no result";
    for (const auto& [i, ours] : o.wrote) if (i != Lists && ours != set.Bytes(d.bindings[i].piece)) return "buffer " + std::to_string(i) + " is another";
    return tile_lists::ButForOrder(set.Bytes(d.bindings[Args].piece), set.Bytes(d.bindings[Lists].piece), o.wrote.at(Lists));
}
/// Where `reader` reads what `writer` left in its buffer `from`; -1: it does not
int Reads(const dataset::Dispatch& writer, std::size_t from, const dataset::Dispatch& reader) {
    for (std::size_t i = 0; i < reader.bindings.size(); ++i) if (const auto &r = reader.bindings[i], &w = writer.bindings[from]; !r.written && r.address == w.address && r.piece.Text() == w.piece.Text()) return static_cast<int>(i);
    return -1;
}
} // namespace
int main(int argc, char** argv) {
    bool cpu = false, programs = false, extended = false;
    std::map<std::string, std::string> expected; // program -> what it is
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        extended |= a == "--extended";
        cpu |= a == "--cpu", programs |= a == "--programs";
        if (a == "--expect" && i + 1 < argc) {
            std::stringstream list{argv[++i]};
            for (std::string one; std::getline(list, one, ',');) expected[Hex(std::stoull(one, nullptr, 16))] = "asked for by hand";
        }
    }
    if (expected.empty()) for (const auto& p : Core::SceneCapture::LightingPrograms) expected[Hex(p.hash)] = p.what;
    dataset::Set set;
    if (const std::string why = argc < 2 ? "lighting DATASET [--cpu] [--expect HASHES]" : set.Open(argv[1]); !why.empty()) return std::printf("FAIL %s\n", why.c_str()), 1;
    dataset::Content content;
    content.d.Open(cpu ? headless::Pick::Cpu : headless::Pick::Gpu, true, headless::Programs::Materials);
    const auto size = content.d.gpu.getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceSubgroupSizeControlProperties>().get<vk::PhysicalDeviceSubgroupSizeControlProperties>();
    const bool asks = size.maxSubgroupSize >= 64 && (size.requiredSubgroupSizeStages & vk::ShaderStageFlagBits::eCompute);
    const bool always = size.minSubgroupSize == 64 && size.maxSubgroupSize == 64; // (this machine's GPU: no other size exists, and none can be asked for)
    dataset::Again again(set, content, asks || always ? 64 : 0, asks);
    const auto zeros = [&](const std::string& piece) { const auto b = set.Bytes(dataset::Set::Of(piece)); return std::all_of(b.begin(), b.end(), [](u8 v) { return v == 0; }); };
    if (programs) { // before a launch: does this device take the programs at all? Their modules out of any capture, under validation. Says nothing about a dispatch
        const auto text = set.Bytes(dataset::Set::Of(set.about["programs"]["piece"]));
        const auto list = dataset::json::parse(text.begin(), text.end());
        u64 taken = 0;
        for (const auto& [program, what] : expected) {
            u64 found = 0, good = 0;
            for (const auto& m : list) {
                if (m[1] != program || !m[0].get<std::string>().ends_with("compute")) continue;
                const auto code = set.Bytes(dataset::Set::Of(m[2]));
                const int before = content.d.validation;
                const auto made = content.d.device.createShaderModule({.codeSize = code.size(), .pCode = reinterpret_cast<const u32*>(code.data())});
                ++found, good += made.result == vk::Result::eSuccess && content.d.validation == before;
            }
            taken += found != 0 && good == found;
            std::printf("%-11s %s (%s): %" PRIu64 " modules in this capture, %" PRIu64 " taken\n", found == 0 ? "UNAVAILABLE" : good == found ? "TAKEN" : "REFUSED", program.c_str(), what.c_str(), found, good);
        }
        std::printf("programs only, no dispatch was run: %" PRIu64 " of %zu\n", taken, expected.size());
        std::fflush(stdout), std::_Exit(taken == expected.size() ? 0 : 3);
    }
    std::map<std::string, Sum> by;
    for (const auto& [program, what] : expected) by[program];
    std::map<u64, std::pair<std::string, std::vector<u8>>> last; // texture -> who wrote it last, and what it left (the kept one)
    std::map<std::string, std::array<u64, 2>> chain;             // "a -> b": taken up unchanged, not
    u64 facing{}, permuted{}, broken{};
    for (const dataset::Dispatch& d : set.whole) {
        // Only on a mixed capture. Never relax the byte checks for a
        // requested program. M4 checks facing separately because GPU
        // workgroups append the same survivors in a different order.
        if (extended && d.program == "00000000a3c4525b" && !expected.contains(d.program)) {
            const auto o = again.Run(d);
            ++facing;
            if (Equal(o) && o.bytes) continue;
            if (!facing_members::Permuted(set, d, o)) {
                std::printf("FAIL facing membership at order %" PRIu64 "\n", d.order);
                return 1;
            }
            ++permuted;
            auto bad = o;
            bad.wrote.at(8).at(0) ^= 1;
            if (facing_members::Permuted(set, d, bad)) return std::puts("FAIL damaged facing membership accepted"), 1;
            ++broken;
            continue;
        }
        Sum& s = by[d.program];
        ++s.seen.captured;
        const auto frame = d.whole.contains("frame") && d.whole["frame"].is_number() ? std::optional<u64>{d.whole["frame"].get<u64>()} : std::nullopt;
        if (frame) ++s.in_frame[*frame][0];
        const auto o = again.Run(d);
        if (!o.refused.empty()) { ++s.seen.refused, ++s.refusals[o.refused]; continue; }
        // The clear has no read input. The list writer can reproduce the
        // previous frame's result. Seed one word in the counts or tile marks,
        // then require both restoration and a visible failure on omission.
        if (d.program == Hex(0x9c667237) || d.program == Hex(0x63375a84)) {
            const int output = d.program == Hex(0x9c667237) ? 0 : 8;
            const auto restored = again.Run(d, {.dirty_word = output});
            const auto absent = again.Run(d, {.dirty_word = output, .omit = true});
            ++s.seen.trials;
            if (Equal(restored) && absent.refused.empty() && absent.bytes_differ >= 4 &&
                restored.wrote.contains(output) && absent.wrote.contains(output) &&
                std::memcmp(restored.wrote.at(output).data(), absent.wrote.at(output).data(), 4) != 0)
                ++s.seen.restored;
        }
        const bool same = Equal(o);
        const std::string more = same ? "" : ButForOrder(set, d, o);
        bool reordered = !same && more.empty() && frame;
        if (reordered) { // its readers decide
            u64 readers = 0;
            for (const auto& e : set.whole) {
                const int at = e.order > d.order && e.whole.contains("frame") && e.whole["frame"] == *frame ? Reads(d, Lists, e) : -1;
                if (at < 0) continue;
                const auto& ours = o.wrote.at(Lists);
                u64 seen = 0; // (each reader draws one of the two lists, and has to notice for itself)
                ++readers, reordered &= Equal(again.Run(e, {.buffers = {{at, ours}}}));
                u32 n[4];
                std::memcpy(n, set.Bytes(d.bindings[Args].piece).data(), sizeof n);
                for (const u64 first : {u64{0}, ours.size() / 8}) for (const u32 quarter : {1, 2, 3}) {
                    const u32 length = n[first == 0 ? 0 : 3], place = length * quarter / 4;
                    if (length < 2) continue;
                    auto lost = ours; // one tile gives way to its neighbour: lit twice, or not at all
                    std::memcpy(&lost[(first + place) * 4], &ours[(first + (place + 1) % length) * 4], 4);
                    ++s.lost, seen += !Equal(again.Run(e, {.buffers = {{at, lost}}}));
                }
                s.lost_seen += seen, reordered &= seen != 0;
            }
            s.readers += readers, reordered &= readers != 0;
        }
        ++(same ? s.seen.equal : reordered ? s.seen.reordered : s.seen.differ);
        if (frame && (same || reordered)) ++s.in_frame[*frame][1];
        s.seen.changed += o.changed + o.bytes_changed, s.idle += o.changed + o.bytes_changed == 0;
        s.texels += o.texels, s.texels_changed += o.changed, s.texels_differ += o.differ, s.bytes += o.bytes, s.bytes_changed += o.bytes_changed, s.bytes_differ += o.bytes_differ;
        if (!same) std::printf("%s %s, order %" PRIu64 ": %" PRIu64 " of %" PRIu64 " texels, %" PRIu64 " of %" PRIu64 " bytes; first %s\n", reordered ? "order only" : "DIFFERS   ", d.program.c_str(), d.order, o.differ, o.texels, o.bytes_differ, o.bytes, o.first.c_str());
        if ((same || reordered) && s.modules[d.whole["module"]]++ < 3) { // controls, on the first equal runs of each of its modules: each input once as zeros
            ++s.controlled;
            const auto blank = again.Run(d, {.blank_targets = true});
            s.keeps += blank.differ != 0, s.keeps_texels += blank.differ;
            const auto control = [&](const std::string& name, const std::string& piece, const dataset::Change& c) {
                if (zeros(piece)) { s.seen.zero.insert(name); return; }
                const auto x = again.Run(d, c);
                (x.refused.empty() && !Equal(x) && !(reordered && ButForOrder(set, d, x).empty()) ? s.seen.felt : s.seen.unfelt).insert(name);
            };
            for (int i = 0; i < static_cast<int>(d.whole["images"].size()); ++i) if (!d.whole["images"][i]["written"].get<bool>()) control("image " + std::to_string(i), d.whole["images"][i]["before"], {.image = i});
            for (int i = 0; i < static_cast<int>(d.bindings.size()); ++i) if (!d.bindings[i].written) control("buffer " + std::to_string(i), d.bindings[i].piece.Text(), {.buffer = i});
        }
        for (const auto& x : d.whole["images"]) {
            if (!x["written"].get<bool>()) continue;
            auto& [who, left] = last[x["texture"]];
            if (!who.empty()) ++chain[who + " -> " + d.program][left != set.Bytes(dataset::Set::Of(x["before"]))];
            who = d.program, left = set.Bytes(dataset::Set::Of(x["after"]));
        }
    }
    // the frames connected
    struct { u64 frames{}, steps{}, wrong{}, texels{}, differ{}, blank{}, blank_differ{}, blank_last{}, spoiled{}, spoiled_seen{}; dataset::Survivors through; } con;
    std::map<std::string, std::map<std::string, u64>> comes_from; ///< "program input" -> whose picture it is, how often
    const u64 all_frames = set.about.contains("whole_frames") ? set.about["whole_frames"].size() : 0;
    for (u64 f = 0; f < all_frames; ++f) {
        std::map<std::string, const dataset::Dispatch*> of;
        for (const auto& d : set.whole) if (d.whole.contains("frame") && d.whole["frame"] == f) of[d.program] = &d;
        std::map<std::string, std::string> whose; // piece -> the pass of this frame that left it
        const auto leaves = [&](const std::vector<dataset::Frame>& list) {
            for (const auto& x : list) {
                if (x.line["n"] != set.about["whole_frames"][f]["n"]) continue;
                const std::string pass = x.line.value("pass", "first");
                if (x.line.contains("snapshots")) for (const auto& a : x.line["snapshots"]["after"]) if (a["view"] != 0) whose.try_emplace(a["piece"], pass == "gbuffer" ? "the G-buffer" : pass);
                if (x.line.contains("reference") && x.line["reference"].contains("piece")) whose.try_emplace(x.line["reference"]["piece"], pass + " light's shadows");
            }
        };
        leaves(set.frames), leaves(set.passes);
        for (const auto& [program, d] : of) for (std::size_t i = 0; i < d->whole["images"].size(); ++i) {
            const auto& x = d->whole["images"][i];
            const auto w = whose.find(x["before"]);
            ++comes_from[program + " image " + std::to_string(i)][x["written"].get<bool>() ? "(its target)" : w != whose.end() ? w->second : "IMPORTED"];
        }
        if (!of.contains(Cull) || !of.contains(First) || !of.contains(Indirect) || !of.contains(Ambient)) continue;
        const auto cull = again.Run(*of[Cull]);
        if (!Equal(cull) && !ButForOrder(set, *of[Cull], cull).empty()) { ++con.wrong; continue; }
        u64 colour = 0;
        for (const auto& x : of[First]->whole["images"]) if (x["written"].get<bool>()) colour = x["texture"];
        // the three that light, each on the last one's colour; true: refused nowhere
        const auto light = [&](const std::vector<u8>& lists, dataset::Change start, const std::function<void(const std::string&, dataset::Again::Outcome&)>& step) {
            auto change = std::move(start);
            for (const char* p : {First, Indirect, Ambient}) {
                if (const int at = Reads(*of[Cull], Lists, *of[p]); at >= 0) change.buffers = {{at, lists}};
                else if (p != Ambient) return false;
                auto o = again.Run(*of[p], change);
                if (!o.refused.empty() || !o.left.contains(colour)) return false;
                step(p, o);
                change = {.textures = {{colour, o.left[colour]}}};
            }
            return true;
        };
        ++con.frames;
        const auto& ours = cull.wrote.at(Lists);
        if (!light(ours, {}, [&](const std::string& p, auto& o) {
                ++con.steps, con.texels += o.texels, con.differ += o.differ, con.wrong += !Equal(o);
                if (!Equal(o)) std::printf("CONNECTED frame %" PRIu64 ", %s: %" PRIu64 " texels differ; first %s\n", f, p.c_str(), o.differ, o.first.c_str());
            })) ++con.wrong;
        { // the picture of the frame before, another one where the lighting leaves it alone: what reads the last colour has to find it
            const json *start{}, *end{};
            con.wrong += of[First]->whole["images"][0]["format"] != dataset::NormalsFormat;
            for (const auto& x : of[First]->whole["images"]) if (x["written"].get<bool>()) start = &x;
            for (const auto& x : of[Ambient]->whole["images"]) if (x["written"].get<bool>()) end = &x;
            const std::size_t texel = vk::blockSize(static_cast<vk::Format>((*start)["format"].get<u32>()));
            const auto was = set.Bytes(dataset::Set::Of((*start)["before"])), its = set.Bytes(dataset::Set::Of((*end)["after"]));
            std::vector<u8> got;
            if (light(ours, {.textures = {{colour, dataset::OtherBefore(was, its, texel)}}}, [&](const std::string& p, auto& o) { if (p == Ambient) got = o.left[colour]; }))
                con.through += dataset::Follow(was, its, got, set.Bytes(dataset::Set::Of(of[First]->whole["images"][0]["before"])), texel);
        }
        u64 last_differ = 0, first_two = 0;
        const auto see = [&](const std::string& p, auto& o) { last_differ = o.differ; if (p == Indirect) first_two = o.differ; };
        if (light(ours, {.blank_targets = true}, see)) ++con.blank, con.blank_differ += first_two, con.blank_last += last_differ;
        auto lost = ours;
        std::memcpy(lost.data(), &ours[4], 4); // one tile of the first list lost
        if (light(lost, {}, see)) ++con.spoiled, con.spoiled_seen += last_differ != 0;
        if (light(ours, {.image = 0}, see)) ++con.spoiled, con.spoiled_seen += last_differ != 0; // the first pass reads a blank G-buffer picture
        bool done = false;
        if (light(ours, {}, [&](const std::string& p, auto& o) { if (p == First) { auto& b = o.left[colour]; std::fill(b.begin() + b.size() / 2, b.begin() + b.size() / 2 + 64, u8{0xff}), done = true; } last_differ = o.differ; }) && done) ++con.spoiled, con.spoiled_seen += last_differ != 0;
    }
    std::set<std::string> names;
    std::map<std::string, coverage::Judgement> judged;
    u64 validated = 0;
    for (auto& [program, s] : by) {
        const bool wanted = expected.contains(program);
        if (wanted) names.insert(program);
        std::optional<u64> came;
        if (const auto& c = set.about; c.contains("whole_came_by") && c["whole_came_by"].contains(program)) came = c["whole_came_by"][program].get<u64>();
        // (felt once is felt: in another frame the same input may not have mattered)
        for (const auto& f : s.seen.felt) s.seen.unfelt.erase(f), s.seen.zero.erase(f);
        for (const auto& f : s.seen.unfelt) s.seen.zero.erase(f);
        std::vector<coverage::InFrame> frames; // (the captured ones; what lies between two of them was kept too, and counts in the sums)
        const auto none = dataset::json::array();
        const auto& list = set.about.contains("whole_frames") ? set.about["whole_frames"] : none;
        for (u64 i = 0; i < list.size(); ++i) if (const auto& f = list[i]; f["n"].is_number()) frames.push_back({"frame " + std::to_string(f["n"].get<u64>()), f["seen_to_the_end"], f["came_by"].value(program, 0ull), s.in_frame[i][0], s.in_frame[i][1]});
        if (s.seen.trials) std::printf("%s restores a dirty word and catches omission: %" PRIu64 " of %" PRIu64 "\n", program.c_str(), s.seen.restored, s.seen.trials);
        const auto& j = judged[program] = coverage::Judge(came, s.seen, frames);
        validated += wanted && j.verdict == coverage::Verdict::Validated;
        std::printf("%-11s %s (%s): came by %s, kept %" PRIu64 ", run again %" PRIu64 ", bit-equal %" PRIu64 "%s\n", j.verdict == coverage::Verdict::Validated ? "VALIDATED" : j.verdict == coverage::Verdict::Failed ? "FAILED" : "UNAVAILABLE",
                    program.c_str(), wanted ? expected[program].c_str() : "not one of the expected", came ? std::to_string(*came).c_str() : "unknown", s.seen.captured, s.seen.equal + s.seen.reordered + s.seen.differ, s.seen.equal,
                    s.seen.reordered != 0 ? (", the same but for the order in its lists " + std::to_string(s.seen.reordered)).c_str() : "");
        std::string row;
        for (const auto& f : frames) row += (row.empty() ? "" : ", ") + f.frame.substr(6) + ": " + std::to_string(f.came) + "/" + std::to_string(f.kept) + "/" + std::to_string(f.equal) + (f.whole ? "" : " (cut off)");
        std::printf("    by frame, came by/kept/equal: %s\n", row.empty() ? "not recorded" : row.c_str());
        for (const auto& why : j.why) std::printf("    %s\n", why.c_str());
        for (const auto& [why, n] : s.refusals) std::printf("    refused %" PRIu64 " times: %s\n", n, why.c_str());
        if (s.seen.equal + s.seen.reordered + s.seen.differ == 0) continue;
        if (s.lost != 0) std::printf("    its readers on our lists: %" PRIu64 " dispatches, the game's picture each time unless said above; on lists with one tile lost: %" PRIu64 " of %" PRIu64 " seen (each reads one of the two lists: half at most)\n", s.readers, s.lost_seen, s.lost);
        std::printf("    texels %" PRIu64 ", %" PRIu64 " changed by it, %" PRIu64 " differ; bytes %" PRIu64 ", %" PRIu64 " changed, %" PRIu64 " differ; %" PRIu64 " dispatches changed nothing; %zu modules\n", s.texels, s.texels_changed, s.texels_differ, s.bytes,
                    s.bytes_changed, s.bytes_differ, s.idle, s.modules.size());
        std::printf("    inputs made zeros: noticed %zu (%s); not noticed %zu (%s); zeros already, no control %zu (%s)\n", s.seen.felt.size(), Join(s.seen.felt).c_str(), s.seen.unfelt.size(), Join(s.seen.unfelt).c_str(), s.seen.zero.size(), Join(s.seen.zero).c_str());
        std::printf("    what was there before matters in %" PRIu64 " of %" PRIu64 " looked at (%" PRIu64 " texels)\n", s.keeps, s.controlled, s.keeps_texels);
    }
    for (const auto& [pair, n] : chain) std::printf("%s: takes up what it left %" PRIu64 " times, something came between %" PRIu64 " times\n", pair.c_str(), n[0], n[1]);
    for (const auto& [input, from] : comes_from) for (const auto& [who, n] : from) std::printf("%s: %s (%" PRIu64 ")\n", input.c_str(), who.c_str(), n);
    if (extended) {
        const auto& requested = set.about.at("whole_came_by");
        if (!facing || facing != requested.value("00000000a3c4525b", 0ull) || broken != permuted)
            return std::puts("FAIL missing facing dispatches"), 1;
        std::printf("Facing membership only: %" PRIu64 " dispatches, %" PRIu64 " reordered, %" PRIu64 " damaged lists refused. Consumer order untested.\n", facing, permuted, broken);
    }
    auto verdict = coverage::Whole(names, judged);
    std::printf("%s connected, cull -> first -> indirect -> ambient on our own results: %" PRIu64 " of %" PRIu64 " frames, %" PRIu64 " steps, %" PRIu64 " texels, %" PRIu64 " differ; spoiled on the way: %" PRIu64 " of %" PRIu64 " seen in the last colour\n",
                con.wrong != 0 ? "FAILED" : con.frames == 0 || con.frames != all_frames || con.spoiled_seen != con.spoiled || !con.through.Good() ? "UNAVAILABLE" : "SHOWN", con.frames, all_frames, con.steps, con.texels, con.differ, con.spoiled_seen, con.spoiled);
    std::printf("    scene colour made zeros before the first pass: %" PRIu64 " texels are others after the first two, %" PRIu64 " after all three, in %" PRIu64 " frames\n", con.blank_differ, con.blank_last, con.blank);
    std::printf("    the texels the lighting leaves alone: %" PRIu64 " changed beforehand, %" PRIu64 " of them seen in the last colour; %" PRIu64 " lit to the value they had, %" PRIu64 " of those changed; %" PRIu64 " others changed\n", con.through.left, con.through.followed,
                con.through.lit, con.through.lit_changed, con.through.elsewhere);
    if (con.wrong != 0) verdict = coverage::Verdict::Failed;
    if (con.frames != 0 && !con.through.Good()) verdict = coverage::Verdict::Failed; // (its input from the frame before goes wrong, or goes by unseen)
    if (content.d.validation != 0) std::printf("%d messages of the validation layer\n", content.d.validation), verdict = coverage::Verdict::Failed;
    const bool good = verdict == coverage::Verdict::Validated, bad = verdict == coverage::Verdict::Failed;
    std::printf("%s lighting again: %" PRIu64 " of %zu expected programs validated, %zu dispatches kept\n", good ? "PASS" : bad ? "FAIL" : "UNAVAILABLE (this is not a pass)", validated, names.size(), set.whole.size());
    std::fflush(stdout), std::_Exit(good ? 0 : bad ? 1 : 3);
}
