// SPDX-License-Identifier: GPL-2.0-or-later
// dispatch: a compute dispatch kept whole (recorder.h TapWhole), run again on this device with the game's own program: every buffer, image, sampler and constant is the kept one, what it
// writes starts as it was before. What it leaves is compared with what it left in the game, byte by byte. It makes no decision of its own: what the capture lacks is a refusal.
#pragma once
#include "content.h"
#include <vulkan/vulkan_format_traits.hpp>

namespace dataset {
struct Change { ///< for controls: what is not as it was kept
    int dirty_word{-1}; ///< overwrite the first word of this write-only binding
    bool omit{}; ///< deliberately leave the destination untouched
    bool blank_targets{};      ///< written images start as zeros
    int image{-1}, buffer{-1}; ///< this read one is zeros
    std::map<int, std::vector<u8>> buffers{};  ///< or this read one is these bytes: what another replayed dispatch left
    std::map<u64, std::vector<u8>> textures{}; ///< supplied input or prior target contents
    bool scrub_written{}; ///< written buffers start as 0xa5 bytes, not as they were (with blank_targets: nothing of an output's old contents is given)
};
class Again {
public:
    struct Outcome {
        std::string refused;
        u64 texels{}, differ{}, changed{}; ///< of the written images: texels, other than the game's, other than before
        u64 bytes{}, bytes_differ{}, bytes_changed{}; ///< of the written buffers
        std::string first;                 ///< the first difference
        std::map<u64, std::vector<u8>> left; ///< texture -> what its view holds behind it (parts as kept)
        std::map<std::size_t, std::vector<u8>> wrote; ///< written buffer, by its place -> what it holds behind it
    };
    /// `subgroup`: the size programs run with here; `asks`: because it is asked for (otherwise the device has no other)
    Again(const Set& set, Content& content, u32 subgroup, bool asks) : set_(set), c_(content), subgroup_(subgroup), asks_(asks) {}

