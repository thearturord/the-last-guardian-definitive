// SPDX-License-Identifier: GPL-2.0-or-later
// Private cave burst with TLG_SCENE_CAPTURE_FUR=1. Feed the replay's own
// state into subsequent steps. A single independent frame misses this edge.
#include "../scene_replay/dispatch.h"
#include "native/frame_passes/feather.h"
#include <iostream>

using namespace dataset;
static void check(bool ok, const std::string& why) {
    if (!ok) throw std::runtime_error(why);
}

int main(int argc, char** argv) try {
    if (argc != 2 && argc != 3) return 2;
    const std::string program = "00000000ee29a0b1";
    Set set;
    auto error = set.Open(argv[1]);
    check(error.empty(), error);
    const auto& meta = set.about;
    const auto& frames = meta.at("whole_frames");
    check(meta.value("fur_capture", false) && frames.size() >= 2 && frames.size() == set.frames.size() &&
          !meta.at("given_up").get<int>() && !meta.at("dispatches").at("left_out").get<int>() &&
          !meta.at("dispatches").at("whole_missing_something").get<int>(), "incomplete capture");

    Content content;
    auto& d = content.d;
    d.Open(headless::Pick::Gpu, true, headless::Programs::Materials, true);
    auto sizes = d.gpu.getProperties2<vk::PhysicalDeviceProperties2,
        vk::PhysicalDeviceSubgroupSizeControlProperties>().get<vk::PhysicalDeviceSubgroupSizeControlProperties>();
    const bool ask = sizes.minSubgroupSize <= 64 && sizes.maxSubgroupSize >= 64 &&
                     (sizes.requiredSubgroupSizeStages & vk::ShaderStageFlagBits::eCompute);
    check(ask || (sizes.minSubgroupSize == 64 && sizes.maxSubgroupSize == 64), "need 64 lanes");
    Again original(set, content, 64, ask);
    // Build the product variant from the captured *unmodified* module.
    std::vector<u32> module;
    std::string source;
    for (const auto& q : set.whole) {
        if (q.program != program) continue;
        const auto key = q.whole.at("module").get<std::string>();
        if (source.empty()) {
            source = key;
            auto bytes = set.Bytes(Set::Of(key));
            check(bytes.size() == 144836, "unexpected reference module");
            module.resize(bytes.size()/4);
            std::memcpy(module.data(), bytes.data(), bytes.size());
            auto wrong = module;
            wrong.back() ^= 1;
            auto trial = wrong;
            check(!igpu::CompactFeatherForces(trial) && trial==wrong, "changed unknown program");
            check(igpu::CompactFeatherForces(module), "not an original feather module");
            trial = module;
            check(!igpu::CompactFeatherForces(trial) && trial==module, "double patch");
        }
        check(key == source, "mixed programs");
    }
    check(!module.empty(), "no feather dispatch");
    if (argc == 3) {
        std::ofstream out(argv[2],std::ios::binary);
        check(bool(out.write(reinterpret_cast<const char*>(module.data()),module.size()*4)), "save SPIR-V");
    }
    Again candidate(set, content, 64, ask, program, module);
    auto& replay = candidate;

    using History = std::map<std::pair<u64,u64>,std::vector<u8>>;
    History previous;
    u64 links{}, jobs{}, bytes{}, controls{}, changed{};
    for (std::size_t f = 0; f < frames.size(); ++f) {
        const auto& frame = frames.at(f);
        const auto expected = frame.at("observed").at(program).get<unsigned>();
        check(frame.at("n") == f && frame.at("seen_to_the_end").get<bool>() &&
              expected && frame.at("came_by").at(program) == expected, "missing dispatch");
        History current;
        for (const auto& q : set.whole) {
            if (q.program != program || q.whole.at("frame") != f) continue;
            const auto& b = q.bindings;
            check(b.size() == 14 && b[3].bytes == 32 && b[12].bytes == 6400 && q.whole.at("subgroup") == 64,
                  "unexpected feather layout");
            for (unsigned i=0; i<b.size(); ++i)
                check(b[i].written == ((i>=5 && i<=7) || i==13), "unexpected writes");
            Change test;
            if (f) {
                auto it = previous.find({b[2].address, b[2].bytes});
                check(it != previous.end() && it->second == set.Bytes(b[2].piece), "history mismatch");
                test.buffers.emplace(2, std::move(it->second));
                previous.erase(it);
                ++links;
            }
            auto run = replay.Run(q, test);
            check(run.refused.empty() && run.bytes && !run.bytes_differ && run.wrote.size()==4,
                  "output at order "+std::to_string(q.order)+" "+run.refused+run.first);
            ++jobs;
            bytes += run.bytes;
            if (current.empty()) {
                // Both paths must agree even if the second half alone is active.
                for (u32 n : {0u,1u,31u,63u,64u,65u,85u,99u,100u,101u}) for (int mask=0; mask<4; ++mask) {
                    Change variant = test;
                    for (int i : {3,12}) variant.buffers[i] = set.Bytes(b[i].piece);
                    check(variant.buffers[3].size()==32 && variant.buffers[12].size()==6400,
                          "missing force bytes");
                    std::memcpy(variant.buffers[3].data(), &n, sizeof n);
                    auto packet = q;
                    if (n>100) {
                        // The shader must revert to its original loop, never truncate
                        // an extended table. Supply a real extra record for both runs.
                        auto& table = variant.buffers[12];
                        table.resize(n*64);
                        std::memcpy(table.data()+6400, table.data(), 64);
                        packet.bindings[12].bytes = table.size();
                    }
                    for (unsigned i=0; i<n; ++i) {
                        auto& flag = variant.buffers[12][i*64+61]; // bit 8 in word 15
                        bool on = mask==1 || (mask==2 && (i&1)) || (mask==3 && i>=64);
                        flag = (flag & 0xfe) | on;
                    }
                    auto ref = original.Run(packet, variant);
                    auto result = replay.Run(packet, variant);
                    check(ref.refused.empty() && result.refused.empty() && ref.wrote==result.wrote,
                          "candidate disagrees on modified forces");
                    ++controls;
                    changed += ref.wrote != run.wrote;
                }
            }
            check(current.emplace(std::pair{b[13].address,b[13].bytes},std::move(run.wrote.at(13))).second,
                  "duplicate history output");
        }
        check(previous.empty() && current.size()==expected, "unpaired histories or missing jobs");
        previous = std::move(current);
    }
    check(links && changed && !d.validation, "no history, insensitive controls or Vulkan validation error");
    std::cout << "PASS " << jobs << " updates, " << bytes << " bytes, " << links << " carried histories, "
              << controls << " force cases (" << changed << " changed output)\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "FAIL " << e.what() << '\n';
    return 1;
}
