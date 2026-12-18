// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <memory>
#include <span>
#include "native/shadps4/video_core/renderer_vulkan/vk_common.h"
#include "native/render_core/core.h"

namespace Core::LightingOwn {
// Private S14 comparison. Never substitutes for, or suppresses, a game job.
bool Checking();
void ProgramSeen(render::u32 hash,std::span<const render::u32> module);
class Trial;
struct Pair {
    std::shared_ptr<Trial> run;
    unsigned stage{};
    void Before(vk::CommandBuffer) const;
    void After(vk::CommandBuffer) const;
};
void Start(render::u64 rd,render::u64 view,render::u64 targets);
void Finish();
Pair Attach(render::u32 program, bool async, std::span<const vk::DescriptorImageInfo> images,
            vk::Buffer arguments, render::u64 offset);
}
