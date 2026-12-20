// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "native/native_vkb_graphics.h"
#include "native/native_vkb_stream.h"
namespace Core::TemporalOwn {
struct Step {
    Vkb::Graphics::DrawDesc draw;
    u64 sequence{},ctx{};
    bool omission{};
    Vkb::Stream::Outcheck::Check* check{};
};
int Mode();
bool Begin(Step&,u64 rd,u64 ctx,u64 env,u64 lights,u64 v9,u32 index,const u64 (&inputs)[14]);
void Finish(Step&);
}
