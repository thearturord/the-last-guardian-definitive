// SPDX-License-Identifier: GPL-2.0-or-later
#include "compute_extra/rules.h"
#include <cstdio>

int main() {
    using namespace compute_extra;
    struct Example { u32 shader, size, offset, slots, writes; };
    for(auto e:std::array<Example,6>{{
        {0x54b67dbe,48,0,6,32},{0xc47e2cf0,32,0,9,4},
        {0xe15f3156,96,8,7,48},{0xb664417a,96,8,8,96},
        {0x9369a7f3,96,8,8,80},{0x13c0900c,496,416,12,1380}
    }}) {
        for(auto n:{0u,1u,64u,65u,129u,65535u*64,65535u*64+1,~0u}) {
            std::array<std::uint8_t,496> data;
            data.fill(255);
            std::memcpy(data.data()+e.offset,&n,4);
            auto view=std::span{data}.first(e.size);
            auto w=FromConstants(e.shader,view);
            if(FromConstants(e.shader,view.first(e.size-1)))return 1;
            if(n==0 || n>65535*64) { if(w)return 2; continue; }
            if(!w || w->groups!=std::array{1+(n-1)/64,1u,1u} ||
               w->buffers!=e.slots || w->writeBuffers!=e.writes)return 3;
        }
    }
    if(TileOffset(0xf3d1253d)!=0 || TileOffset(0xc7bc26c4)!=12 ||
       TileOffset(0x2c06b143)!=0 || TileOffset(0xe9523c39)!=12 || TileOffset(0))return 4;
    std::puts("PASS 6 compute count sources, 48 boundaries and 4 indirect offsets");
}