    // A separate replay instance for one replacement program. Never reuse
    // a reference pipeline cache entry as an implementation under test.
    Again(const Set& set, Content& content, u32 subgroup, bool asks, std::string program, std::span<const u32> words)
        : Again(set, content, subgroup, asks) {
        replacement_ = std::move(program);
        words_ = words;
    }
    // Optionally keep the same bindings for a second, uninterrupted chain. The
    // initial replay still supplies independent readbacks. The chain reads
    // prior products directly by storage, never from their host copies.
    // Independent writes for a repeated workload. Each dispatch gets its own captured
    // starting bytes and destination. This is intentionally separate from chain forwarding.
    struct Scratch {
        std::unique_ptr<render::gpu::HostBuffer> buffer;
        std::vector<u8> before, after;
    };
    struct Chain {
        std::map<u64, vk::Image> products;
        std::vector<std::function<void(vk::CommandBuffer)>> commands;
        std::vector<std::vector<std::pair<vk::Image, bool>>> accesses;
        std::vector<Scratch>* scratch{};
        std::vector<vk::Buffer> buffers;
    };
    Outcome Run(const Dispatch& d, const Change& change = {}, Chain* chain = nullptr) {
        Outcome o;
        const json& w = d.whole;
        if (const std::string m = w["missing"]; !m.empty()) return o.refused = "the capture lacks: " + m, o;
        if (w["subgroup"].get<u32>() != 0 && subgroup_ != w["subgroup"].get<u32>()) return o.refused = "no subgroups of that size here", o;
        const json& images = w["images"];
        const Program* p = Make(d, o.refused);
        if (p == nullptr) return o;
        // buffers
        std::vector<vk::DescriptorBufferInfo> buffers;
        std::vector<std::unique_ptr<render::gpu::HostBuffer>> written(d.bindings.size());
        for (std::size_t i = 0; i < d.bindings.size(); ++i) {
            const auto& b = d.bindings[i];
            const Name from = b.written ? Set::Of(w["written_before"][i]) : b.piece;
            if (!from.valid() || b.bytes == 0) return o.refused = "buffer " + std::to_string(i) + " has no content", o;
            if (b.written) {
                const auto bytes = set_.Bytes(from);
                written[i] = std::make_unique<render::gpu::HostBuffer>();
                if (!written[i]->Make(c_.d.vma, bytes.size(), render::gpu::HostBuffer::For::Shaders)) return o.refused = "no memory", o;
                std::memcpy(written[i]->As<u8>(), bytes.data(), bytes.size());
                if (change.scrub_written) std::memset(written[i]->As<u8>(), 0xa5, bytes.size());
                if (change.dirty_word == static_cast<int>(i)) {
                    if (bytes.size() < 4) return o.refused = "short control target", o;
                    for (int j = 0; j < 4; ++j) written[i]->As<u8>()[j] ^= 0xff;
                }
                buffers.push_back({written[i]->Handle(), 0, bytes.size()});
            } else if (const auto given = change.buffers.find(static_cast<int>(i)); given != change.buffers.end()) {
                if (given->second.size() != b.bytes) return o.refused = "the buffer given is of another size", o;
                written[i] = std::make_unique<render::gpu::HostBuffer>();
                if (!written[i]->Make(c_.d.vma, b.bytes, render::gpu::HostBuffer::For::Shaders)) return o.refused = "no memory", o;
                std::memcpy(written[i]->As<u8>(), given->second.data(), b.bytes);
                buffers.push_back({written[i]->Handle(), 0, b.bytes});
            } else if (change.buffer == static_cast<int>(i)) {
                buffers.push_back({c_.Blank(b.bytes).buffer, 0, b.bytes});
            } else {
                const auto x = c_.Buffer(set_, from);
                buffers.push_back({x.buffer, x.offset, b.bytes});
            }
        }
        // images: one that is written is one image under all its names
        std::map<u64, const json*> targets;
        for (const json& i : images) {
            if (!i["written"].get<bool>()) continue;
            if (!targets.try_emplace(i["texture"], &i).second) return o.refused = "one texture written under two names", o;
        }
        for (const json& i : images) {
            const auto t = targets.find(i["texture"]);
            if (t != targets.end() && i["view"] != (*t->second)["view"]) return o.refused = "a written texture is read through another view", o;
        }
        std::vector<vk::DescriptorImageInfo> infos;
        std::vector<std::pair<vk::Image, bool>> accesses;
        std::map<size_t, vk::ImageView> linked;
        for (std::size_t i = 0; i < images.size(); ++i) {
            const json& x = images[i];
            const bool target = targets.contains(x["texture"]);
            const Picture* q = Image(x, target, (target && change.blank_targets) || change.image == static_cast<int>(i), target, change.textures.contains(x["texture"]) ? &change.textures.at(x["texture"]) : nullptr);
            if (q == nullptr) return o.refused = "image " + std::to_string(i) + " could not be made", o;
            infos.push_back({{}, q->View(c_.d.device, x), vk::ImageLayout::eGeneral});
            if (chain) {
                const u64 id = x["texture"];
                if (target) {
                    if (!chain->products.emplace(id, q->image).second) return o.refused = "duplicate chain writer", o;
                } else if (chain->products.contains(id)) {
                    auto key = x;
                    key["written"] = true;
                    const auto prev = targets_.find(Key(key));
                    if (prev == targets_.end() || prev->second.image != chain->products.at(id)) return o.refused = "chain view mismatch", o;
                    linked[i] = prev->second.View(c_.d.device, x);
                }
                accesses.emplace_back(linked.contains(i) ? chain->products.at(id) : q->image, target);
            }
        }
        for (const json& s : w["samplers"]) infos.push_back({Sampler(s), {}, vk::ImageLayout::eUndefined});
        // the dispatch
        std::vector<u8> push = w["push"].get<std::vector<u8>>();
        std::fill_n(push.begin() + w["push_offsets"][0].get<int>(), w["push_offsets"][1].get<int>(), u8{0});
        std::vector<vk::WriteDescriptorSet> writes;
        u32 at = 0;
        for (const auto& b : buffers) writes.push_back({.dstBinding = at++, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &b});
        for (std::size_t i = 0; i < infos.size(); ++i) {
            const auto type = i >= images.size() ? vk::DescriptorType::eSampler : images[i]["written"].get<bool>() ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage;
            writes.push_back({.dstBinding = at++, .descriptorCount = 1, .descriptorType = type, .pImageInfo = &infos[i]});
        }
        if (chain) {
            if (change.omit || (!chain->scratch && std::any_of(written.begin(), written.end(), [](const auto& b) { return bool(b); })))
                return o.refused = "chain requires persistent read-only buffers", o;
            for (const auto& b : buffers) chain->buffers.push_back(b.buffer);
            auto bound = infos;
            for (auto [i, view] : linked) bound[i].imageView = view;
            chain->accesses.push_back(std::move(accesses));
            chain->commands.emplace_back([p, buffers, bound, writes, push, groups = d.groups](vk::CommandBuffer cb) {
                auto bindings = writes;
                for (auto& b : bindings) {
                    b.pBufferInfo = nullptr;
                    b.pImageInfo = nullptr;
                    if (b.dstBinding < buffers.size()) b.pBufferInfo = &buffers[b.dstBinding];
                    else b.pImageInfo = &bound[b.dstBinding - buffers.size()];
                }
                cb.bindPipeline(vk::PipelineBindPoint::eCompute, p->pipeline);
                cb.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, p->layout, 0, bindings);
                cb.pushConstants(p->layout, vk::ShaderStageFlagBits::eCompute, 0, static_cast<u32>(push.size()), push.data());
                cb.dispatch(groups[0], groups[1], groups[2]);
            });
        }
        u64 room = 64;
        for (const auto& [texture, x] : targets) room += (Bytes(*x) + 63) & ~u64{63};
        render::gpu::HostBuffer back;
        if (!back.Make(c_.d.vma, room, render::gpu::HostBuffer::For::Reading)) return o.refused = "no memory", o;
        std::map<u64, u64> where;
        c_.d.Run([&](vk::CommandBuffer cb) {
            headless::Device::Everything(cb);
            cb.bindPipeline(vk::PipelineBindPoint::eCompute, p->pipeline);
            cb.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, p->layout, 0, writes);
            cb.pushConstants(p->layout, vk::ShaderStageFlagBits::eCompute, 0, static_cast<u32>(push.size()), push.data());
            if (!change.omit) cb.dispatch(d.groups[0], d.groups[1], d.groups[2]);
            headless::Device::Everything(cb);
            u64 to = 0;
            for (const auto& [texture, x] : targets) {
                where[texture] = to;
                cb.copyImageToBuffer(targets_.at(Key(*x)).image, vk::ImageLayout::eGeneral, back.Handle(), Regions(*x, to));
                to += (Bytes(*x) + 63) & ~u64{63};
            }
            headless::Device::Everything(cb);
        });
        for (const auto& [texture, x] : targets) {
            const u8* ours = back.As<u8>() + where[texture];
            const auto before = set_.Bytes(Set::Of((*x)["before"])), after = set_.Bytes(Set::Of((*x)["after"]));
            for (const json& r : (*x)["parts"]) {
                const u64 from = r[0], n = u64{r[4]} * u64{r[5]} * u64{r[6]}, block = vk::blockSize(static_cast<vk::Format>((*x)["format"].get<u32>()));
                for (u64 k = 0; k < n; ++k) {
                    const u64 b = from + k * block;
                    ++o.texels, o.changed += std::memcmp(&before[b], &after[b], block) != 0;
                    if (std::memcmp(ours + b, &after[b], block) == 0) continue;
                    if (o.differ++ == 0) o.first = "texture " + std::to_string(texture) + " mip " + r[2].dump() + " layer " + r[3].dump() + " at (" + std::to_string(k % u64{r[4]}) + "," + std::to_string(k / u64{r[4]} % u64{r[5]}) + "," + std::to_string(k / (u64{r[4]} * u64{r[5]})) + ")";
                }
            }
            o.left[texture] = {ours, ours + Bytes(*x)};
        }
        for (std::size_t i = 0; i < written.size(); ++i) {
            if (written[i] == nullptr || !d.bindings[i].written) continue;
            const auto after = set_.Bytes(d.bindings[i].piece), before = set_.Bytes(Set::Of(w["written_before"][i]));
            const u8* ours = written[i]->As<u8>();
            o.wrote[i] = {ours, ours + after.size()};
            for (u64 k = 0; k < after.size(); ++k) {
                ++o.bytes, o.bytes_changed += before[k] != after[k];
                if (ours[k] != after[k] && o.bytes_differ++ == 0 && o.first.empty()) o.first = "buffer " + std::to_string(i) + " byte " + std::to_string(k);
            }
        }
        if (chain && chain->scratch) {
            for (std::size_t i = 0; i < written.size(); ++i) {
                if (!written[i]) continue;
                if (!d.bindings[i].written) return o.refused = "scratch requires recorded inputs", o;
                chain->scratch->push_back({std::move(written[i]), set_.Bytes(Set::Of(w["written_before"][i])), set_.Bytes(d.bindings[i].piece)});
            }
        }
        return o;
    }

    /// For a pass of our own on the kept content: an image of a kept dispatch as its program takes it; a written one holds what was there before, or `given`
    render::gpu::ImageBinding Bind(const json& x, const std::vector<u8>* given = nullptr) {
        const Picture* p = Image(x, x["written"], false, x["written"], given);
        return p != nullptr ? render::gpu::ImageBinding{p->image, p->View(c_.d.device, x)} : render::gpu::ImageBinding{};
    }
    vk::Sampler SamplerOf(const json& s) { return Sampler(s); }
    /// What an image holds now, in the order of its kept parts
    std::vector<u8> Read(vk::Image image, const json& x) {
        render::gpu::HostBuffer back;
        if (!back.Make(c_.d.vma, Bytes(x), render::gpu::HostBuffer::For::Reading)) return {};
        c_.d.Run([&](vk::CommandBuffer cb) {
            headless::Device::Everything(cb);
            cb.copyImageToBuffer(image, vk::ImageLayout::eGeneral, back.Handle(), Regions(x, 0));
            headless::Device::Everything(cb);
        });
        return {back.As<u8>(), back.As<u8>() + Bytes(x)};
    }
    /// How many bytes an image's kept parts take, and the copies between them and it
    static u64 Bytes(const json& x) {
        const json& r = x["parts"].back();
        const auto f = static_cast<vk::Format>(x["format"].get<u32>());
        const auto e = vk::blockExtent(f);
        return u64{r[0]} + (u64{r[4]} + e[0] - 1) / e[0] * ((u64{r[5]} + e[1] - 1) / e[1]) * u64{r[6]} * vk::blockSize(f); // (a depth format's size is at least its parts')
    }
    static std::vector<vk::BufferImageCopy> Regions(const json& x, u64 base) {
        std::vector<vk::BufferImageCopy> v;
        for (const json& r : x["parts"]) v.push_back({.bufferOffset = base + u64{r[0]}, .imageSubresource = {static_cast<vk::ImageAspectFlagBits>(r[1].get<u32>()), r[2], r[3], 1}, .imageExtent = {r[4], r[5], r[6]}});
        return v;
    }

