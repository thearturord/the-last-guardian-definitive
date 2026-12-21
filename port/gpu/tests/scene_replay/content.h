// SPDX-License-Identifier: GPL-2.0-or-later
// content: what a capture's device had, put on this one: each piece once, whichever pass asks for it.
#pragma once
#include <functional>
#include "common/headless.h"
#include "render_gpu/host_buffer.h"
#include "scene_replay/dataset.h"

namespace dataset {
class Content {
public:
    using BufferBinding = render::gpu::BufferBinding;
    using ImageBinding = render::gpu::ImageBinding;
    headless::Device d;
    u64 uploaded{}, reused{};
    /// A buffer of zeros
    BufferBinding Blank(u64 bytes) {
        const VkBufferCreateInfo ci = vk::BufferCreateInfo{.size = bytes, .usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eIndirectBuffer};
        VmaAllocationCreateInfo a{};
        a.usage = VMA_MEMORY_USAGE_AUTO, a.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT, a.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        VkBuffer b{};
        VmaAllocation kept{};
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(d.vma, &ci, &a, &b, &kept, &info) != VK_SUCCESS) std::puts("no memory for a buffer"), std::exit(1);
        std::memset(info.pMappedData, 0, bytes);
        return {vk::Buffer{b}, 0, bytes};
    }
    BufferBinding Buffer(const dataset::Set& set, const replay::Name& n, const std::function<void(std::vector<u8>&)>& change = {}) {
        if (!change) if (const auto it = buffers_.find(n); it != buffers_.end()) return ++reused, it->second;
        auto bytes = set.Bytes(n);
        if (change) change(bytes);
        VkBufferCreateInfo ci = vk::BufferCreateInfo{.size = std::max<u64>(bytes.size(), 16), .usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eIndirectBuffer};
        d.Share(ci);
        VmaAllocationCreateInfo a{};
        a.usage = VMA_MEMORY_USAGE_AUTO, a.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT, a.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        VkBuffer b{};
        VmaAllocation kept{};
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(d.vma, &ci, &a, &b, &kept, &info) != VK_SUCCESS) std::puts("FAIL no memory for a buffer"), std::exit(1);
        std::memcpy(info.pMappedData, bytes.data(), bytes.size());
        uploaded += bytes.size();
        const BufferBinding x{vk::Buffer{b}, 0, bytes.size()};
        if (!change) buffers_[n] = x;
        return x;
    }
    std::optional<ImageBinding> Texture(const dataset::Set& set, const dataset::TextureCopy& t) {
        if (!t.piece.valid() || t.format == 0) return std::nullopt;
        const auto key = std::make_tuple(t.piece, t.view_format, t.channels);
        if (const auto it = images_.find(key); it != images_.end()) return ++reused, it->second;
        const auto bytes = set.Bytes(t.piece);
        render::gpu::HostBuffer host;
        if (!host.Make(d.vma, bytes.size(), render::gpu::HostBuffer::For::Writing)) std::puts("FAIL no memory for a texture"), std::exit(1);
        std::memcpy(host.As<u8>(), bytes.data(), bytes.size());
        const vk::ImageSubresourceRange all{vk::ImageAspectFlagBits::eColor, 0, t.mips, 0, t.layers};
        const vk::Image image = d.MakeImage({.flags = t.view_format != t.format ? vk::ImageCreateFlagBits::eMutableFormat : vk::ImageCreateFlags{}, .imageType = vk::ImageType::e2D, .format = static_cast<vk::Format>(t.format),
                                             .extent = {t.width, t.height, 1}, .mipLevels = t.mips, .arrayLayers = t.layers, .samples = vk::SampleCountFlagBits::e1, .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst});
        std::vector<vk::BufferImageCopy> parts;
        for (const json& p : t.parts) parts.push_back({.bufferOffset = p[0], .imageSubresource = {vk::ImageAspectFlagBits::eColor, p[1], p[2], 1}, .imageExtent = {p[3], p[4], 1}});
        d.Run([&](vk::CommandBuffer cb) {
            headless::Device::ToGeneral(cb, image, all);
            cb.copyBufferToImage(host.Handle(), image, vk::ImageLayout::eGeneral, parts);
            headless::Device::Everything(cb);
        });
        const auto c = [](u32 v) { return static_cast<vk::ComponentSwizzle>(v); };
        const vk::ImageView view = headless::Vk(d.device.createImageView({.image = image, .viewType = vk::ImageViewType::e2D, .format = static_cast<vk::Format>(t.view_format),
                                                                          .components = {c(t.channels[0]), c(t.channels[1]), c(t.channels[2]), c(t.channels[3])}, .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, t.mips, 0, 1}}));
        uploaded += bytes.size();
        return images_[key] = {image, view, vk::ImageLayout::eGeneral};
    }
    vk::Sampler Sampler(const json& s) {
        auto& made = samplers_[s.dump()];
        if (!made) {
            made = headless::Vk(d.device.createSampler({.magFilter = s[0], .minFilter = s[1], .mipmapMode = s[2], .addressModeU = s[3], .addressModeV = s[4], .addressModeW = s[5], .mipLodBias = s[6],
                                                        .anisotropyEnable = s[7].get<bool>(), .maxAnisotropy = s[8], .minLod = s[9], .maxLod = s[10]}));
        }
        return made;
    }

private:
    std::map<replay::Name, BufferBinding> buffers_;
    std::map<std::tuple<replay::Name, u32, std::array<u32, 4>>, ImageBinding> images_;
    std::map<std::string, vk::Sampler> samplers_;
};
} // namespace dataset
