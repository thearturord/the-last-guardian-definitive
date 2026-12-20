// SPDX-License-Identifier: GPL-2.0-or-later
// The bloom stage's planner without a device (native/bloom/plan.h): the cave's plan, each deliberately broken version refused for its
// reason, why the declarations name single levels, and the bloom carried into the next frame's plan.
#include <algorithm>
#include <cstdio>
#include <string_view>
#include "bloom/plan.h"

namespace {
int failed = 0;
void Expect(bool ok, const char* what) {
    if (!ok) ++failed, std::printf("FAIL %s\n", what);
}
bloom::Facts Cave() {
    using bloom::Tex;
    bloom::Facts f;
    const auto set = [&](Tex t, bloom::Image s, bloom::u32 mips, bloom::u64 storage) { f.tex[static_cast<bloom::u32>(t)] = {s, mips, storage}; };
    for (auto [t, s] : {std::pair{Tex::B, 31095ull}, {Tex::X, 31112ull}, {Tex::A, 31120ull}, {Tex::Y, 31104ull}}) set(t, {160, 90, 122}, 5, s);
    set(Tex::Input2, {320, 180, 122}, 1, 31190);
    set(Tex::Scene, {320, 180, 122}, 1, 31027);
    set(Tex::Params, {320, 180, 37}, 1, 31024);
    f.brightBytes = {16, 16};
    f.blurBytes.fill(16);
    return f;
}
} // namespace

