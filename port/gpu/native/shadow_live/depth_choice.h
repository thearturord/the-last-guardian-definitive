// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "native/native_vkb_stream.h"

namespace Core::Vkb::Stream {
// The resolver encounters these draws in order. Decide once at the first
// real draw, after uploads and before recording. Never split the decision.
struct DepthChoice {
    virtual ~DepthChoice() = default;
    virtual bool Resolve() = 0;
    virtual void Record(vk::CommandBuffer) = 0;
    std::atomic<bool> accepted{};
};
const char* StageDepthChoice(vk::ImageView expected,const std::shared_ptr<DepthChoice>& choice);
}
namespace Core::Vkb::Graphics {
bool MatchesDepth(const Stream::Job& job,vk::ImageView expected);
}
