// SPDX-License-Identifier: GPL-2.0-or-later
// The running game's path without the game: the built library itself, with a device of its own (no window), over a cave dataset's memory. live LIB DATASET
// Both lights, frame after frame, with the calls the game's frame makes, in their order: Take, Publish, Plan, Settle, the pass (Draw), the submission. What has to hold is what a launch's guard
// asks for: ours recorded, run by the GPU (its timer says so) and the game's not needed; then the same with every failure that can be asked for, and recovery after it.
// Launches two1 and two2 were each lost to state that only one light had; the replay starts behind it and a stand-in game cannot show it.
#include "library.h"
#include "connected.h"
#include "shadow_live/own.h"
#include "verdicts.h"
// live LIB DATASET VERDICTS-1 VERDICTS-2: the replay's word on each light's frames (replay.cpp --verdicts). A picture that is not the game's passes only as the one the replay explains.
// CORRUPT=1: one frame, with draws left out on purpose: has to end with FAIL at that same comparison (native_replay.sh asks for it)
int main(int argc, char** argv) {
    const bool corrupt = std::getenv("CORRUPT") != nullptr;
    const std::array<std::map<u64, verdicts::One>, 2> told{verdicts::Read(argc > 3 ? argv[3] : ""), verdicts::Read(argc > 4 ? argv[4] : "")};
    setenv("TLG_SHADOW_OWN", "1", 1), setenv("TLG_SHADOW_LIGHTS", "2", 1), setenv("TLG_VKB", "1", 1);
    static Library port;
    port.Open(argv[1], argv[2]);
    auto* begin_lights = Find<void()>(port.lib, "_ZN4Core9ShadowOwn11BeginLightsEv");
    auto &set = port.set;
    auto &memory = port.memory;
    void* const lib = port.lib;
    namespace O = Core::ShadowOwn;
    auto* take = Find<bool(u64, u64, u64, std::vector<u64>&)>(lib, "_ZN4Core9ShadowOwn4TakeEmmmRSt6vectorImSaImEE");
    auto* publish = Find<bool(u64, u64, u64, bool)>(lib, "_ZN4Core9ShadowOwn7PublishEmmmb"); auto* plan = Find<void(u32)>(lib, "_ZN4Core9ShadowOwn4PlanEj"); auto* settle = Find<bool(u32)>(lib, "_ZN4Core9ShadowOwn6SettleEj");
    auto* owns = Find<bool(u64)>(lib, "_ZN4Core9ShadowOwn4OwnsEm"); auto* draw = Find<bool(const O::PassIn&, O::Drawn&)>(lib, "_ZN4Core9ShadowOwn4DrawERKNS0_6PassInERNS0_5DrawnE");
    auto* report = Find<nlohmann::json()>(lib, "_ZN4Core9ShadowOwn6ReportB5cxx11Ev"); auto* faults = Find<void(u32)>(lib, "_ZN4Core9ShadowOwn9SetFaultsEj");
    auto* note_view = Find<void(int, u64, u64)>(lib, "_ZN4Core12NativeDevice8NoteViewENS0_4KindEmm");
    auto* begin_timer = Find<void(void*, u32)>(lib, "_ZN4Core9ShadowOwn9GameTimerC1Ej"); auto* end_timer = Find<void(void*)>(lib, "_ZN4Core9ShadowOwn9GameTimerD1Ev");
    std::puts("device made"), std::fflush(stdout);
    constexpr u32 N = 2048, RunUp = 34; // (views in a row before the game stops preparing one: render::StreakToTake, 30)
    const auto picture = [&](u64 dsv) { return port.Depth(dsv, N); }; // (the atlas slot as the library left it)
    u64 same = 0, differ = 0, explained = 0;
    struct Light { u64 view{}, record{}, texture{}, dsv{}, sampler{}; u32 type{}; float reference{}; };
    u32 frames = 0, rounds = 0;
    std::ofstream asked;
    if (const char* to = std::getenv("ASKED"); to != nullptr && !corrupt) asked.open(to, std::ios::trunc);
    bool asking = false;
    nlohmann::json last;
    const auto of = [](const nlohmann::json& r, u32 n) -> const nlohmann::json& { return n == 0 ? r : r["second_light"]; };
    const auto gpu = [](const nlohmann::json& x) { return x["totals"]["gpu_ours_whole"]["n"].get<u64>(); };
    for (const auto& [order, runs] : set.memory) {
        port.Put(runs);
        for (const auto& f : set.frames) {
            if (dataset::Set::Order(f.line) != order) continue;
            const std::string at = "frame " + std::to_string(f.Number());
            const u64 scene = f.line["scene"];
            const auto other = std::find_if(set.passes.begin(), set.passes.end(), [&](const auto& p) { return p.Number() == f.Number() && p.line["pass"] == "second_light"; });
            if (other == set.passes.end()) { Check(false, at + ": no second light"); continue; }
            std::array<Light, 2> lights;
            g_now = {&f, &*other};
            const auto reference = [&](u32 n) {
                const auto ref = set.Bytes(dataset::Set::Of(g_now[n]->line["reference"]["piece"]));
                std::vector<float> x(ref.size() / 4);
                std::memcpy(x.data(), ref.data(), x.size() * 4);
                return x;
            };
            std::array<bool, 2> held{}, done{};
            const auto lay = [&](const char* moment) { port.Lay(moment); };
            const auto step = [&] { // one frame of the game: Take at the cull, Publish once the groups' lists and records are written (the dataset's later moment), the pass, the submit
                std::array<std::vector<u64>, 2> rest;
                std::array<bool, 2> taken{};
                lay("cull"); // (the copy of the whole memory is made a moment later: what the passes read then was kept with them)
                for (u32 n = 0; n < 2; ++n) taken[n] = take(scene, lights[n].view, lights[n].record, rest[n]);
                lay("batches");
                begin_lights();
                for (u32 n = 0; n < 2; ++n) publish(scene, lights[n].view, lights[n].record, taken[n]), plan(n);
                for (u32 n = 0; n < 2; ++n) settle(n);
                memory.Lift(), lay("pass");
                if (asking) port.Submit(); // (each pass's look-ups for itself)
                for (u32 n = 0; n < 2; ++n) {
                    std::set<std::tuple<bool, u64, u64>> looked;
                    if (asking) { const std::scoped_lock lock{g_lookup}; g_asked = &looked; }
                    held[n] = owns(lights[n].record);
                    O::Drawn out;
                    done[n] = draw({.frame_view = lights[n].record, .sampler_object = lights[n].sampler, .second_reference = lights[n].reference, .dsv_view = lights[n].dsv, .view_type = lights[n].type, .only_ours = held[n]}, out);
                    if (asking) {
                        port.Submit();
                        { const std::scoped_lock lock{g_lookup}; g_asked = nullptr; }
                        Told(asked, f.Number(), n == 0 ? "light 1" : "light 2", looked);
                    }
                }
                { alignas(16) u8 timer[64]{}; begin_timer(timer, 1), end_timer(timer); } // (the game's second pass is timed by the first light's: both must go on working)
                port.Submit(); // (the game's graphics submit, all of it on the queue, and done)
                memory.Lift();
            };
            const auto round = [&](const char* what, bool must_draw) {
                step();
                for (u32 n = 0; n < 2 && must_draw; ++n) Check(done[n] && held[n], at + " " + what + ": light " + std::to_string(n) + (held[n] ? " is not drawn" : " is still prepared by the game"));
                last = report(), ++rounds;
            };
            const auto missing = memory.Guarded([&] {
                for (u32 n = 0; n < 2; ++n) {
                    const dataset::Frame& p = n == 0 ? f : *other;
                    Light& l = lights[n];
                    l = {.view = p.line["view"], .record = p.line["frame_view"], .type = p.line["view_type"]};
                    const u64 at_value = p.line["pass_block"].get<u64>() + 0x1a0;
                    for (const replay::Run& r : set.Moment(p, "pass")) if (const auto bytes = r.address <= at_value ? set.Bytes(r.name) : std::vector<u8>{}; at_value - r.address + 4 <= bytes.size()) std::memcpy(&l.reference, &bytes[at_value - r.address], 4);
                    const u64 rd = R<u64>(Core::NativeGuest::Global(0x0689eed8)), dsv = R<u64>(rd + 0x4168 + 8ull * (l.type - 1)); // (the slot's depth view: native_render_frame.cpp)
                    l.sampler = R<u64>(R<u64>(rd + 0x2d8) + 0x1e28); // (where OwnShadowInputs takes it; as the context stood at the cull)
                    l.texture = R<u64>(R<u64>(dsv + 0x30) + 0x10);
                    l.dsv = R<u64>(dsv + 0x10);
                    if (frames == 0) note_view(VIEW_KIND, dsv, dsv + 0x40);
                }
                if (frames == 0) std::printf("samplers %llx %llx, views %llu %llu\n", static_cast<unsigned long long>(lights[0].sampler), static_cast<unsigned long long>(lights[1].sampler), static_cast<unsigned long long>(lights[0].dsv), static_cast<unsigned long long>(lights[1].dsv));
                if (frames == 0 && !corrupt) { // the start after a load: the culling measures while contents are still on their way, and nothing it left out then may be missing once they are there
                    g_loading = true;
                    for (u32 i = 0; i < 60; ++i) round("while loading", false);
                    g_loading = false;
                    u64 wrong[2]{};
                    for (u32 i = 0; i < 4; ++i) {
                        round("loaded", false);
                        for (u32 n = 0; n < 2; ++n) {
                            const auto mine = picture(lights[n].dsv);
                            const auto theirs = reference(n);
                            if (mine.empty() || mine.size()!=theirs.size()) { wrong[n]=~0ull; continue; }
                            const auto d = render::CompareDepth(mine, theirs, N, 1.f);
                            if (d.differing) {
                                // A mixed material version can also occur on the first frame.
                                // Apply the exact same independent verdict to each recovery draw.
                                const auto word=told[n].find(f.Number());
                                const auto why=verdicts::Wrong(d.differing,verdicts::Print(mine),verdicts::Print(theirs),
                                    word==told[n].end()?nullptr:&word->second);
                                std::printf("loaded +%u light %u raw %llu: %s\n", i,n,
                                    static_cast<unsigned long long>(d.differing),why.empty()?"exact replay mix":why.c_str());
                                if (!why.empty()) wrong[n]=std::max<u64>(wrong[n],d.differing);
                            }
                            if (const char* at_texel = std::getenv("TEXEL"); at_texel != nullptr && !mine.empty()) { u32 x = 0, y = 0; std::sscanf(at_texel, "%u,%u", &x, &y); std::printf("  loaded +%u, light %u, texel %u,%u: ours %.6f, the game's %.6f, %llu texels differ\n", i, n, x, y, double(mine[y * N + x]), double(reference(n)[y * N + x]), static_cast<unsigned long long>(d.differing)); }
                        }
                    }
                    for (u32 n = 0; n < 2; ++n) Check(wrong[n] == 0, at + ": contents that arrived after a measurement are drawn, light " + std::to_string(n) + ": " + std::to_string(wrong[n]) + " texels wrong");
                } // (a streak before the game stops preparing a view)
                if (corrupt) for (u32 i = 0; i < RunUp; ++i) step();
                for (u32 i = 0; i < 3; ++i) round("taken over", i != 0); // (the jump to another frame may bring an object the last plan did not have: that view is the game's)
            });
            if (missing) { char hex[32]; std::snprintf(hex, sizeof hex, "%llx", static_cast<unsigned long long>(*missing)); Check(false, at + ": memory that is not in the dataset was read: " + hex); break; }
            if (corrupt) (void)memory.Guarded([&] { // (the failure comes every few views, each light for itself: CORRUPT=1 or 2 says whose; the last pass is the one with the hole)
                const u32 n = std::getenv("CORRUPT")[0] == '2' ? 1 : 0;
                faults(4 | 16);
                for (u32 i = 0; i < 40; ++i) { step(); if (render::CompareDepth(picture(lights[n].dsv), reference(n), N, 1.f).differing != 0) break; }
                faults(0);
            });
            if (frames == 0 && !corrupt) {
                for (const u32 bits : {0u, 1u, 2u, 4u, 8u, 15u}) {
                    (void)memory.Guarded([&] { for (u32 i = 0; i < RunUp; ++i) step(); last = report(); });
                    for (u32 n = 0; n < 2; ++n) Check(held[n] && done[n], at + ": ours ahead of failures " + std::to_string(bits) + ", light " + std::to_string(n));
                    const auto before = last;
                    std::array<u32, 2> empty{}, holes{};
                    const auto again = memory.Guarded([&] {
                        faults(bits != 0 ? bits | 16 : 0);
                        for (u32 i = 0; i < 12; ++i) {
                            step();
                            for (u32 n = 0; n < 2 && (bits == 8 || bits == 4); ++n) {
                                const auto mine = picture(lights[n].dsv);
                                empty[n] += !mine.empty() && std::all_of(mine.begin(), mine.end(), [](float x) { return x == 1.f; });
                                holes[n] += !mine.empty() && render::CompareDepth(mine, reference(n), N, 1.f).differing != 0;
                            }
                        }
                        faults(0);
                        last = report();
                    });
                    Check(!again, at + ": failures " + std::to_string(bits) + " do not fault");
                    for (u32 n = 0; n < 2; ++n) {
                        const auto &x = of(before, n), &y = of(last, n);
                        std::string moved;
                        for (const auto& [k, v] : y["recovery"].items()) if (v.is_number() && v != x["recovery"][k]) moved += " " + k + " +" + std::to_string(v.get<u64>() - x["recovery"][k].get<u64>());
                        for (const auto& [k, v] : y["views_left_to_the_game"].items()) if (const u64 was = x["views_left_to_the_game"].value(k, 0ull); v.get<u64>() != was) moved += " | left (" + k + ") +" + std::to_string(v.get<u64>() - was);
                        std::printf("  %s, failures %2u, light %u: drawn %llu, on the GPU %llu,%s\n", at.c_str(), bits, n, static_cast<unsigned long long>(y["views_drawn"].get<u64>() - x["views_drawn"].get<u64>()), static_cast<unsigned long long>(gpu(y) - gpu(x)), moved.c_str());
                        const auto grew = [&](const char* k) { return y["recovery"][k].get<u64>() > x["recovery"][k].get<u64>(); };
                        if (bits == 0) Check(y["views_drawn"].get<u64>() - x["views_drawn"].get<u64>() == 12, at + ": without failures every view is drawn, light " + std::to_string(n));
                        if (bits == 1) Check(grew("preparation_completed_in_the_frame"), at + ": a refused plan gives the view back in the same frame, light " + std::to_string(n));
                        if (bits == 2) Check(grew("planned_again_for_other_values"), at + ": other values plan again, light " + std::to_string(n));
                        if (bits == 4) Check(grew("draws_left_out"), at + ": a buffer that is gone leaves its draws out, light " + std::to_string(n));
                        if (bits == 4) Check(holes[n] != 0, at + ": the left-out draws show in the picture, light " + std::to_string(n));
                        if (bits == 8) Check(empty[n] != 0, at + ": the cleared slot is empty, light " + std::to_string(n));
                        if (bits == 4 || bits == 8) std::printf("    pictures that differ %u, empty %u, of 12\n", holes[n], empty[n]);
                        if (bits == 8) Check(grew("slots_cleared"), at + ": a view nobody can draw is cleared, light " + std::to_string(n));
                    }
                }
                // and back: whole, in our hands
(void)memory.Guarded([&] { for (u32 i = 0; i < RunUp; ++i) step(); last = report(); });
                for (u32 n = 0; n < 2; ++n) Check(held[n] && done[n], at + ": ours again after the failures, light " + std::to_string(n));
            }
            if (asked.is_open()) (void)memory.Guarded([&] { asking = true, step(), asking = false; });
            for (u32 n = 0; n < 2; ++n) { // the slot against the game's own picture of this frame
                const auto theirs = reference(n);
                const auto mine = picture(lights[n].dsv);
                if (mine.size() != theirs.size() || mine.empty()) { Check(false, at + ": no picture of light " + std::to_string(n)); continue; }
                const auto d = render::CompareDepth(mine, theirs, N, 1.f);
                ++(d.differing == 0 ? same : differ);
                const auto word = told[n].find(f.Number());
                const std::string wrong = verdicts::Wrong(d.differing, verdicts::Print(mine), verdicts::Print(theirs), word != told[n].end() ? &word->second : nullptr);
                Check(wrong.empty(), "the picture, " + at + " light " + std::to_string(n) + ": " + wrong);
                if (!corrupt && wrong.empty()) connected::Write(f.Number(), "shadow", lights[n].texture, mine);
                explained += d.differing != 0 && wrong.empty();
                std::printf("%s light %u: %llu texels drawn, %llu differ from the game's (largest %.4f)\n", at.c_str(), n, static_cast<unsigned long long>(d.drawn_ours), static_cast<unsigned long long>(d.differing), double(d.max_abs));
            }
            ++frames;
            if (corrupt) break;
        }
        if (corrupt && frames != 0) break;
    }
    if (corrupt) std::printf("%s with draws left out on purpose: %u checks, %u failed\n", failed != 0 ? "FAIL" : "PASS", checks, failed), std::fflush(stdout), std::_Exit(failed != 0);
    const auto flag = [](const char* name) {
        const char* value = std::getenv(name);
        return std::string_view(value ? value : "");
    };
    const auto share = flag("TLG_IGPU_SHARE");
    const bool active = flag("TLG_IGPU") == "1" && (share == "check" || share == "1");
    for (u32 n = 0; n < 2; ++n) {
        const auto& x = of(last, n);
        const u64 shared = x["shared_heads"], audit = x["audited_heads"];
        Check((shared > 0) == (active && n == 1) && x["changed_heads"] == 0 &&
              audit == (share == "check" ? shared : 0), "shared object heads and independent read");
        std::printf("light %u shared %llu heads, audited %llu, changed %s\n", n,
                    static_cast<unsigned long long>(shared), static_cast<unsigned long long>(audit),
                    x["changed_heads"].dump().c_str());
        const u64 drawn = x["views_drawn"], timed = gpu(x), ns = x["totals"]["gpu_ours_whole"]["ns"];
        std::printf("light %u: %llu views drawn, %llu timed by the GPU (mean %.2f ms), %.0f draws a view, taken %llu, buffers not found %llu, refused %s\n", n, static_cast<unsigned long long>(drawn), static_cast<unsigned long long>(timed), timed != 0 ? double(ns) / 1e6 / double(timed) : 0.,
                    x["draws_per_view"].get<double>(), static_cast<unsigned long long>(x["taken"].get<u64>()), static_cast<unsigned long long>(x["lost_buffers"].get<u64>()), x["views_left_to_the_game"].dump().c_str());
        Check(drawn != 0 && timed + 8 >= drawn, "light " + std::to_string(n) + ": the GPU reports what was recorded, " + std::to_string(timed) + " of " + std::to_string(drawn));
    }
    for (u32 n = 0; n < 2; ++n) {
        const auto &x = of(last, n)["hidden"], &us = of(last, n)["us_per_view"];
        std::printf("light %u, culling: %s, left out a view %.1f; planner's part of it %.0f us, of that the contents %.0f us\n", n, x["now"].dump().c_str(), x["left_out_per_view"].get<double>(), us.value("plan_hidden", 0.), us.value("plan_contents", 0.));
        if (x["now"].contains("contradicted")) Check(x["now"]["contradicted"] == 0, "light " + std::to_string(n) + ": no measurement contradicts another");
        Check(x["left_out_per_view"].get<double>() > 1, "light " + std::to_string(n) + ": the culling leaves something out"); // (otherwise nothing above speaks for it)
    }
    std::printf("pictures: %llu the game's bit for bit, %llu not (%llu of them exactly the ones the replay shows to be another material version); lookups not in the dataset: %llu\n", static_cast<unsigned long long>(same), static_cast<unsigned long long>(differ), static_cast<unsigned long long>(explained), static_cast<unsigned long long>(g_not_there.load()));
    Check(last["totals"]["gpu_game_second"]["n"].get<u64>() != 0, "the game's second pass is timed too");
    std::printf("%s the running game's path over a dataset: %u frames, %u checks, %u failed\n", failed == 0 && frames != 0 ? "PASS" : "FAIL", frames, checks, failed);
    std::fflush(stdout), std::_Exit(failed != 0 || frames == 0);
}
