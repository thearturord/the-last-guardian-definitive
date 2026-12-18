// SPDX-License-Identifier: GPL-2.0-or-later
#include "lighting_live/own.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "native/vkb_core/vkb_device.h"

namespace Core::LightingOwn {
namespace {
class Backend final : public Encoder {
    lighting::Gpu gpu;
public:
    Backend() {
        const auto& d=Vkb::Device::Instance();
        gpu.Make(d.GetDevice(),d.IsSubgroupSize64Supported());
    }
    const char* Add(render::u32 hash, std::span<const render::u32> module) override {
        return gpu.AddProgram(hash,module);
    }
    std::shared_ptr<const lighting::Packet> Prepare(const lighting::Facts& facts,
            lighting::Handoff hand,std::string& reason) const override {
        return lighting::Packet::Prepare(Vkb::Device::Instance().GetAllocator(),gpu,
                                        facts,std::move(hand),reason);
    }
    void Record(vk::CommandBuffer cmd,const lighting::Packet& packet) const override {
        for (unsigned i=0;i<3;++i) RecordStage(cmd,packet,i);
    }
    void RecordStage(vk::CommandBuffer cmd,const lighting::Packet& packet,unsigned i) const override {
        packet.RecordStage(cmd,gpu,i);
    }
};
}
void TlgLightingEncoder(std::shared_ptr<Encoder>& out) { out=std::make_shared<Backend>(); }
}
