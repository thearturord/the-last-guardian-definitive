// SPDX-License-Identifier: GPL-2.0-or-later
// L5. Same captured work, one queue vs an explicit fork and join. Standalone,
// no window or game. Repeating the sampled wetness packets scales the load,
// it does not reconstruct the unsampled dispatches.
#include "dispatch.h"
#include <iostream>
#include <set>
#include <stdexcept>
using namespace dataset;
using headless::Vk;
namespace {
void Require(bool ok, const std::string& msg) {
    if (!ok) throw std::runtime_error(msg);
}
constexpr auto all = vk::PipelineStageFlagBits2::eAllCommands;
constexpr auto rw = vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eMemoryRead;
constexpr auto general = vk::ImageLayout::eGeneral;
constexpr vk::ImageSubresourceRange colour{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
constexpr std::array<u32, 3> fog{0x572b61b9, 0x8bcef68b, 0x8d146043};
constexpr std::array<u32, 4> wet{0xcdb2ad36, 0x07d8296d, 0x08d09057, 0x3cc5f11c};
struct FogFrame {
    std::array<const Dispatch*, 3> stage{};
    std::vector<const Dispatch*> work;
};
bool Independent(const Dispatch& volume, const Dispatch& other) {
    for (const auto& a : volume.bindings) for (const auto& b : other.bindings) {
        if (!a.written && !b.written) continue;
        if (!a.address || !b.address || !a.bytes || !b.bytes || a.address + a.bytes < a.address ||
            b.address + b.bytes < b.address || (a.address < b.address + b.bytes && b.address < a.address + a.bytes)) return false;
    }
    for (const auto& a : volume.whole.at("images")) for (const auto& b : other.whole.at("images"))
        if (a.at("texture") == b.at("texture")) return false; // ownership even on read/read
    return true;
}
struct Interval {
    headless::Device& d;
    vk::Queue async;
    vk::CommandPool pool;
    vk::Semaphore start, done;
    vk::QueryPool times;
    explicit Interval(headless::Device& d) : d(d) {
        async = d.device.getQueue(d.computeFamily, 0);
        pool = Vk(d.device.createCommandPool({.queueFamilyIndex = d.computeFamily}));
        start = Vk(d.device.createSemaphore({}));
        done = Vk(d.device.createSemaphore({}));
        times = Vk(d.device.createQueryPool({.queryType = vk::QueryType::eTimestamp, .queryCount = 6}));
    }
    ~Interval() {
        d.device.destroyQueryPool(times);
        d.device.destroySemaphore(start);
        d.device.destroySemaphore(done);
        d.device.destroyCommandPool(pool);
    }
    vk::CommandBuffer Begin(bool compute = false) {
        auto cb = Vk(d.device.allocateCommandBuffers({.commandPool = compute ? pool : d.pool, .level = vk::CommandBufferLevel::ePrimary, .commandBufferCount = 1}))[0];
        Vk(cb.begin(vk::CommandBufferBeginInfo{.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit}));
        return cb;
    }
    // A matched release/acquire for every distinct exclusive resource. No
    // changing layouts and no graphics stage bits on the compute family.
    void Transfer(vk::CommandBuffer cb, const Again::Chain& volume, const json& images, bool toCompute, bool release) {
        if (d.sharedFamilies[1]) return;
        const u32 src = toCompute ? 0 : d.computeFamily, dst = toCompute ? d.computeFamily : 0;
        std::vector<vk::ImageMemoryBarrier2> im;
        std::vector<vk::BufferMemoryBarrier2> buf;
        std::set<vk::Image> seen;
        size_t i = 0;
        for (auto [handle, write] : volume.accesses.at(0)) {
            const auto format = static_cast<vk::Format>(images.at(i++).at("format").get<u32>());
            if (!seen.insert(handle).second) continue;
            auto range = colour;
            range.levelCount = VK_REMAINING_MIP_LEVELS;
            range.layerCount = VK_REMAINING_ARRAY_LAYERS;
            if (format == vk::Format::eD32Sfloat) range.aspectMask = vk::ImageAspectFlagBits::eDepth;
            im.push_back({.oldLayout = general, .newLayout = general, .image = handle, .subresourceRange = range});
        }
        for (auto b : std::set<vk::Buffer>(volume.buffers.begin(), volume.buffers.end()))
            buf.push_back({.buffer = b, .offset = 0, .size = VK_WHOLE_SIZE});
        auto fill = [&](auto& barriers) {
            for (auto& b : barriers) {
                b.srcQueueFamilyIndex = src;
                b.dstQueueFamilyIndex = dst;
                if (release) { b.srcStageMask = all; b.srcAccessMask = rw; }
                else { b.dstStageMask = all; b.dstAccessMask = rw; }
            }
        };
        fill(im);
        fill(buf);
        cb.pipelineBarrier2({.bufferMemoryBarrierCount = u32(buf.size()), .pBufferMemoryBarriers = buf.data(),
                             .imageMemoryBarrierCount = u32(im.size()), .pImageMemoryBarriers = im.data()});
    }
    void Submit(vk::Queue q, vk::CommandBuffer cb, vk::Semaphore wait = {}, vk::Semaphore signal = {}) {
        Vk(cb.end());
        const vk::SemaphoreSubmitInfo a{.semaphore = wait, .stageMask = all}, b{.semaphore = signal, .stageMask = all};
        const vk::CommandBufferSubmitInfo command{.commandBuffer = cb};
        Vk(q.submit2(vk::SubmitInfo2{.waitSemaphoreInfoCount = wait ? 1u : 0u, .pWaitSemaphoreInfos = &a,
                                     .commandBufferInfoCount = 1, .pCommandBufferInfos = &command,
                                     .signalSemaphoreInfoCount = signal ? 1u : 0u, .pSignalSemaphoreInfos = &b}));
    }
    void Run(const Again::Chain& chain, const Again::Chain& work, const json& images, bool dual, bool omit, int frame, int round) {
        for (auto& s : *work.scratch) std::memcpy(s.buffer->As<u8>(), s.before.data(), s.before.size());
        const auto pre = Begin(), aux = dual ? Begin(true) : pre, overlap = dual ? Begin() : pre, tail = dual ? Begin() : pre;
        pre.resetQueryPool(times, 0, 6);
        headless::Device::Everything(pre);
        for (auto [id, image] : chain.products) pre.clearColorImage(image, general, vk::ClearColorValue{}, colour);
        headless::Device::Everything(pre);
        pre.writeTimestamp2(all, times, 0);
        if (dual) {
            Transfer(pre, chain, images, true, true);
            Transfer(aux, chain, images, true, false);
        }
        aux.writeTimestamp2(all, times, 1);
        if (!omit) chain.commands[0](aux);
        aux.writeTimestamp2(all, times, 2);
        if (dual) Transfer(aux, chain, images, false, true);
        else headless::Device::Everything(overlap);
        overlap.writeTimestamp2(all, times, 3);
        for (const auto& record : work.commands) record(overlap);
        overlap.writeTimestamp2(all, times, 4);
        if (dual) Transfer(tail, chain, images, false, false);
        headless::Device::Everything(tail);
        tail.writeTimestamp2(all, times, 5);
        for (int i : {1, 2}) {
            chain.commands[i](tail);
            headless::Device::Everything(tail);
        }
        if (dual) {
            Submit(d.queue, pre, {}, start);
            Submit(async, aux, start, done);
            Submit(d.queue, overlap);
            Submit(d.queue, tail, done);
        } else Submit(d.queue, pre);
        Vk(d.device.waitIdle());
        Require(!d.validation, "validation error");
        std::array<u64, 6> t{};
        Vk(d.device.getQueryPoolResults(times, 0, 6, sizeof t, t.data(), sizeof(u64), vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWait));
        Require(t[0] <= t[1] && t[1] <= t[2] && t[2] <= t[5] && t[0] <= t[3] && t[3] <= t[4] && t[4] <= t[5], "unordered timestamps");
        const auto lo = std::max(t[1],t[3]), hi = std::min(t[2],t[4]);
        const double ms = d.gpu.getProperties().limits.timestampPeriod * 1e-6;
        if (round >= 0) std::printf("sample %d %d %d %.6f %.6f %.6f %.6f\n", frame, round, dual, (t[5]-t[0])*ms, (t[2]-t[1])*ms, (t[4]-t[3])*ms, (hi>lo ? hi-lo : 0)*ms);
        for (auto& s : *work.scratch)
            Require(!std::memcmp(s.buffer->As<u8>(), s.after.data(), s.after.size()), "wetness output mismatch");
        if (dual) {
            d.device.freeCommandBuffers(pool, aux);
            d.device.freeCommandBuffers(d.pool, overlap);
            d.device.freeCommandBuffers(d.pool, tail);
        }
        d.device.freeCommandBuffers(d.pool, pre);
    }
};
}
int main(int argc, char** argv) try {
    const bool shared = argc >= 3 && std::string(argv[argc-1]) == "--shared";
    if (shared) --argc;
    Require(argc >= 2 && argc <= 4, "fog_lane DATASET [--time] [copies] [--shared]");
    const bool timed = argc >= 3 && std::string(argv[2]) == "--time";
    const int copies = argc == 4 ? std::stoi(argv[3]) : 1;
    Require((argc == 2 || timed) && copies > 0 && copies <= 64, "bad options");
    Set set;
    if (auto why = set.Open(argv[1]); !why.empty()) throw std::runtime_error(why);
    std::map<u32, FogFrame> frames;
    for (const auto& dispatch : set.whole) {
        const auto key = std::stoul(dispatch.program, nullptr, 16);
        const auto it = std::ranges::find(fog, key);
        if (it == fog.end() && std::ranges::find(wet, key) == wet.end()) continue;
        FogFrame& f = frames[dispatch.whole.at("frame").get<u32>()];
        if (it == fog.end()) f.work.push_back(&dispatch);
        else Require(!std::exchange(f.stage[it-fog.begin()], &dispatch), "duplicate fog dispatch");
    }
    Require(frames.size() == 6, "expected the six complete m4fog1 frames");
    Content content;
    auto& d = content.d;
    d.Open(headless::Pick::Gpu, !timed, headless::Programs::Materials, !timed, true);
    if (shared) d.sharedFamilies = {0, d.computeFamily};
    const auto size = d.gpu.getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceSubgroupSizeControlProperties>().get<vk::PhysicalDeviceSubgroupSizeControlProperties>();
    const bool ask = size.maxSubgroupSize >= 64 && (size.requiredSubgroupSizeStages & vk::ShaderStageFlagBits::eCompute);
    Again again(set, content, ask || (size.minSubgroupSize == 64 && size.maxSubgroupSize == 64) ? 64 : 0, ask);
    Interval interval(d);
    std::vector<u8> history;
    u64 previous{};
    u64 checked{}, controls{}, changedBuffers{};
    for (const auto& [index, f] : frames) {
        Require(std::ranges::all_of(f.stage, [](auto p){return p;}) && f.work.size() == 12, "incomplete frame");
        Require(index < frames.size() && f.stage[1]->order < f.stage[2]->order, "invalid frame or follower order");
        for (u32 shader : wet) {
            Require(std::ranges::count_if(f.work, [shader](auto p) { return std::stoul(p->program, nullptr, 16) == shader; }) == 3,
                    "incomplete wetness shader sample");
        }
        const auto& volume = *f.stage[0];
        const auto& images = volume.whole.at("images");
        Require(images.size() == 10 && images.at(9).at("written") && volume.bindings.size() == 6, "volume layout");
        constexpr std::array<u32, 10> formats{126,126,126,126,44,44,44,139,97,97};
        for (size_t i = 0; i < formats.size(); ++i)
            Require(images.at(i).at("format") == formats[i] && images.at(i).at("written") == (i == 9), "unsupported volume image");
        Require(std::ranges::none_of(volume.bindings, [](const auto& b) { return b.written || !b.bytes || !b.address; }),
                "unsupported volume buffer");
        if (previous) Require(images.at(8).at("texture") == previous && set.Bytes(Set::Of(images.at(8).at("before"))) == history, "history discontinuity");
        for (auto p : f.work) {
            Require(Independent(volume, *p), "wetness aliases fog");
            auto broken = *p;
            broken.bindings.push_back({volume.bindings.front().address + 1, 1, true, {}});
            Require(!Independent(volume, broken), "missed conflicting byte");
            broken = *p;
            broken.whole.at("images").push_back(images.at(0));
            Require(!Independent(volume, broken), "missed image ownership");
            Require(p->order > volume.order && p->order < f.stage[1]->order, "unrelated interval");
        }
        Again::Chain chain, work;
        std::vector<Again::Scratch> scratch;
        work.scratch = &scratch;
        for (auto p : f.stage) {
            Change change{.blank_targets = true};
            if (previous && p == &volume) change.textures[previous] = history;
            auto out = again.Run(*p, change, &chain);
            Require(out.refused.empty() && out.texels && !out.differ, "reference failed " + p->program + " " + out.refused);
        }
        Require(chain.products.size() == 3 && chain.accesses[1].at(2).first == chain.products.at(images[9]["texture"]) &&
                chain.accesses[2].at(1).first == chain.accesses[1].at(0).first, "unlinked consumer");
        // The followers always run on graphics. Take only the first dispatch's buffers.
        Require(chain.buffers.size() >= volume.bindings.size(), "incomplete volume bindings");
        chain.buffers.resize(volume.bindings.size());
        for (int copy = 0; copy < copies; ++copy) for (auto p : f.work) {
            auto out = again.Run(*p, {}, &work);
            Require(out.refused.empty() && out.bytes && !out.bytes_differ, "reference failed " + p->program + " " + out.refused);
        }
        Require(scratch.size() == 15u * copies && work.commands.size() == 12u * copies, "incomplete wetness results");
        for (auto& s : scratch) {
            Require(s.before.size() == s.after.size() && !s.before.empty(), "scratch size mismatch");
            changedBuffers += s.before != s.after;
        }
        for (auto b : chain.buffers) Require(std::ranges::find(work.buffers, b) == work.buffers.end(), "deduplicated buffer shared across queues");
        for (auto& uses : work.accesses) for (auto [image, write] : uses) for (auto [other, w] : chain.accesses.front())
            Require(image != other, "deduplicated image shared across queues");
        auto test = [&](bool dual, bool omit, int round) {
            interval.Run(chain, work, images, dual, omit, index, round);
            unsigned mismatches = 0;
            for (auto p : f.stage) for (const auto& x : p->whole.at("images")) if (x.at("written")) {
                auto bytes = again.Read(chain.products.at(x["texture"]), x);
                Require(!bytes.empty(), "readback failed");
                if (bytes != set.Bytes(Set::Of(x.at("after")))) ++mismatches;
                if (!omit && p == &volume) history = std::move(bytes);
            }
            Require(mismatches == (omit ? 3u : 0u), omit ? "missing volume control escaped" : "fog output mismatch");
            if (omit) ++controls; else ++checked;
            Require(!d.validation, "validation error");
        };
        test(false, false, -1);
        test(true, true, -1);
        test(true, false, -1);
        const int rounds = timed ? 16 : 1;
        for (int i = 0; i < rounds; ++i) {
            const bool flip = (i + index) % 2;
            test(flip, false, i);
            test(!flip, false, i);
        }
        previous = images.at(9).at("texture");
    }
    std::cout << "PASS frames " << frames.size() << " checked " << checked << " omissions " << controls
              << " changed_buffers " << changedBuffers << " packets " << copies * 12 << " compute family " << d.computeFamily << " shared " << shared << " validation " << !timed << "\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "FAIL " << e.what() << "\n";
    return 1;
}
