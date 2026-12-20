// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <memory>
#include "decision.h"
#include <span>
#include "native/shadps4/video_core/renderer_vulkan/vk_common.h"
#include "native/render_core/core.h"

namespace Core::Vkb::Stream { struct UseSink; }
namespace Core::LightingOwn {
// Default off. Original jobs stay available until the entire interval is sealed.
void BeginAtlas();
std::shared_ptr<Producers> Atlas();
void Geometry(render::u64 camera);
bool Checking();
bool GraphOn();
int GraphMode();
void MaskPairSeen(render::u32 vs,render::u32 ps,std::span<const render::u32> vertex,
                  std::span<const render::u32> pixel);
bool BeginMask(render::u64 rd,render::u64 camera,render::u64 targets,render::u64 depth,render::u64 depthView);
void EndMask();
void StartTiles(render::u64 rd,render::u64 camera,render::u64 targets);
void FinishTiles();
void ProgramSeen(render::u32 hash,std::span<const render::u32> module);
class Trial;
struct Pair {
    std::shared_ptr<Trial> run;
    unsigned stage{};
    bool Describe(Vkb::Stream::UseSink&) const;
    bool Comparing() const;
    bool Replace(vk::CommandBuffer,render::u32& stamp) const;
    void Before(vk::CommandBuffer) const;
    void After(vk::CommandBuffer) const;
};
void Start(render::u64 rd,render::u64 view,render::u64 targets);
void Finish();
Pair Attach(render::u32 program, bool async, std::span<const vk::DescriptorImageInfo> images,
            vk::Buffer arguments, render::u64 offset,
            std::span<const vk::DescriptorBufferInfo> buffers,
            std::span<const vk::DescriptorImageInfo> samplers,
            const render::u8* offsets, render::u32 x, render::u32 y, render::u32 z);
}