private:
    struct Program { vk::Pipeline pipeline; vk::PipelineLayout layout; };
    struct Picture {
        vk::Image image;
        mutable std::map<std::string, vk::ImageView> views;
        vk::ImageView View(vk::Device device, const json& x) const { // (as native_vkb_objects.cpp ViewForComputeLookup)
            const auto as = static_cast<vk::ImageViewType>(x["as"].get<u32>());
            const bool storage = x["written"];
            auto& v = views[json{x["as"], x["view_format"], x["channels"], x["aspect"], storage}.dump()];
            if (v) return v;
            const u32 layers = as == vk::ImageViewType::eCube ? 6u : as == vk::ImageViewType::e2D || as == vk::ImageViewType::e1D || as == vk::ImageViewType::e3D ? 1u : x["size"][3].get<u32>();
            const auto c = [&](int i) { return storage ? vk::ComponentSwizzle::eIdentity : static_cast<vk::ComponentSwizzle>(x["channels"][i].get<u32>()); };
            return v = headless::Vk(device.createImageView({.image = image, .viewType = as, .format = static_cast<vk::Format>(x["view_format"].get<u32>()), .components = {c(0), c(1), c(2), c(3)},
                                                            .subresourceRange = {static_cast<vk::ImageAspectFlags>(x["aspect"].get<u32>()), 0, x["size"][2], 0, layers}}));
        }
    };
    const Set& set_;
    Content& c_;
    u32 subgroup_;
    bool asks_;
    std::map<std::string, Program> programs_;
    std::map<std::string, Picture> kept_, targets_; ///< read ones by content; written ones by shape, filled anew each time
    std::map<std::string, vk::Sampler> samplers_;

    static std::string Key(const json& x) {
        json k;
        for (const char* n : {"format", "view_format", "size", "depth", "dimensions", "written", "texture"}) k[n] = x[n];
        k["cube"] = static_cast<vk::ImageViewType>(x["as"].get<u32>()) == vk::ImageViewType::eCube || static_cast<vk::ImageViewType>(x["as"].get<u32>()) == vk::ImageViewType::eCubeArray;
        return k.dump();
    }
    const Picture* Image(const json& x, bool target, bool blank, bool storage, const std::vector<u8>* given) {
        const std::string key = target ? Key(x) : (given ? replay::NameOf(*given).Text() : x["before"].get<std::string>()) + Key(x) + (blank ? "blank" : "");
        auto& kind = target ? targets_ : kept_;
        const auto [it, fresh] = kind.try_emplace(key);
        Picture& p = it->second;
        if (!fresh && !target) return &p;
        const auto format = static_cast<vk::Format>(x["format"].get<u32>());
        auto bytes = set_.Bytes(Set::Of(x["before"]));
        if (blank) std::fill(bytes.begin(), bytes.end(), u8{0});
        if (given != nullptr) std::copy_n(given->begin(), std::min(given->size(), bytes.size()), bytes.begin());
        const auto aspects = format == vk::Format::eD32SfloatS8Uint || format == vk::Format::eD16UnormS8Uint ? vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil
                             : format == vk::Format::eD32Sfloat || format == vk::Format::eD16Unorm          ? vk::ImageAspectFlags{vk::ImageAspectFlagBits::eDepth}
                                                                                                            : vk::ImageAspectFlags{vk::ImageAspectFlagBits::eColor};
        if (fresh) {
            vk::ImageCreateFlags flags{};
            if (x["view_format"] != x["format"]) flags |= vk::ImageCreateFlagBits::eMutableFormat;
            if (json::parse(Key(x))["cube"].get<bool>()) flags |= vk::ImageCreateFlagBits::eCubeCompatible;
            p.image = c_.d.MakeImage({.flags = flags, .imageType = static_cast<vk::ImageType>(x["dimensions"].get<u32>()), .format = format, .extent = {x["size"][0], x["size"][1], x["depth"]}, .mipLevels = x["size"][2],
                                      .arrayLayers = x["depth"].get<u32>() > 1 ? 1u : x["size"][3].get<u32>(), .samples = vk::SampleCountFlagBits::e1,
                                      .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc | (storage ? vk::ImageUsageFlagBits::eStorage : vk::ImageUsageFlags{}) |
                                               (format == vk::Format::eD32SfloatS8Uint ? vk::ImageUsageFlagBits::eDepthStencilAttachment : format == vk::Format::eR8G8B8A8Unorm && !storage ? vk::ImageUsageFlagBits::eColorAttachment : vk::ImageUsageFlags{})});
        }
        render::gpu::HostBuffer host;
        if (!host.Make(c_.d.vma, bytes.size(), render::gpu::HostBuffer::For::Writing)) return nullptr;
        std::memcpy(host.As<u8>(), bytes.data(), bytes.size());
        c_.d.Run([&](vk::CommandBuffer cb) {
            if (fresh) headless::Device::ToGeneral(cb, p.image, {aspects, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS});
            headless::Device::Everything(cb);
            cb.copyBufferToImage(host.Handle(), p.image, vk::ImageLayout::eGeneral, Regions(x, 0));
            headless::Device::Everything(cb);
        });
        return &p;
    }
    vk::Sampler Sampler(const json& s) {
        auto& made = samplers_[s.dump()];
        if (!made) made = headless::Vk(c_.d.device.createSampler({.magFilter = s[0], .minFilter = s[1], .mipmapMode = s[2], .addressModeU = s[3], .addressModeV = s[4], .addressModeW = s[5], .mipLodBias = s[6], .anisotropyEnable = s[7].get<bool>(),
                                                                  .maxAnisotropy = s[8], .compareEnable = s[11].get<bool>(), .compareOp = s[12], .minLod = s[9], .maxLod = s[10], .borderColor = s[13]}));
        return made;
    }
    std::string replacement_;
    std::span<const u32> words_;
    const Program* Make(const Dispatch& d, std::string& why) {
        if (!replacement_.empty() && (d.program != replacement_ || words_.empty())) {
            why = "replacement shader does not cover this dispatch";
            return nullptr;
        }
        const json& w = d.whole;
        const auto [it, fresh] = programs_.try_emplace(w["module"].get<std::string>());
        Program& p = it->second;
        if (!fresh) return &p;
        const auto code = replacement_.empty() ? set_.Bytes(Set::Of(w["module"])) : std::vector<u8>{};
        const auto module = headless::Vk(c_.d.device.createShaderModule({
            .codeSize = replacement_.empty() ? code.size() : words_.size_bytes(),
            .pCode = replacement_.empty() ? reinterpret_cast<const u32*>(code.data()) : words_.data()}));
        std::vector<vk::DescriptorSetLayoutBinding> b;
        const auto add = [&](vk::DescriptorType t) { b.push_back({.binding = static_cast<u32>(b.size()), .descriptorType = t, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute}); };
        for (std::size_t i = 0; i < d.bindings.size(); ++i) add(vk::DescriptorType::eStorageBuffer);
        for (const json& i : w["images"]) add(i["written"].get<bool>() ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage);
        for (std::size_t i = 0; i < w["samplers"].size(); ++i) add(vk::DescriptorType::eSampler);
        const auto set = headless::Vk(c_.d.device.createDescriptorSetLayout({.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR, .bindingCount = static_cast<u32>(b.size()), .pBindings = b.data()}));
        const vk::PushConstantRange push{.stageFlags = vk::ShaderStageFlagBits::eCompute, .size = static_cast<u32>(w["push"].size())};
        p.layout = headless::Vk(c_.d.device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &set, .pushConstantRangeCount = 1, .pPushConstantRanges = &push}));
        const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo size{.requiredSubgroupSize = w["subgroup"]};
        const auto [result, pipeline] = c_.d.device.createComputePipeline({}, {.stage = {.pNext = size.requiredSubgroupSize != 0 && asks_ ? &size : nullptr, .stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"}, .layout = p.layout});
        if (result != vk::Result::eSuccess) return why = "the program makes no pipeline here", programs_.erase(it), nullptr;
        p.pipeline = pipeline;
        return &p;
    }
};
} // namespace dataset
