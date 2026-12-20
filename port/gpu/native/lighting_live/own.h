// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "lighting/packet.h"

namespace Core::LightingOwn {
// Reference-counted encoder shared by the stream job and its pipelines.
// The replay loads this same implementation from the shipping library.
class Encoder {
public:
    virtual ~Encoder() = default;
    virtual const char* Add(render::u32 hash, std::span<const render::u32> module) = 0;
    virtual std::shared_ptr<const lighting::Packet> Prepare(const lighting::Facts&,
        lighting::Handoff, std::string&) const = 0;
    virtual void Record(vk::CommandBuffer,const lighting::Packet&) const = 0;
    virtual void RecordStage(vk::CommandBuffer,const lighting::Packet&,unsigned index) const = 0;
};
extern "C" void TlgLightingEncoder(std::shared_ptr<Encoder>& out);
}
