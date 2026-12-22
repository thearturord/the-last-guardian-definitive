// SPDX-License-Identifier: GPL-2.0-or-later
#include "native/geometry_live/pose_blend.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include "native/native_test_delay.h"
#include "native/native_vkb.h"
#include "native/native_vkb_objects.h"
#include "native/native_vkb_stream.h"
#include "render_gpu/host_buffer.h"
#include "native/shadps4/video_core/host_shaders/vkb_pose_comp.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "native/vkb_core/vkb_device.h"
namespace Core::PoseBlend {
namespace {
namespace VStream = Core::Vkb::Stream;
constexpr u64 Rays = 0xe15f3156; ///< the physics' ray query: the game reads its answer, so what it reads is never moved
constexpr u64 Feathers = 0xee29a0b1; ///< the step's feather update: reads the state of the step before (binding 2), writes this step's (binding 13), 128 bytes a feather
constexpr u64 FeatherBytes = 128;
constexpr u64 VertexBytes = 32, SeenBytes = 32 + 12 * 32; ///< counts; now and before of one vertex of the first models
constexpr u64 KeptBytes = 12ull << 20; ///< a million vertices
constexpr float Jump = 0.5f;     ///< metres in a step (model space): not carried on
struct Counters {
    std::atomic<u64> pictures{0}, models{0}, next_step_first{0}, unknown{0}, for_rays{0}, not_there{0}, no_inverse{0}, no_room{0}, replaced{0}, groups{0}, put_back{0}, broken{0};
};
Counters c;
std::atomic<bool> moved_on{false};
std::mutex order_m; ///< the next ones (a dispatch may come from another thread)
u64 serial = 0;
std::map<u64, u64> written_at; ///< buffer start -> the dispatch that wrote it last
struct Group { u64 at{}; Pair pair; };
std::map<u64, Group> plumage;  ///< by the state written: the feathers' updates seen
u64 plumage_taken = 0;         ///< those up to this dispatch belong to a step that was shown
std::set<u64> rays_read;       ///< starts of the buffers the rays were bound to
std::set<u64> skinned;         ///< the poses of the last extra picture
struct Reader { u64 step{}, extra{}, writes{}; };
std::map<u64, Reader> readers; ///< programs bound to one of them: in the step, in the extra picture; `writes`: a buffer they write (the last one seen)
bool half_way = false;
u64 moved_at = 0; ///< the last dispatch before they were moved
bool back = false;             ///< they were moved half a step back
std::vector<Pair> out;         ///< moved on now (render thread)
struct Push { u32 step, vertices; float part, jump; u32 model, keep; std::array<float, 12> back, there; };
static_assert(sizeof(Push) == 120);
/// Rows for p' = R * (p, 1). The engine keeps the offset in the last row or in the last column: whichever is not empty
std::array<float, 12> Rows(const std::array<float, 16>& m) {
    const bool column = m[12] == 0 && m[13] == 0 && m[14] == 0 && (m[3] != 0 || m[7] != 0 || m[11] != 0);
    std::array<float, 12> r;
    for (int i = 0; i < 3; ++i) for (int k = 0; k < 4; ++k) r[i * 4 + k] = column ? m[i * 4 + k] : m[k * 4 + i];
    return r;
}
bool Inverse(const std::array<float, 12>& a, std::array<float, 12>& o) {
    const auto at = [&](int r, int c) { return static_cast<double>(a[r * 4 + c]); };
    const double det = at(0, 0) * (at(1, 1) * at(2, 2) - at(1, 2) * at(2, 1)) - at(0, 1) * (at(1, 0) * at(2, 2) - at(1, 2) * at(2, 0)) + at(0, 2) * (at(1, 0) * at(2, 1) - at(1, 1) * at(2, 0));
    if (!(std::abs(det) > 1e-9)) return false;
    for (int r = 0; r < 3; ++r) {
        double t = 0;
        for (int c = 0; c < 3; ++c) {
            const int r1 = (c + 1) % 3, r2 = (c + 2) % 3, c1 = (r + 1) % 3, c2 = (r + 2) % 3;
            const double v = (at(r1, c1) * at(r2, c2) - at(r1, c2) * at(r2, c1)) / det;
            o[r * 4 + c] = static_cast<float>(v), t -= v * at(c, 3);
        }
        o[r * 4 + 3] = static_cast<float>(t);
    }
    return true;
}
/// The device's part (recording lock held)
struct Gpu {
    vk::DescriptorSetLayout set{};
    vk::PipelineLayout layout{};
    vk::Pipeline pipeline{};
    render::gpu::HostBuffer seen;
    vk::Buffer kept{};
    VmaAllocation kept_memory{};
    bool tried{}, good{};
    bool Make() {
        if (tried) return good;
        tried = true;
        auto& d = Core::Vkb::Device::Instance();
        const vk::Device device = d.GetDevice();
        if (!seen.Make(d.GetAllocator(), SeenBytes, render::gpu::HostBuffer::For::Reading)) return false;
        std::fill_n(seen.As<u32>(), SeenBytes / 4, 0u);
        const VkBufferCreateInfo ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = KeptBytes, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
        const VmaAllocationCreateInfo memory{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkBuffer raw{};
        if (vmaCreateBuffer(d.GetAllocator(), &ci, &memory, &raw, &kept_memory, nullptr) != VK_SUCCESS) return false;
        kept = vk::Buffer{raw};
        std::array<vk::DescriptorSetLayoutBinding, 4> b{};
        for (u32 i = 0; i < 4; ++i) b[i] = {.binding = i, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute};
        const auto s = device.createDescriptorSetLayout({.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR, .bindingCount = 4, .pBindings = b.data()});
        if (s.result != vk::Result::eSuccess) return false;
        set = s.value;
        const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute, .offset = 0, .size = sizeof(Push)};
        const auto l = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &set, .pushConstantRangeCount = 1, .pPushConstantRanges = &range});
        if (l.result != vk::Result::eSuccess) return false;
        layout = l.value;
        const std::span<const u32> code{VKB_POSE_COMP};
        const auto m = device.createShaderModule({.codeSize = code.size_bytes(), .pCode = code.data()});
        if (m.result != vk::Result::eSuccess) return false;
        const auto p = device.createComputePipeline({}, {.stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = m.value, .pName = "main"}, .layout = layout});
        device.destroyShaderModule(m.value);
        if (p.result != vk::Result::eSuccess) return false;
        pipeline = p.value;
        return good = true;
    }
};
Gpu& G() {
    static auto* g = new Gpu;
    return *g;
}
struct PoseJob final : VStream::Job {
    struct Bound { vk::Buffer now{}, before{}; u64 now_at{}, before_at{}, bytes{}; u32 keep{}; std::array<float, 12> back{}, there{}; bool feathers{}; };
    std::vector<Pair> pairs;
    std::vector<Bound> bound;
    u32 step{};
    float part{};
    bool prepared{};
    [[nodiscard]] u8 PassKind() const override { return 2; }
    void Prepare() override {
        prepared = true;
        u32 keep = 0;
        for (const Pair& p : pairs) { // (the same pairs in the same order both ways: a model's place in the copy is the same)
            const u32 words = static_cast<u32>(p.feathers ? p.bytes / FeatherBytes * 12 : p.bytes / VertexBytes * 3), here = keep;
            if ((u64{keep} + words) * 4 > KeptBytes) { ++c.no_room; continue; }
            keep += words;
            Bound o{.bytes = p.bytes, .keep = here, .there = Rows(p.world), .feathers = p.feathers};
            if (p.skip) continue;
            if (!p.feathers && !Inverse(Rows(p.previous_world), o.back)) { ++c.no_inverse; continue; }
            Core::Vkb::BufferWindow a, b;
            if (Core::Vkb::FindBuffer(p.now, p.bytes, a) && Core::Vkb::FindBuffer(p.before, p.bytes, b) && a.buffer && b.buffer) {
                o.now = a.buffer, o.before = b.buffer, o.now_at = a.offset, o.before_at = b.offset;
                bound.push_back(o);
            } else ++c.not_there;
        }
    }
    void Run(vk::CommandBuffer cmd) override {
        if (!prepared) Prepare();
        Gpu& g = G();
        if (bound.empty()) return;
        if (!g.Make()) return void(++c.broken);
        VStream::BreakPass(cmd);
        std::vector<VStream::Use> uses;
        for (const Bound& b : bound) uses.push_back(VStream::BufferUse(b.now, b.now_at, b.bytes, true)), uses.push_back(VStream::BufferUse(b.before, b.before_at, b.bytes, true));
        uses.push_back(VStream::BufferUse(g.kept, 0, KeptBytes, true));
        (void)VStream::Hazard(cmd, uses, VStream::Agent::Compute);
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, g.pipeline);
        for (const Bound& b : bound) {
            const std::array<vk::DescriptorBufferInfo, 4> info{{{b.now, b.now_at, b.bytes}, {b.before, b.before_at, b.bytes}, {g.seen.Handle(), 0, SeenBytes}, {g.kept, 0, KeptBytes}}};
            std::array<vk::WriteDescriptorSet, 4> w{};
            for (u32 i = 0; i < 4; ++i) w[i] = {.dstBinding = i, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &info[i]};
            cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, g.layout, 0, w);
            const u32 vertices = static_cast<u32>(b.bytes / (b.feathers ? FeatherBytes : VertexBytes));
            const Push push{b.feathers ? step + 4 : step, vertices, part, Jump, static_cast<u32>(&b - bound.data()), b.keep, b.back, b.there};
            cmd.pushConstants(g.layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof push, &push);
            cmd.dispatch((vertices + 63) / 64, 1, 1);
        }
    }
};
void Send(const std::vector<Pair>& pairs, u32 step, float part) {
    const Core::Vkb::QueueScope queue{Core::Vkb::GraphicsQueue};
    auto job = std::make_unique<PoseJob>();
    job->work = VStream::Work::Other, job->pairs = pairs, job->step = step, job->part = part;
    VStream::Enqueue(std::move(job));
}
} // namespace
bool On() { return Core::TestDelay::ExtraObjects() >= 3 && Core::TestDelay::ExtraFrames() == 1; }
bool Between() { return Core::TestDelay::ExtraObjects() == 4 && Core::TestDelay::ExtraFrames() == 1 && Core::TestDelay::ExtraAlways(); }
bool HalfWay() { return half_way; }
void SetHalfWay(bool on) { half_way = on; }
void NoteDispatch(u64 program, std::span<const std::pair<u64, u64>> buffers, u64 written) {
    const std::scoped_lock lock{order_m};
    ++serial;
    if (program == Feathers && buffers.size() == 14 && buffers[2].second == buffers[13].second && buffers[2].first != 0 && buffers[13].first != 0) {
        plumage[buffers[13].first] = {serial, {.now = buffers[13].first, .before = buffers[2].first, .bytes = buffers[13].second, .feathers = true}};
    }
    for (std::size_t i = 0; i < buffers.size() && i < 64; ++i) {
        if (buffers[i].first == 0) continue;
        if ((written >> i & 1) != 0) written_at[buffers[i].first] = serial;
        else if (program == Rays) rays_read.insert(buffers[i].first);
        if ((written >> i & 1) == 0 && skinned.contains(buffers[i].first)) {
            Reader& r = readers[program];
            ++(moved_on ? r.extra : r.step);
            for (std::size_t w = 0; w < buffers.size() && w < 64; ++w) if ((written >> w & 1) != 0) r.writes = buffers[w].first;
        }
    }
    if (written_at.size() > 60000) written_at.clear(); // (what is not known is not moved)
}
void MoveOn(std::vector<Pair> pairs, float part) {
    std::ranges::sort(pairs);
    pairs.erase(std::unique(pairs.begin(), pairs.end()), pairs.end());
    out.clear();
    std::unique_lock lock{order_m};
    std::set<u64> taken; // (a buffer in two pairs is moved once)
    for (const Pair& p : pairs) {
        const auto now = written_at.find(p.now), before = written_at.find(p.before);
        if (now == written_at.end() || before == written_at.end()) ++c.unknown;
        else if (before->second > now->second) ++c.next_step_first; // the next step's pose is there already
        else if (rays_read.contains(p.now)) ++c.for_rays;
        else if (p.now != p.before && p.bytes >= VertexBytes && taken.insert(p.now).second && taken.insert(p.before).second) out.push_back(p);
    }
    for (const auto& [address, g] : plumage) if (g.at > plumage_taken) out.push_back(g.pair), ++c.groups; // (this step's)
    plumage_taken = serial;
    if (plumage.size() > 4096) plumage.clear();
    moved_at = serial;
    skinned.clear();
    for (const Pair& p : out) skinned.insert(p.now);
    lock.unlock();
    if (out.empty()) return;
    moved_on = true;
    ++c.pictures, c.models += out.size();
    back = part < 0;
    Send(out, back ? 2 : 0, part);
}
void PutBack() {
    if (out.empty()) return;
    moved_on = false;
    {
        const std::scoped_lock lock{order_m};
        for (Pair& p : out) if (const auto it = written_at.find(p.now); it != written_at.end() && it->second > moved_at) p.skip = true, ++c.replaced; // (the next step's pose is in it: it stays)
    }
    Send(out, back ? 3 : 1, 0.0f), ++c.put_back;
    out.clear();
}
nlohmann::json Report() {
    const Gpu& g = G();
    nlohmann::json j{{"pictures", c.pictures.load()}, {"models", c.models.load()}, {"put_back", c.put_back.load()}, {"left_next_step_first", c.next_step_first.load()}, {"left_unknown", c.unknown.load()},
                     {"left_read_by_rays", c.for_rays.load()}, {"not_there", c.not_there.load()}, {"no_inverse", c.no_inverse.load()}, {"no_room", c.no_room.load()}, {"replaced_meanwhile", c.replaced.load()}, {"broken", c.broken.load()}};
    {
        const std::scoped_lock lock{order_m};
        for (const auto& [program, r] : readers) j["readers"][fmt::format("{:08x}", program)] = {{"step", r.step}, {"extra", r.extra}};
    }
    if (g.good) {
        const u32* s = g.seen.As<u32>();
        j["vertices"] = {{"moved", s[0]}, {"jumped", s[1]}, {"still", s[2]}, {"most_mm", s[3] / 1000.0}};
        j["feathers"] = {{"moved", s[4]}, {"jumped", s[5]}, {"groups", c.groups.load()}};
        const float* f = g.seen.As<float>() + 8;
        for (u32 i = 0; i < 12; ++i) j["samples"].push_back({{"vertices", f[i * 8 + 3]}, {"now", {f[i * 8], f[i * 8 + 1], f[i * 8 + 2]}}, {"before", {f[i * 8 + 4], f[i * 8 + 5], f[i * 8 + 6]}}});
    }
    return j;
}
} // namespace Core::PoseBlend
