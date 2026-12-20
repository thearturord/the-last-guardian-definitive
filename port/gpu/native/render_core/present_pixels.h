// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <span>

namespace render {
// SDR and HDR10 at 1:1, including opaque black bars. The reference does not use
// the Vulkan blit region. Spoil only a copy of the reference word.
struct PresentCheck {
    std::uint64_t different{},visible{},control{};
};
inline PresentCheck CheckPresent(std::span<const std::uint32_t> src, unsigned width,unsigned height,
                                 std::span<const std::uint32_t> dst,unsigned w,unsigned h,bool hdr=false) {
    if (!width || !height || w<width || h<height || src.size()!=std::uint64_t(width)*height ||
        dst.size()!=std::uint64_t(w)*h) return {~std::uint64_t{},0,0};
    const auto black=hdr?0xc0000000u:0xff000000u;
    PresentCheck r{};
    const unsigned left=(w-width)/2,top=(h-height)/2;
    for (unsigned y=0;y<h;++y) for (unsigned x=0;x<w;++x) {
        const bool inside=x-left<width && y-top<height;
        const auto expected=inside?src[(y-top)*width+(x-left)]:black;
        const auto actual=dst[y*w+x];
        r.visible+=inside && (expected&~black)!=0;
        r.different+=actual!=expected;
        const bool flip=x==w/2 && y==h/2;
        r.control+=actual!=(expected^unsigned(flip));
    }
    return r;
}
}
