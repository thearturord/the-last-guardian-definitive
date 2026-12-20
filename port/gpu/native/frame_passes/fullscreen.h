// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstring>
#include "native/native_draw.h"
#include "native/native_vkb_graphics.h"
#include "native/native_vkb_objects.h"

// Shared typed triangle. Inherit slots outside the pass's explicit inputs only.
namespace Core::FrameFullscreen {
namespace CG = Core::Vkb::Graphics;
template <typename T>
T R(u64 address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}
inline u64 Global(u64 ghidra) {
    return NativeDraw::ImageBase() + (ghidra - 0x1000000);
}
inline CG::ObjectRef Ref(u64 object) {
    if (object == 0) {
        return {};
    }
    return {.object = object, .id = R<u64>(object + 0x10), .pointer_gen = Core::Vkb::ObjectPointerGen(object)};
}
inline u32 FloatBits(u32 n) {
    const float f = static_cast<float>(n);
    u32 bits;
    std::memcpy(&bits, &f, 4);
    return bits;
}

/// A fullscreen draw of the stage: its own bindings by name, what earlier stages left in the context for the rest
struct DrawFacts {
    u64 ps{}, target{}, dsv{};
    u32 width{}, height{};
    u64 depth_state_field{}, factors{}, blend_field{0x3ca8};
    std::array<u64, 14> inputs{};
    u32 input_count{};
    bool own_constants{};
    struct State {
        u64 vs{}, blend{}, raster{}, depth{};
        u32 topology{5}, stencil{}, targets{1};
    };
    const State* state{};
};
inline bool DescribeDraw(u64 rd, u64 ctx, const DrawFacts& in, CG::DrawDesc& d,
                         u64 constants=0, std::span<const u8> block={}, u64 history=0) {
    if (in.input_count > in.inputs.size() || (in.own_constants && (!constants || block.empty()))) return false;
    d.Clear();
    d.kind = 1, d.count = 3, d.first = 0, d.instances = 1;
    d.vs = Ref(in.state ? in.state->vs : R<u64>(rd + 0x838));
    d.ps = Ref(in.ps);
    NativeDraw::FixedInputs fixed;
    fixed.blend = in.state ? in.state->blend : R<u64>(rd + in.blend_field);
    fixed.raster = in.state ? in.state->raster : R<u64>(rd + 0x3bf8);
    fixed.depth_stencil = in.state ? in.state->depth : R<u64>(rd + in.depth_state_field);
    fixed.dsv = in.dsv;
    fixed.ps = in.ps;
    fixed.topology = in.state ? in.state->topology : 5;
    fixed.target7 = R<u64>(ctx + 0x130e0) != 0;
    fixed.stencil_ref = in.state ? static_cast<u8>(in.state->stencil) : 0;
    for (u32 i = 0; i < 4; ++i) {
        fixed.blend_factor[i] = R<u32>(Global(in.factors) + i * 4);
    }
    fixed.viewport = {0, 0, FloatBits(in.width), FloatBits(in.height), 0, 0x3f800000u};
    d.fixed = NativeDraw::FixedStateFrom(fixed, &d.fixed_key);
    if (d.fixed == nullptr) {
        return false;
    }
    d.rtv_count = in.state ? in.state->targets : 1;
    if (!d.rtv_count || d.rtv_count > 7) return false;
    if (history && d.rtv_count!=2) return false;
    for (u32 slot=1;slot<d.rtv_count;++slot)
        if (R<u64>(ctx+0x4488+8*slot)!=(slot==1 ? history : 0)) return false;
    if (history) d.rtv[1]=Ref(history);
    d.rtv[0] = Ref(in.target);
    d.rtv[7] = Ref(R<u64>(ctx + 0x130e0));
    d.dsv = Ref(in.dsv);
    if (in.own_constants) {
        d.constants.assign(block.begin(), block.end());
    }
    for (u8 s = 0; s < 2; ++s) {
        for (u32 i = 0; i < 128; ++i) {
            const u64 object = s == 1 && i < in.input_count ? in.inputs[i] : R<u64>(ctx + 0x580 + s * 0x400 + i * 8);
            if (object != 0) {
                d.slots.push_back({.stage = s, .kind = 1, .slot = static_cast<u8>(i), .object = Ref(object)});
            }
        }
        for (u32 i = 0; i < 16; ++i) {
            if (const u64 object = R<u64>(ctx + 0x1d80 + s * 0x80 + i * 8); object != 0) {
                d.slots.push_back({.stage = s, .kind = 2, .slot = static_cast<u8>(i), .object = Ref(object)});
            }
        }
        for (u32 i = 0; i < 16; ++i) {
            CG::SlotBinding b{.stage = s, .kind = 3, .slot = static_cast<u8>(i)};
            if (i == 2 && in.own_constants) {
                b.cb.kind = CG::ConstRange::Kind::Owned, b.cb.offset = 0, b.cb.size = static_cast<u32>(block.size()), b.cb.buffer = Ref(constants);
            } else if (const u64 object = R<u64>(ctx + 0x280 + s * 0x80 + i * 8); object != 0) {
                b.cb.kind = CG::ConstRange::Kind::Engine, b.cb.buffer = Ref(object);
            }
            d.slots.push_back(b);
        }
    }
    return true;
}
} // namespace Core::FrameFullscreen