int main() {
    using namespace bloom;
    const char* why = nullptr;
    const auto plan = PlanBloom(Cave(), why);
    Expect(plan.has_value(), "the cave's bloom plans");
    if (!plan) return std::puts("FAIL"), 1;
    // the game's twelve dispatches, groups and blocks (m4ref1 frames 1 and 2)
    const std::array<std::array<u32, 3>, Steps> groups{{{10, 6, 1}, {3, 2, 1}, {3, 2, 1}, {5, 3, 1}, {5, 3, 1}, {5, 3, 1}, {10, 6, 1}, {10, 6, 1}, {10, 6, 1},
                                                        {20, 12, 1}, {20, 12, 1}, {20, 12, 1}}};
    const std::array<u64, Steps> programs{Bright, BlurX, BlurY, Add, BlurX, BlurY, Add, BlurX, BlurY, Add, BlurX, BlurY};
    for (u32 i = 0; i < Steps; ++i) Expect(plan->steps[i].groups == groups[i] && plan->steps[i].program == programs[i], "the game's order and groups");
    Expect(plan->steps[3].constants == std::array<u32, 4>{40, 22, 2, 3}, "the first add: 40x22, bright mip 2 (MipLevel0), bloom mip 3 (MipLevel1)");
    Expect(plan->steps[1].constants == std::array<u32, 4>{20, 11, 3, 4}, "the first blur samples mip 3 into 20x11 (MipLevel1 = 4, not read)");
    const auto refused = [&](auto change, std::string_view expected) {
        auto f = Cave();
        change(f);
        const char* text = nullptr;
        return !PlanBloom(f, text) && text != nullptr && std::string_view{text} == expected;
    };
    const auto at = [](Facts& f, Tex t) -> Facts::Picture& { return f.tex[static_cast<u32>(t)]; };
    Expect(refused([&](Facts& f) { at(f, Tex::X).mips = 3; }, "pyramid_levels"), "a pyramid with three levels");
    Expect(refused([&](Facts& f) { at(f, Tex::A).shape.format = 97; }, "pyramid_shape"), "another format");
    Expect(refused([&](Facts& f) { at(f, Tex::Scene).shape.width = 640; }, "scene_shape"), "another scene size");
    Expect(refused([&](Facts& f) { at(f, Tex::Params).shape.format = 122; }, "input_shape"), "another input format");
    Expect(refused([&](Facts& f) { f.blurBytes[4] = 32; }, "block_size"), "another block size");
    Expect(refused([&](Facts& f) { at(f, Tex::A).storage = at(f, Tex::X).storage; }, "targets_share_storage"), "two pyramids in one texture");
    Expect(refused([&](Facts& f) { at(f, Tex::Scene).storage = at(f, Tex::Y).storage; }, "target_is_an_input"), "the bloom as the scene");
    Expect(refused([&](Facts& f) { at(f, Tex::Params).storage = 0; }, "storage_unknown"), "storage nobody names");
    // Why single levels: a blur declared over the five-level view it binds reads mip 4, which no declared write makes this frame. With
    // the pyramid not published (Pending) the planner refuses it; with single levels it does not.
    {
        using namespace render;
        ResourceTable table({1, 1, 1});
        const Key a{1, 1, 1, Kind::Resource}, x{1, 2, 1, Kind::Resource};
        for (Key k : {a, x}) {
            table.Set({k, 1, 1, std::make_shared<Backing>(Backing{k.index, 0, 160 * 90 * 8, 1}), Readiness::Pending, k.index == 1 ? 1u : 2u, true,
                       Provenance::Fixture, Owner::Borrowed, 160, 90, 122, 5, 1});
        }
        const auto level = [](u32 m, u32 n = 1) { return Part{.mip = m, .mip_end = m + n, .layer = 0, .layer_end = 1}; };
        std::vector<PassDecl> exact{{"add", {{.resource = a, .stage = Stage::Compute, .write = true, .part = level(0, 4)}}},
                                    {"blur x", {{.resource = a, .stage = Stage::Compute, .part = level(2)}, {.resource = x, .stage = Stage::Compute, .write = true, .part = level(2)}}}};
        Expect(ok(PlanFrame(exact, table)), "a read of the one level written");
        auto five = exact;
        five[1].uses[0].part = level(0, 5);
        Expect(!ok(PlanFrame(five, table)), "a five-level read where four levels are written is refused");
    }
    // The bloom carried into the next frame: the next interval's Post 2 reads Y before that interval's bloom writes it again
    {
        using namespace render;
        const Key y{1, static_cast<u32>(Tex::Y), 1, Kind::Resource};
        Expect(std::any_of(plan->after.uses.begin(), plan->after.uses.end(), [&](const CarriedUse& u) { return u.resource == y && u.write; }),
               "the plan leaves the bloom's writes for the next frame");
        ResourceTable table({1, 2, 1});
        table.Set({y, 1, 1, std::make_shared<Backing>(Backing{31104, 0, 160 * 90 * 8, 1}), Readiness::Ready, 0, true, Provenance::Fixture, Owner::Borrowed, 160, 90,
                   122, 5, 1});
        const std::vector<PassDecl> next{{"post 2", {{.resource = y, .stage = Stage::Compute, .part = {.mip = 0, .mip_end = 1, .layer = 0, .layer_end = 1}}}}};
        const auto p = PlanFrame(next, table, {}, plan->after);
        Expect(ok(p), "the next frame's Post 2 plans on the carried bloom");
        if (ok(p)) Expect(!std::get<FramePlan>(p).steps.at(0).before.empty(), "and waits for the bloom's writes of the frame before (a barrier on Y)");
    }
    // the game's slots: the add binds the bright pyramid in slot 0 and the bloom in slot 1 (not the recordings' image order)
    {
        const Slots add = SlotsOf(plan->steps[3]), bright = SlotsOf(plan->steps[0]), blur = SlotsOf(plan->steps[2]);
        Expect(add.srv[0] == Tex::B && add.srv[1] == Tex::Y && add.uav == Tex::A && add.uav_mip == 2, "the add's slots");
        Expect(bright.srv[0] == Tex::Scene && bright.srv[2] == Tex::Params && bright.srv[4] == Tex::Input2 && bright.uav_count == 4, "the bright pass's slots");
        Expect(blur.srv[0] == Tex::X && blur.uav == Tex::Y && blur.uav_mip == 3, "the first vertical blur's slots");
        Expect(refused([](Facts&) {}, "") == false && !PlanBloom(Cave(), why, 0, {}, true) && std::string_view{why} == "five_levels", "the five-level variant is refused");
    }
    Expect(refused([&](Facts& f) { at(f, Tex::Y).mips = 4; }, "pyramid_levels"), "short sampling view");
    Expect(refused([&](Facts& f) { at(f, Tex::Scene).mips = 2; }, "scene_shape"), "scene view over two levels");
    Expect(refused([&](Facts& f) { std::swap(at(f, Tex::Params), at(f, Tex::Input2)); }, "input_shape"), "transposed input slots");
    // Inject after planning so a wrong command reaches the picture check.
    for (u32 fault : {Fault::AddSameLevel, Fault::SkipBlurY2, Fault::BlurYFromAdd}) Expect(PlanBloom(Cave(), why, fault).has_value(), "a fault still plans");
    std::printf("%s bloom planner: the cave's twelve dispatches, 11 refusals, the game's slots, single-level declarations, the bloom carried into the next frame\n", failed ? "FAIL" : "PASS");
    return failed ? 1 : 0;
}
