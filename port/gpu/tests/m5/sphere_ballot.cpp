// SPDX-License-Identifier: GPL-2.0-or-later
// Independent expected list, including partially filled output and untouched suffix.
#include "../scene_replay/wet_device.h"

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    Gpu gpu;
    constexpr u32 capacity = 1675;
    auto selection = gpu.Make(16), planes = gpu.Make(16 + 9*96), records = gpu.Make(128*capacity);
    auto draws = gpu.Make(9*24), visible = gpu.Make(capacity*4);
    Program shader(gpu, argv[1], {selection, planes, records, draws, visible});
    auto* select = reinterpret_cast<u32*>(selection.at);
    auto* args = reinterpret_cast<u32*>(draws.at);
    auto* ids = reinterpret_cast<u32*>(visible.at);
    auto* xyz = reinterpret_cast<float*>(records.at);
    for (u32 camera = 0; camera < 9; ++camera)
        reinterpret_cast<float*>(planes.at)[4 + 24*camera] = 1.f;
    unsigned cases = 0;
    for (u32 n : {1u, 31u, 32u, 63u, 64u, 65u, 511u, 512u, 513u, 1024u, 1473u, capacity}) {
        for (u32 mode : {0u, 1u, 2u, 3u}) for (u32 initial : {0u, 7u, capacity-3, capacity}) {
            const u32 first = n < capacity ? 13 : 0;
            const u32 camera = cases % 9;
            select[0] = first;
            select[1] = first+n-1;
            select[2] = camera;
            std::fill_n(args, 54, 0x77777777);
            args[camera*6+1] = initial;
            std::fill_n(ids, capacity, 0xbabababa);
            std::vector<u32> expected(ids, ids+capacity), expectedArgs(args, args+54);
            auto& count = expectedArgs[camera*6+1];
            for (u32 i = 0; i < capacity; ++i) {
                const bool keep = mode == 0 || (mode == 2 && i%5 != 0) || (mode == 3 && i%127 == 1);
                xyz[32*i+3] = keep ? 1.f : 2.f;
                if (keep && i >= first && i < first+n && count < capacity) expected[count++] = i;
            }
            // One group. The helper supplies 1 as the low byte offset, which
            // converts to zero whole words in each binding.
            shader.Run(gpu, 1);
            if (!std::equal(expected.begin(), expected.end(), ids) ||
                !std::equal(expectedArgs.begin(), expectedArgs.end(), args)) {
                std::printf("FAIL n=%u mode=%u initial=%u camera=%u\n", n, mode, initial, camera);
                return 1;
            }
            ++cases;
        }
    }
    std::printf("PASS sphere arguments and ordered lists, %u cases\n", cases);
}
