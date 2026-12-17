// SPDX-License-Identifier: GPL-2.0-or-later
// M3, L0: the dispatches that light a frame, kept whole in a cave dataset, run again without the game by the game's own programs. lighting DATASET [--cpu] [--expect HASH[,HASH...]] [--programs]
// Every texel and byte they wrote has to come out the same. Each expected program is judged for itself (coverage.h): were all its dispatches kept, do they come out equal, and does the
// comparison notice when ITS inputs are spoiled. Exit: 0 PASS all of them; 1 FAIL something differs; 3 UNAVAILABLE nothing differs, but not everything was there to be looked at.
// Then what is needed to own them: which of them stands on what was there before, and which takes up where the last one left off.
#include "dispatch.h"
#include <algorithm>
#include <cinttypes>
#include <sstream>
#include "coverage.h"
#include "scene_replay/lighting_programs.h"
using dataset::u32, dataset::u64, dataset::u8;
namespace {
std::string Hex(u64 hash) { char t[24]; std::snprintf(t, sizeof t, "%016" PRIx64, hash); return t; }
std::string Join(const std::set<std::string>& s) { std::string t; for (const auto& x : s) t += (t.empty() ? "" : ", ") + x; return t; }
struct Sum {
    coverage::Seen seen;
    u64 texels{}, texels_changed{}, texels_differ{}, bytes{}, bytes_changed{}, bytes_differ{}, idle{}, controlled{}, keeps{}, keeps_texels{};
    std::map<std::string, u64> refusals, modules; ///< module -> its dispatches run
    std::map<u64, std::array<u64, 2>> in_frame;   ///< place in whole_frames -> kept, equal
};
} // namespace
int main(int argc, char** argv) {
    bool cpu = false, programs = false;
    std::map<std::string, std::string> expected; // program -> what it is
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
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
    dataset::Again again(set, content, size.maxSubgroupSize >= 64 && (size.requiredSubgroupSizeStages & vk::ShaderStageFlagBits::eCompute) ? 64 : 0);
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
    for (const dataset::Dispatch& d : set.whole) {
        Sum& s = by[d.program];
        ++s.seen.captured;
        const auto frame = d.whole.contains("frame") && d.whole["frame"].is_number() ? std::optional<u64>{d.whole["frame"].get<u64>()} : std::nullopt;
        if (frame) ++s.in_frame[*frame][0];
        const auto o = again.Run(d);
        if (!o.refused.empty()) { ++s.seen.refused, ++s.refusals[o.refused]; continue; }
        const bool same = o.differ == 0 && o.bytes_differ == 0;
        ++(same ? s.seen.equal : s.seen.differ);
        if (frame && same) ++s.in_frame[*frame][1];
        s.seen.changed += o.changed + o.bytes_changed, s.idle += o.changed + o.bytes_changed == 0;
        s.texels += o.texels, s.texels_changed += o.changed, s.texels_differ += o.differ, s.bytes += o.bytes, s.bytes_changed += o.bytes_changed, s.bytes_differ += o.bytes_differ;
        if (!same) std::printf("DIFFERS %s, order %" PRIu64 ": %" PRIu64 " of %" PRIu64 " texels, %" PRIu64 " of %" PRIu64 " bytes; first %s\n", d.program.c_str(), d.order, o.differ, o.texels, o.bytes_differ, o.bytes, o.first.c_str());
        if (same && s.modules[d.whole["module"]]++ < 3) { // controls, on the first equal runs of each of its modules: each input once as zeros
            ++s.controlled;
            const auto blank = again.Run(d, {.blank_targets = true});
            s.keeps += blank.differ != 0, s.keeps_texels += blank.differ;
            const auto control = [&](const std::string& name, const std::string& piece, const dataset::Change& c) {
                if (zeros(piece)) { s.seen.zero.insert(name); return; }
                const auto x = again.Run(d, c);
                (x.refused.empty() && x.differ + x.bytes_differ != 0 ? s.seen.felt : s.seen.unfelt).insert(name);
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
        const auto& j = judged[program] = coverage::Judge(came, s.seen, frames);
        validated += wanted && j.verdict == coverage::Verdict::Validated;
        std::printf("%-11s %s (%s): came by %s, kept %" PRIu64 ", run again %" PRIu64 ", bit-equal %" PRIu64 "\n", j.verdict == coverage::Verdict::Validated ? "VALIDATED" : j.verdict == coverage::Verdict::Failed ? "FAILED" : "UNAVAILABLE",
                    program.c_str(), wanted ? expected[program].c_str() : "not one of the expected", came ? std::to_string(*came).c_str() : "unknown", s.seen.captured, s.seen.equal + s.seen.differ, s.seen.equal);
        std::string row;
        for (const auto& f : frames) row += (row.empty() ? "" : ", ") + f.frame.substr(6) + ": " + std::to_string(f.came) + "/" + std::to_string(f.kept) + "/" + std::to_string(f.equal) + (f.whole ? "" : " (cut off)");
        std::printf("    by frame, came by/kept/bit-equal: %s\n", row.empty() ? "not recorded" : row.c_str());
        for (const auto& why : j.why) std::printf("    %s\n", why.c_str());
        for (const auto& [why, n] : s.refusals) std::printf("    refused %" PRIu64 " times: %s\n", n, why.c_str());
        if (s.seen.equal + s.seen.differ == 0) continue;
        std::printf("    texels %" PRIu64 ", %" PRIu64 " changed by it, %" PRIu64 " differ; bytes %" PRIu64 ", %" PRIu64 " changed, %" PRIu64 " differ; %" PRIu64 " dispatches changed nothing; %zu modules\n", s.texels, s.texels_changed, s.texels_differ, s.bytes,
                    s.bytes_changed, s.bytes_differ, s.idle, s.modules.size());
        std::printf("    inputs made zeros: noticed %zu (%s); not noticed %zu (%s); zeros already, no control %zu (%s)\n", s.seen.felt.size(), Join(s.seen.felt).c_str(), s.seen.unfelt.size(), Join(s.seen.unfelt).c_str(), s.seen.zero.size(), Join(s.seen.zero).c_str());
        std::printf("    what was there before matters in %" PRIu64 " of %" PRIu64 " looked at (%" PRIu64 " texels)\n", s.keeps, s.controlled, s.keeps_texels);
    }
    for (const auto& [pair, n] : chain) std::printf("%s: takes up what it left %" PRIu64 " times, something came between %" PRIu64 " times\n", pair.c_str(), n[0], n[1]);
    auto verdict = coverage::Whole(names, judged);
    if (content.d.validation != 0) std::printf("%d messages of the validation layer\n", content.d.validation), verdict = coverage::Verdict::Failed;
    const bool good = verdict == coverage::Verdict::Validated, bad = verdict == coverage::Verdict::Failed;
    std::printf("%s lighting again: %" PRIu64 " of %zu expected programs validated, %zu dispatches kept\n", good ? "PASS" : bad ? "FAIL" : "UNAVAILABLE (this is not a pass)", validated, names.size(), set.whole.size());
    std::fflush(stdout), std::_Exit(good ? 0 : bad ? 1 : 3);
}
