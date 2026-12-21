// SPDX-License-Identifier: GPL-2.0-or-later
// Private input: the unmodified cdb2ad36 translation. Output: scratch SPIR-V.
#include "../scene_replay/wet_device.h"
#include "native/wetness/elapse.h"
#include <limits>

int main(int argc, char** argv) {
    if (argc != 3 || std::string(argv[1]) == argv[2]) return 2;
    std::ifstream in(argv[1], std::ios::binary | std::ios::ate);
    if (!in || in.tellg() != 4724) return 2;
    std::vector<u32> module(4724 / 4);
    in.seekg(0);
    if (!in.read(reinterpret_cast<char*>(module.data()), 4724)) return 2;
    const auto patch = Core::WetRule::DeferDryAlpha;
    auto wrong = module;
    wrong.back() ^= 1;
    auto trial = wrong;
    if (patch(trial) || trial != wrong || !patch(module)) return 1;
    trial = module;
    if (patch(trial) || trial != module) return 1;
    if (!std::ofstream(argv[2], std::ios::binary).write(reinterpret_cast<char*>(module.data()), module.size()*4)) return 2;

    Gpu gpu;
    constexpr u32 count = 65536 + 256;
    auto vertices = gpu.Make(count*32), wet = gpu.Make(count*2), decay = gpu.Make(16), flat = gpu.Make(64);
    std::vector<Buffer> bindings{vertices, wet, decay, flat};
    Program reference(gpu, argv[1], bindings), changed(gpu, argv[2], bindings);
    std::vector<u16> input(count), expected(count);
    auto* out = reinterpret_cast<u16*>(wet.at);
    for (u32 i = 0; i < count; ++i) {
        input[i] = static_cast<u16>(i);
        reinterpret_cast<u32*>(vertices.at)[8*i+4] = i << 24;
    }
    unsigned cases = 0;
    auto check = [&](u32 n, float rate, float dt) {
        reinterpret_cast<u32*>(flat.at)[6] = n;
        std::memcpy(decay.at, &rate, 4);
        std::memcpy(decay.at+4, &dt, 4);
        std::copy(input.begin(), input.end(), out);
        reference.Run(gpu, n);
        std::copy_n(out, count, expected.begin());
        std::copy(input.begin(), input.end(), out);
        changed.Run(gpu, n);
        if (!std::equal(expected.begin(), expected.end(), out) ||
            !std::equal(input.begin()+n, input.end(), out+n)) std::exit(1);
        ++cases;
    };
    for (float rate : {0.f, 1.f, -1.f, 1e-39f, 1e30f, std::numeric_limits<float>::quiet_NaN()})
        for (float dt : {1.f, -1.f, 0.f, .016f}) check(65537, rate, dt);
    std::fill_n(input.begin(), 65536, 0);
    check(65536, .05f, .03f);
    if (std::any_of(out, out+65536, [](u16 v){return v != 0;})) return 1;
    check(65536, -1.f, 1.f);
    if (!out[0] || out[255] != 0x3c00) return 1; // negative decay adds wetness, even at zero
    for (u32 i = 0; i < count; i += 3) input[i] = 0x3800;
    for (u32 n : {1u, 255u, 256u, 257u, count}) check(n, .05f, .03f);
    std::printf("PASS Elapse %u cases, including all half values and mixed tails\n", cases);
}
