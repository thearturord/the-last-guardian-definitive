// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "native/native_vkb_pins.h"
#include "lighting/packet.h"

// The bridge between a sealed scene and the backend registry. Take the
// tickets at publication and validate the entire batch in one operation
// before recording. Never replace a stale ticket with a newer lookup.
namespace Core::Vkb::DeferredInputs {
using namespace lighting;

inline vk::ImageViewType ViewType(lighting::Image role) {
    using T=vk::ImageViewType;
    if (role==lighting::Image::Sky || role==lighting::Image::ProbeArray) return T::e2DArray;
    if (role>=lighting::Image::Volume0 && role<=lighting::Image::VolumeIndex) return T::e3D;
    return T::e2D;
}

// This ID names an ordered device observation, not an engine write stamp.
// The enclosing stream must keep the original release, with no host or
// other-queue writes to these allocations. Reuse across releases is refused.
struct Position {
    FrameStamp stamp{};
    u64 release{}, serial{};
    bool operator==(const Position&) const = default;
};

class Sources {
    Position origin_;
    std::vector<DeviceBorrow> refs_;
    Handoff input_;
    bool valid_{true};
    bool Same(const ContentFacts& c,u64 owner) const {
        return owner && c.there && c.id==owner && c.handle;
    }
public:
    explicit Sources(Position p):origin_(p) {
        valid_=p.stamp.valid() && p.release && p.serial;
        input_.stamp=p.stamp;
    }
    bool Add(lighting::Buffer role,const BufferFact& f,const ContentFacts& c) {
        const auto i=static_cast<std::size_t>(role);
        if (!valid_ || i<2 || i>=Buffers || input_.bufferVersions[i] || !Same(c,f.owner) ||
            !f.bytes || !f.base || f.base>~u64{}-f.whole || f.address<f.base ||
            f.bytes>f.whole || f.address-f.base>f.whole-f.bytes ||
            c.offset!=f.address-f.base) return valid_=false;
        refs_.push_back({{f.address,f.bytes},c,{}});
        input_.bound.buffers[i]={vk::Buffer{reinterpret_cast<VkBuffer>(c.handle)},c.offset,f.bytes};
        input_.bufferVersions[i]=origin_.serial;
        return true;
    }
    bool Add(lighting::Image role,const ImageFact& f,const ContentFacts& c,
             vk::ImageView view,vk::Image image,vk::ImageViewType type) {
        const auto i=static_cast<std::size_t>(role);
        if (!valid_ || i>=Images || input_.imageVersions[i] || !Same(c,f.texture) ||
            !f.view || !view || type!=ViewType(role) ||
            c.handle!=reinterpret_cast<u64>(static_cast<VkImage>(image))) return valid_=false;
        refs_.push_back({{.view=f.view},c,view});
        input_.bound.images[i]=view;
        using A=vk::ImageAspectFlagBits;
        input_.images[i]={.image=image,.aspect=role==lighting::Image::Depth ?
            A::eDepth|A::eStencil : vk::ImageAspectFlags{A::eColor}};
        input_.imageVersions[i]=origin_.serial;
        return true;
    }
    // Packet::Prepare checks coverage against the plan before any writes.
    // Samplers belong to the immutable device cache for the device lifetime.
    [[nodiscard]] Handoff Seal(Position here,std::array<std::vector<u8>,2> constants,
                                std::array<vk::Sampler,16> samplers,
                                decltype(&PinDeviceObjects) pin=&PinDeviceObjects) && {
        if (!valid_ || here!=origin_ || !pin || refs_.empty()) return {};
        valid_=false;
        if (!(input_.pins=pin(refs_))) return {};
        input_.constants=std::move(constants);
        input_.bound.samplers=samplers;
        for (std::size_t i=0;i<2;++i) input_.bufferVersions[i]=origin_.serial;
        return std::move(input_);
    }
};
} // namespace Core::Vkb::DeferredInputs
