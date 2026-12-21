// SPDX-License-Identifier: GPL-2.0-or-later
// Does the wetness pass's force step change anything when no force can act? The game's own shaders (files of the user's shader cache, not part of the repository) on this machine's
// device, over force lists a dataset kept (wet DATASET --forces FILE) and every wetness a half float can hold. And what the step costs at the cave's sizes.
//   wet_force FORCES VERTICES FORCE.spv FORCE2.spv [OTHER.spv ...]
#include "wet_device.h"
int main(int argc, char** argv) {
    if (argc < 5) return std::puts("wet_force FORCES VERTICES FORCE.spv FORCE2.spv [OTHER.spv ...]"), 2;
    std::vector<List> lists; { std::ifstream in{argv[1], std::ios::binary}; List l; while (in.read(reinterpret_cast<char*>(&l), sizeof l)) lists.push_back(l); }
    if (lists.empty()) return std::puts("FAIL no force lists"), 1;
    const u32 total = static_cast<u32>(std::atoi(argv[2])), all = std::max(total, 65536u);
    Gpu g;
    Buffer positions = g.Make(32ull * all), constants = g.Make(4096), forces = g.Make(128 * 64), first = g.Make(4ull * all), second = g.Make(4ull * all), words = g.Make(65536);
    const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}; std::memcpy(constants.at, identity, 64);
    const float colour[4] = {0.25f, 0.5f, 0.75f, 1.f}; std::memcpy(constants.at + 64, colour, 16);
    for (u32 i = 0; i < 16384; ++i) reinterpret_cast<u32*>(words.at)[i] = all; // (the second program's sizes)
    const std::vector<Buffer> bound{positions, constants, forces, first, second, words};
    const Program force{g, argv[3], bound}, force2{g, argv[4], {positions, constants, forces, second, first, words}}; // (the second program writes the wetness at its other view)
    int bad = 0; u64 checked = 0; u32 acting = 0, seen = 0;
    const auto check = [&](const List& l, const Program& p, const char* what, bool expect_same) {
        // vertices lie where the list's own forces are: a force that acts reaches some of them
        for (u32 i = 0; i < 65536; ++i) {
            float at[8]{}; std::memcpy(at, l.records.data() + 64 * (i % l.count), 12); for (int k = 0; k < 3; ++k) at[k] += 0.1f * static_cast<float>(static_cast<int>(i / l.count * (k + 3)) % 7 - 3);
            std::memcpy(positions.at + 32ull * i, at, 32); reinterpret_cast<u16*>(first.at)[i] = static_cast<u16>(i);
        }
        std::memcpy(forces.at, l.records.data(), 128 * 64); const u32 n = static_cast<u32>(l.count); std::memcpy(constants.at + 80, &n, 4); std::memset(second.at, 0xab, 4 * 65536);
        (void)p.Run(g, 65536);
        u32 changed = 0, painted = 0, strange = 0;
        for (u32 i = 0; i < 65536; ++i) { const u16 v = reinterpret_cast<const u16*>(first.at)[i]; if (v != i) ++(i <= 0x3c00 ? changed : strange); painted += reinterpret_cast<const u32*>(second.at)[i] != 0xabababab; }
        checked += 65536;
        const bool same = changed == 0 && painted == 0;
        if (same != expect_same) { if (++bad <= 10) std::printf("FAIL %s, frame %llu: %u of 15,361 wetnesses 0..1 changed, %u painted; expected %s\n", what, static_cast<unsigned long long>(l.frame), changed, painted, expect_same ? "none" : "some"); }
        return std::array<u32, 3>{changed, painted, strange};
    };
    std::array<u32, 3> last{};
    for (const List& l : lists) {
        const bool idle = Core::WetRule::NoForceActs(l.records.data(), static_cast<u32>(l.count));
        ++seen, acting += !idle;
        if (idle) last = check(l, force, "force", true), (void)check(l, force2, "force and paint", true);
        List loud = l; // control: the same list where one force may act, with a strength: the rule must say so and the shaders must change something
        for (const u32 flag : {0x81u, 0x101u, 0x90u}) {
            const float strength = -1.f, radius[2] = {5.f, 0.f}; const u32 at = 64 * static_cast<u32>(l.frame % l.count);
            std::memcpy(loud.records.data() + at + 56, &strength, 4), std::memcpy(loud.records.data() + at + 60, &flag, 4), std::memcpy(loud.records.data() + at + 12, radius, 4), std::memcpy(loud.records.data() + at + 28, radius + 1, 4);
            const float paint = 1.f; std::memcpy(loud.records.data() + at + 48, &paint, 4), std::memcpy(loud.records.data() + at + 32, &paint, 4); // (what the second program paints with)
            if (Core::WetRule::NoForceActs(loud.records.data(), static_cast<u32>(l.count))) ++bad, std::puts("FAIL the rule overlooked a force");
            if ((flag & 0x10) == 0) (void)check(loud, force, "control", false); else (void)check(loud, force2, "control, paint", false);
        }
    }
    std::printf("%u lists, %u with a force that may act; %llu results compared; wetnesses outside 0..1 the idle step rewrites: %u of 50,175 (none of the pass's programs writes such a value)\n", seen, acting, static_cast<unsigned long long>(checked), last[2]);
    // the cost: the cave's vertices in one dispatch, the list of the last frame
    const List& l = lists.back(); std::memcpy(forces.at, l.records.data(), 128 * 64); const u32 n = static_cast<u32>(l.count); std::memcpy(constants.at + 80, &n, 4); std::memset(first.at, 0, 4ull * all);
    const auto time = [&](const Program& p, const char* what) { (void)p.Run(g, total, 40); std::vector<double> t; for (int i = 0; i < 9; ++i) t.push_back(p.Run(g, total, 8) / 8); std::ranges::sort(t); std::printf("%-28s %s: %.3f ms (%.3f .. %.3f) for %u vertices\n", what, p.name.c_str(), t[4], t[0], t[8], total); };
    time(force, "force, the game's list");
    const u32 none = 0; std::memcpy(constants.at + 80, &none, 4); time(force, "force, an empty list");
    for (int i = 5; i < argc; ++i) time(Program{g, argv[i], bound}, "other");
    std::puts(bad == 0 ? "OK" : "FAIL"); return bad != 0;
}
