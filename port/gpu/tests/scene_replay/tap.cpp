// SPDX-License-Identifier: GPL-2.0-or-later
// The recorder of whole dispatches (recorder.h TapWhole) in the built library, without the game: tap LIB DATASET SPV OUT. Three dispatches of tap.comp, the last one indirect, go through
// the library's own stream with the library's own copies. OUT is then a dataset of its own: lighting.sh has to run them again bit for bit. What the recorder wrote
// is held against this test's own reading of the images, not against itself.
#include "library.h"
#include <vulkan/vulkan_format_traits.hpp>
#include <filesystem>
#include <thread>
#include "native/native_vkb_stream.h"
#include "scene_replay/recorder.h"
namespace {
std::map<u64, Core::Vkb::ViewImage> g_views;
}
namespace Core::Vkb {
bool ViewImageFor(u64 view, ViewImage& out) { // (the library asks for the dispatch's images: this test's)
    const auto it = g_views.find(view);
    return it != g_views.end() && (out = it->second, true);
}
} // namespace Core::Vkb
int main(int, char** argv) {
    setenv("TLG_VKB", "1", 1), setenv("TLG_SCENE_CAPTURE", argv[4], 1), setenv("TLG_SCENE_CAPTURE_WHOLE", "1", 1);
    static Library port;
    port.Open(argv[1], argv[2]);
    port.StartStream();
    namespace S = Core::SceneCapture;
    namespace V = Core::Vkb::Stream;
    void* const lib = port.lib;
    auto& d = port.content.d;
    auto* recorder = Find<S::Recorder&()>(lib, "_ZN4Core12SceneCapture8Recorder8InstanceEv");
    auto* keep = Find<std::string(std::span<const u32>)>(lib, "_ZN4Core12SceneCapture10KeepModuleB5cxx11ESt4spanIKjLm18446744073709551615EE");
    auto* wants = Find<decltype(S::WantsWhole)>(lib, "_ZN4Core12SceneCapture10WantsWholeEmj");
    auto* lit = Find<void(S::Recorder*, std::optional<u64>)>(lib, "_ZN4Core12SceneCapture8Recorder8FrameLitESt8optionalImE");
    auto* whole = Find<void(S::Recorder*, std::span<const u64>)>(lib, "_ZN4Core12SceneCapture8Recorder8TapWholeESt4spanIKmLm18446744073709551615EE");
    auto* tap = Find<S::TapCopy(u64, u32, u32, u32, bool, std::span<const S::TapBinding>, std::span<const vk::DescriptorBufferInfo>, const S::TapRest*)>(
        lib, "_ZN4Core12SceneCapture11TapDispatchEmjjjbSt4spanIKNS0_10TapBindingELm18446744073709551615EES1_IKN2vk20DescriptorBufferInfoELm18446744073709551615EEPKNS0_7TapRestE");
    auto* defer = Find<void(V::Work, std::function<void(vk::CommandBuffer)>&&)>(lib, "_ZN4Core3Vkb6Stream5DeferISt8functionIFvN2vk13CommandBufferEEEEEvNS1_4WorkEOT_");
    auto* end = reinterpret_cast<void (*)(S::Recorder*, nlohmann::json)>(dlsym(lib, "_ZN4Core12SceneCapture8Recorder3EndEN8nlohmann16json_abi_v3_12_010basic_jsonISt3mapSt6vectorNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEblmdSaNS3_14adl_serializerES6_IhSaIhEEvEE"));
    if (end == nullptr) Library::End("the library has no Recorder::End of this json");
    // the program
    std::vector<u32> spv;
    {
        std::ifstream f{argv[3], std::ios::binary};
        const std::string t{std::istreambuf_iterator<char>(f), {}};
        spv.resize(t.size() / 4), std::memcpy(spv.data(), t.data(), spv.size() * 4);
    }
    constexpr u64 Hash = 0x1234, Other = 0x1235;
    constexpr u32 W = 61, H = 35, GroupsX = (W + 7) / 8;
    const std::string module = keep(spv);
    Check(!module.empty() && !wants(Hash, GroupsX), "a program is kept as it is compiled, and nothing is tapped before it is asked for");
    whole(&recorder(), std::span<const u64>{&Hash, 1});
    Check(wants(Hash, GroupsX) && !wants(Other, GroupsX), "just the programs asked for");
    // the images, each filled with its own noise
    u32 seed = 7;
    const auto noise = [&] { return seed = seed * 1664525 + 1013904223, seed >> 8; };
    struct Made { vk::Image image; vk::ImageView view; };
    const auto make = [&](u64 id, vk::Format f, vk::ImageType type, vk::ImageViewType as, u32 w, u32 h, u32 depth, u32 mips, u32 layers, vk::ImageAspectFlags all, vk::ImageAspectFlagBits seen, u32 base_layer) {
        Made m;
        m.image = d.MakeImage({.imageType = type, .format = f, .extent = {w, h, depth}, .mipLevels = mips, .arrayLayers = layers + base_layer, .samples = vk::SampleCountFlagBits::e1,
                               .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc | (f == vk::Format::eR16G16B16A16Sfloat ? vk::ImageUsageFlagBits::eStorage : vk::ImageUsageFlags{})});
        const vk::ImageSubresourceRange range{seen, 0, mips, base_layer, layers};
        m.view = headless::Vk(d.device.createImageView({.image = m.image, .viewType = as, .format = f, .subresourceRange = range}));
        render::gpu::HostBuffer host;
        host.Make(d.vma, u64{w} * h * depth * (layers + base_layer) * 16 * 2, render::gpu::HostBuffer::For::Writing);
        std::vector<vk::BufferImageCopy> parts;
        u64 at = 0;
        for (const auto aspect : {vk::ImageAspectFlagBits::eColor, vk::ImageAspectFlagBits::eDepth, vk::ImageAspectFlagBits::eStencil}) {
            if (!(all & aspect)) continue;
            for (u32 l = 0; l < layers + base_layer; ++l) {
                for (u32 k = 0; k < mips; ++k) {
                    const u32 x = std::max(w >> k, 1u), y = std::max(h >> k, 1u), n = x * y * depth;
                    parts.push_back({.bufferOffset = at, .imageSubresource = {aspect, k, l, 1}, .imageExtent = {x, y, depth}});
                    const u32 size = aspect == vk::ImageAspectFlagBits::eStencil ? 1 : aspect == vk::ImageAspectFlagBits::eDepth ? 4 : vk::blockSize(f);
                    for (u32 i = 0; i < n; ++i) {
                        if (aspect == vk::ImageAspectFlagBits::eDepth) { const float v = static_cast<float>(noise() & 0xffff) / 65536.f; std::memcpy(host.As<u8>() + at + i * 4, &v, 4); }
                        else if (size == 8) for (u32 c = 0; c < 4; ++c) { const u16 v = static_cast<u16>(0x3400 | (noise() & 0x3ff)); std::memcpy(host.As<u8>() + at + i * 8 + c * 2, &v, 2); }
                        else for (u32 c = 0; c < size; ++c) host.As<u8>()[at + i * size + c] = static_cast<u8>(noise());
                    }
                    at = (at + n * size + 15) & ~u64{15};
                }
            }
        }
        d.Run([&](vk::CommandBuffer cb) {
            headless::Device::ToGeneral(cb, m.image, {all, 0, mips, 0, layers + base_layer});
            cb.copyBufferToImage(host.Handle(), m.image, vk::ImageLayout::eGeneral, parts);
            headless::Device::Everything(cb);
        });
        const bool is_depth = !(all & vk::ImageAspectFlagBits::eColor);
        g_views[id] = {.image = m.image, .format = f, .type = type, .range = range, .width = w, .height = h, .depth = depth, .samples = 1, .is_depth = is_depth, .has_stencil = is_depth, .texture_id = id == 5 ? 4 : id, .view_format = f, .components = {}};
        return m;
    };
    using F = vk::Format; using T = vk::ImageType; using A = vk::ImageViewType; using P = vk::ImageAspectFlagBits;
    std::array<Made, 6> m{make(1, F::eR8G8B8A8Unorm, T::e2D, A::e2D, W, H, 1, 1, 1, P::eColor, P::eColor, 0), make(2, F::eR8G8B8A8Unorm, T::e2D, A::e2DArray, 32, 16, 1, 3, 3, P::eColor, P::eColor, 1),
                          make(3, F::eR8G8B8A8Unorm, T::e3D, A::e3D, 9, 7, 5, 1, 1, P::eColor, P::eColor, 0), make(5, F::eD32SfloatS8Uint, T::e2D, A::e2D, W, H, 1, 1, 1, P::eDepth | P::eStencil, P::eStencil, 0), {},
                          make(6, F::eR16G16B16A16Sfloat, T::e2D, A::e2D, W, H, 1, 1, 1, P::eColor, P::eColor, 0)};
    m[4].image = m[3].image, m[4].view = headless::Vk(d.device.createImageView({.image = m[3].image, .viewType = A::e2D, .format = F::eD32SfloatS8Uint, .subresourceRange = {P::eDepth, 0, 1, 0, 1}})); // (the same texture's depth)
    g_views[4] = g_views[5], g_views[4].range.aspectMask = P::eDepth;
    const vk::SamplerCreateInfo si{.magFilter = vk::Filter::eLinear, .minFilter = vk::Filter::eLinear, .mipmapMode = vk::SamplerMipmapMode::eLinear, .addressModeU = vk::SamplerAddressMode::eRepeat, .addressModeV = vk::SamplerAddressMode::eClampToEdge, .maxAnisotropy = 1.f, .maxLod = 8.f};
    const vk::Sampler sampler = headless::Vk(d.device.createSampler(si));
    // the buffers: their content starts behind what the descriptor's alignment leaves over
    constexpr u32 Skip0 = 12, Skip1 = 20;
    std::array<render::gpu::HostBuffer, 3> b;
    for (auto& x : b) x.Make(d.vma, 4096, render::gpu::HostBuffer::For::Shaders);
    for (u32 i = 0; i < 512; ++i) b[0].As<u32>()[i] = noise(), b[1].As<u32>()[i] = noise();
    const auto args = port.content.Blank(64);
    d.Run([&](vk::CommandBuffer cb) { const std::array<u32, 3> n{(W + 7) / 8, (H + 7) / 8, 1}; cb.updateBuffer(args.buffer, 16, sizeof n, n.data()); headless::Device::Everything(cb); });
    // the pipeline, as native_vkb_compute.cpp makes it
    std::vector<vk::DescriptorSetLayoutBinding> lb;
    const auto add = [&](vk::DescriptorType t) { lb.push_back({.binding = static_cast<u32>(lb.size()), .descriptorType = t, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute}); };
    for (u32 i = 0; i < 2; ++i) add(vk::DescriptorType::eStorageBuffer);
    for (u32 i = 0; i < 5; ++i) add(vk::DescriptorType::eSampledImage);
    add(vk::DescriptorType::eStorageImage), add(vk::DescriptorType::eSampler);
    const auto set = headless::Vk(d.device.createDescriptorSetLayout({.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR, .bindingCount = static_cast<u32>(lb.size()), .pBindings = lb.data()}));
    struct Push { float x{.25f}, y{}, sx{}, sy{}; std::array<u8, 56> offsets{}; u32 motion{}, size{}, row{}; } push;
    push.offsets[0] = Skip0, push.offsets[1] = Skip1;
    const vk::PushConstantRange pr{.stageFlags = vk::ShaderStageFlagBits::eCompute, .size = sizeof push};
    const auto layout = headless::Vk(d.device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &set, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr}));
    const auto shader = headless::Vk(d.device.createShaderModule({.codeSize = spv.size() * 4, .pCode = spv.data()}));
    const auto pipeline = d.device.createComputePipeline({}, {.stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = shader, .pName = "main"}, .layout = layout}).value;
    const std::vector<vk::DescriptorBufferInfo> buffers{{b[0].Handle(), 0, 1024}, {b[1].Handle(), 256, 1024}};
    const std::array<S::TapBinding, 2> bindings{S::TapBinding{0x8000000, Skip0, false}, S::TapBinding{0x9000000, Skip1, true}};
    std::vector<S::TapImage> images;
    for (const u64 id : {1, 2, 3, 5, 4, 6}) images.push_back({id, static_cast<u32>(id == 2 ? A::e2DArray : id == 3 ? A::e3D : A::e2D), id == 6});
    const std::vector<std::string> samplers{nlohmann::json{static_cast<u32>(si.magFilter), static_cast<u32>(si.minFilter), static_cast<u32>(si.mipmapMode), static_cast<u32>(si.addressModeU), static_cast<u32>(si.addressModeV), static_cast<u32>(si.addressModeW),
                                                           si.mipLodBias, false, si.maxAnisotropy, si.minLod, si.maxLod, false, static_cast<u32>(si.compareOp), static_cast<u32>(si.borderColor)}.dump()};
    std::vector<vk::DescriptorImageInfo> infos;
    for (const Made& x : m) infos.push_back({{}, x.view, vk::ImageLayout::eGeneral});
    infos.push_back({sampler, {}, vk::ImageLayout::eUndefined});
    // three dispatches, each followed by this test's own copy of what it wrote
    std::array<render::gpu::HostBuffer, 4> own;
    for (auto& x : own) x.Make(d.vma, W * H * 8 + 64, render::gpu::HostBuffer::For::Reading);
    const auto copy = [&](vk::CommandBuffer cb, u32 n) {
        headless::Device::Everything(cb);
        cb.copyImageToBuffer(m[5].image, vk::ImageLayout::eGeneral, own[n].Handle(), vk::BufferImageCopy{.imageSubresource = {P::eColor, 0, 0, 1}, .imageExtent = {W, H, 1}});
        headless::Device::Everything(cb);
    };
    d.Run([&](vk::CommandBuffer cb) { copy(cb, 0); });
    // (as the game's dispatches: on its graphics queue)
    alignas(16) std::array<u8, 64> scope{};
    Find<void(void*, u32)>(lib, "_ZN4Core3Vkb10QueueScopeC1Ej")(scope.data(), 0);
    // two captured frames, with one and two of them; the second ends only behind the recorder's End, as the last one of a launch does
    for (u32 n = 0; n < 3; ++n) {
        if (n < 2) lit(&recorder(), n + 7);
        const bool indirect = n == 2;
        S::TapRest rest{.images = images, .samplers = samplers, .push = {reinterpret_cast<const u8*>(&push), sizeof push}, .push_offsets_at = 16, .push_offsets = 56, .module = module, .subgroup = 64 /* as the game's programs */, .args = indirect ? args.buffer : vk::Buffer{}, .args_at = 16};
        auto t = tap(Hash, (W + 7) / 8, (H + 7) / 8, 1, false, bindings, buffers, &rest);
        Check(t && t.before, "dispatch " + std::to_string(n) + " is kept");
        defer(V::Work::Dispatch, std::function<void(vk::CommandBuffer)>{[&, n, indirect, t](vk::CommandBuffer cb) {
            headless::Device::Everything(cb);
            t.before(cb, buffers);
            std::vector<vk::WriteDescriptorSet> w;
            for (u32 i = 0; i < lb.size(); ++i) w.push_back({.dstBinding = i, .descriptorCount = 1, .descriptorType = lb[i].descriptorType, .pImageInfo = i >= 2 ? &infos[i - 2] : nullptr, .pBufferInfo = i < 2 ? &buffers[i] : nullptr});
            cb.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
            cb.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, w);
            cb.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof push, &push);
            indirect ? cb.dispatchIndirect(args.buffer, 16) : cb.dispatch((W + 7) / 8, (H + 7) / 8, 1);
            t.copy(cb, buffers);
            copy(cb, n + 1);
        }});
        t.queued();
        port.Submit();
    }
    whole(&recorder(), {});
    end(&recorder(), {{"scene", "none: the recorder's test"}});
    const std::string done = std::string{argv[4]} + "/dataset.json";
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    Check(!std::filesystem::exists(done), "the end waits for the last frame's light");
    if (std::getenv("CUT") == nullptr) lit(&recorder(), std::nullopt); // (the next frame, which is not captured. CUT=1: it never comes)
    for (u32 i = 0; i < 3000 && !std::filesystem::exists(done); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    Check(keep(spv).empty(), "a program compiled after the end writes nothing");
    dataset::Set out;
    if (const std::string why = out.Open(argv[4]); !why.empty()) Library::End(why);
    Check(out.whole.size() == 3 && out.dispatches.empty(), "three whole dispatches in the dataset");
    for (u32 n = 0; n < out.whole.size(); ++n) {
        const auto& w = out.whole[n];
        const auto& x = w.whole["images"][5];
        const auto before = out.Bytes(dataset::Set::Of(x["before"])), after = out.Bytes(dataset::Set::Of(x["after"]));
        Check(w.order == n + 1 && w.whole["missing"] == "" && w.groups[0] == (W + 7) / 8 && w.groups[1] == (H + 7) / 8, "dispatch " + std::to_string(n) + ": number, counts, nothing missing: " + w.whole["missing"].get<std::string>());
        Check(std::memcmp(before.data(), own[n].As<u8>(), W * H * 8) == 0, "dispatch " + std::to_string(n) + ": its target before");
        Check(std::memcmp(after.data(), own[n + 1].As<u8>(), W * H * 8) == 0 && before != after, "dispatch " + std::to_string(n) + ": its target behind it");
        Check(w.whole["images"][1]["parts"].size() == 9 && w.whole["images"][2]["depth"] == 5 && w.whole["images"][3]["parts"].size() == 2, "every mip, layer, slice and aspect");
    }
    const bool cut = std::getenv("CUT") != nullptr;
    const auto& frames = out.about["whole_frames"];
    const auto frame = [&](u64 i, u64 number, u64 came, bool to_the_end) { return frames[i]["n"] == number && frames[i]["came_by"] == nlohmann::json{{"0000000000001234", came}} && frames[i]["seen_to_the_end"] == to_the_end; };
    Check(frames.size() == 2 && frame(0, 7, 1, true) && frame(1, 8, 2, !cut), "and in which frame: " + frames.dump());
    Check(out.whole[0].whole["frame"] == 0 && out.whole[1].whole["frame"] == 1 && out.whole[2].whole["frame"] == 1, "every dispatch names its frame");
    Check(out.about["whole_came_by"] == nlohmann::json{{"0000000000001234", 3}}, "how many came by is in the dataset");
    std::printf("%s recorder of whole dispatches: %u checks, %u failed\n", failed == 0 ? "PASS" : "FAIL", checks, failed), std::fflush(stdout);
    std::_Exit(failed == 0 ? 0 : 1);
}
