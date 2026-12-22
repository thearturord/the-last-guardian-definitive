// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "igpu.h"
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

// Compute shapes for the cave. A slot identifies a role, never an address.
// The producer supplies the buffers and views. Dispatch dimensions and access
// mode are outputs of the plan. Unsupported layouts must stay with their owner.
namespace frame_passes {
using u32=std::uint32_t;
using u64=std::uint64_t;
struct Image { u32 width{},height{},format{},depth{1}; constexpr bool operator==(const Image&) const=default; };
/// The fog volume: the game's 128x72 cells a slice, or ours of half that (TLG_FOG_GRID=64x36). The 128 slices are checked with every shape.
constexpr bool FogVolume(const Image& i) { return i.format==97 && ((i.width==128 && i.height==72) || (i.width==64 && i.height==36)); }
// Our own facing cull (facing.comp) takes the bindings of the game's a3c4525b and runs as one group.
inline constexpr u64 OwnFacing=0x1a3c4525bull;
struct Work {
    std::array<u32,3> groups;
    u32 buffers{}, images{}, samplers{}, writeBuffers{}, writeImages{};
    constexpr bool WritesBuffer(unsigned i) const { return i<buffers && (writeBuffers & (1u<<i)); }
    constexpr bool WritesImage(unsigned i) const { return i<images && (writeImages & (1u<<i)); }
    constexpr bool operator==(const Work&) const=default;
};
// SimParticle's grid follows the batch, not the pool capacity or the number
// alive. The zero value means no dispatch. Keep values, never a guest pointer.
struct ParticleBatch {
    u32 count{}, first{};
    static ParticleBatch Read(std::span<const std::uint8_t> constants) {
        // Ptcl_InstanceParam4 at byte 416 of binding 0. Word 105 is alive.
        if(constants.size()<107*4) return {};
        ParticleBatch batch;
        std::memcpy(&batch.count,constants.data()+104*4,4);
        std::memcpy(&batch.first,constants.data()+106*4,4);
        return batch;
    }
};
constexpr bool IsParticle(u64 program) {
    return program==0x1171c360 || program==0xa4f2ed2d || program==0x82c47ba4 || program==0x7a83ef95;
}
constexpr std::optional<Work> Plan(u64 program, std::span<const u64> bytes, std::span<const Image> images, ParticleBatch batch={}) {
    // Limits are intentionally narrower than Vulkan's. Don't dispatch
    // unknown work on a merely plausible allocation size.
    if(bytes.size()>31 || images.size()>31) return {};
    for(auto n:bytes) if(!n || n>(1ull<<30)) return {};
    for(unsigned i=0;i<images.size();++i) {
        auto v=images[i];
        // (the fog's two volumes are 128 deep; three skinning variants sample one 64-deep volume)
        const bool sampledVolume=i==0 && (program==0xdca25e50 || program==0x06b8f121 || program==0xa2f5a6cc);
        const bool fogVolume=(program==0x572b61b9 && i>=8) || (program==0x8bcef68b && i==2);
        if(!v.width || !v.height || !v.format || v.depth!=(fogVolume?128u:sampledVolume?64u:1u)) return {};
    }
    auto linear=[&](u64 count,u32 width,u32 writes)->std::optional<Work> {
        if(!images.empty() || !count || count>65535ull*width) return {};
        return Work{{u32((count+width-1)/width),1,1},u32(bytes.size()),0,0,writes,0};
    };
    auto exact=[&](unsigned i,u32 format,u32 w,u32 h){
        return i<images.size() && images[i].format==format && images[i].width==w && images[i].height==h;
    };
    switch(program) {
    // The two culls use different programs. The facing variant has a
    // persistent wide grid. It cannot inherit the sphere grid.
    case 0xeb218825:
        if(bytes.size()!=6 || bytes[0]!=32 || bytes[1]!=1456 || bytes[3]!=216 ||
           bytes[4]%4 || bytes[2]!=bytes[4]*32 || bytes[5]!=96) return {};
        return linear(1,1,0x18);
    case 0xa3c4525b: case OwnFacing:
        if(bytes.size()!=10 || bytes[0]!=32 || bytes[1]!=64 || bytes[2]!=1456 ||
           bytes[4]!=135200 || bytes[5]!=270400 || (bytes[7]!=216 && bytes[7]!=432) ||
           bytes[8]%4 || bytes[3]!=20*bytes[8] || bytes[6]!=32*bytes[8] || bytes[9]!=160) return {};
        return linear(program==OwnFacing ? 1 : 64,1,0x180);
    // Per-emitter variants. Optional streams sit between the common
    // simulation records and the final output arrays.
    case 0x1171c360: case 0xa4f2ed2d: case 0x82c47ba4: case 0x7a83ef95: {
        const bool extra=program==0xa4f2ed2d || program==0x7a83ef95;
        const bool second=program==0x1171c360 || program==0xa4f2ed2d;
        const unsigned tail=5+(extra?4:0)+(second?2:0);
        if(bytes.size()!=tail+5 || bytes[0]!=496 || bytes[1]!=4915200 || bytes[2]!=96 ||
           bytes[3]!=144 || bytes[4]!=5242880 || bytes[tail]!=1966080 || bytes[tail+1]!=80 ||
           bytes[tail+2]!=288 || bytes[tail+3]!=6881280 || bytes[tail+4]!=144+(tail-5)*16) return {};
        if(extra && (bytes[5]!=655360 || bytes[6]!=1310720 || bytes[7]!=48 || bytes[8]!=8192))return {};
        if(second && (bytes[tail-2]!=2621440 || bytes[tail-1]!=1310720))return {};
        // The shader addresses first + thread index in a pool of 240-byte records.
        if(u64(batch.first)+batch.count>bytes[1]/240) return {};
        return linear(batch.count,64,(1u<<4)|(extra?1u<<6:0)|(second?1u<<(tail-1):0)|(9u<<tail));
    }
    case 0x252f2091:
        if(!bytes.empty() || images.size()!=2 || images[0].format!=122 || images[0].depth!=1 || !exact(1,100,16,16))return {};
        return Work{{images[1].width,images[1].height,1},0,2,1,0,2};

    // The five other variants of cs_skinning the cave runs (census of shapes, recording m4ref1, 19 Dec 2026). All write
    // 32 bytes a vertex in groups of 64, like the two below. Only the observed layouts are known: anything else is refused.
    case 0x54e22353: {
        // Seven buffers as b5a91460, but 64 bytes a vertex in and 32 in binding 2 (one size seen: 76 vertices).
        if(bytes.size()!=7 || bytes[1]!=384 || bytes[4]!=bytes[5] || bytes[4]%32 || bytes[0]!=2*bytes[4] ||
           bytes[2]!=bytes[4] || bytes[3]!=4194304 || bytes[6]!=112)return {};
        return linear(bytes[4]/32,64,0x30u);
    }
    case 0xdca25e50: case 0x06b8f121: case 0xa2f5a6cc: {
        // These sample one 64x64x64 volume (format 44) with one sampler. Two pools of fixed size (632,832 and 1,265,664
        // bytes) and the 4 MiB pool are bound whole.
        const bool twelve=program==0xa2f5a6cc;
        const u32 first=twelve?9:5;
        if(images.size()!=1 || !exact(0,44,64,64) || bytes.size()!=(twelve?12u:8u) || bytes[0]%32 || !bytes[0] ||
           bytes[first]!=bytes[0] || bytes[first+1]!=bytes[0])return {};
        const u64 vertices=bytes[0]/32;
        if(vertices>65535ull*64)return {};
        if(twelve) {
            // (binding 1 has two bytes a vertex: a descriptor reports whole words of it, a live binding all of it)
            if((bytes[1]!=vertices*2 && bytes[1]!=vertices*2/4*4) || bytes[2]!=384 || bytes[3]!=vertices*16 ||
               bytes[4]!=1265664 || bytes[5]!=632832 || bytes[6]!=4194304 || bytes[7]!=bytes[0] ||
               bytes[8]!=vertices*4 || bytes[11]!=240)return {};
        }else if(bytes[1]!=384 || bytes[2]!=632832 || bytes[3]!=1265664 || bytes[4]!=4194304 || bytes[7]!=176)return {};
        return Work{{u32((vertices+63)/64),1,1},u32(bytes.size()),1,1,twelve?0x700u:0x60u,0};
    }
    // (46e97de8 has b5a91460's bindings exactly.)
    case 0xb5a91460: case 0xbdcd8c92: case 0x46e97de8: {
        const bool wide=program==0xbdcd8c92;
        const u32 first=wide?6:4;
        if(bytes.size()!=(wide?13:7) || bytes[wide?0:1]!=384 ||
           bytes[first]!=bytes[first+1] || bytes[first]%32) return {};
        auto vertices=bytes[first]/32;
        if(wide) {
            // (binding 10 has a byte a vertex: a descriptor reports whole words of it, a live binding all of it)
            if(bytes[1]!=vertices*16 || bytes[2]!=256 || bytes[3]!=vertices*64 || bytes[4]!=1798912 ||
               bytes[5]!=4194304 || bytes[8]!=vertices*24 || bytes[9]!=bytes[first] ||
               (bytes[10]!=vertices/4*4 && bytes[10]!=vertices) || bytes[11]!=bytes[first] || bytes[12]!=208)return {};
        }else if(bytes[0]!=bytes[first] || bytes[2]<bytes[0] || bytes[3]!=4194304 || bytes[6]!=112)return {};
        return linear(vertices,64,wide?0xcc0u:0x30u);
    }
    case 0xcdb2ad36: case 0x07d8296d: case 0x08d09057: case 0x3cc5f11c: {
        const bool paint=program==0x3cc5f11c,force=paint || program==0x08d09057;
        const u32 wet=force?3:program==0xcdb2ad36?1:2;
        if(bytes.size()!=(paint?6:force?5:4) || bytes[0]%32) return {};
        // Each Wet step works on one half per vertex. Keep even a dry
        // destination. A byte count is never proof a force cannot act.
        // The descriptor reports complete 4-byte words. In particular
        // N=39 has only 76 bytes reported in the packed-half descriptor.
        // A live binding has all of them: 2 bytes a vertex.
        const auto count=bytes[0]/32;
        if((bytes[paint?4:wet]!=(count/2)*4 && bytes[paint?4:wet]!=count*2) || (paint && bytes[3]!=count*4))return {};
        if(force && (bytes[1]!=96 || bytes[2]!=8192 || bytes.back()!=(paint?96:64)))return {};
        if(program==0x07d8296d) {
            // (the image it reads has been seen at two sizes, in the cave: neither decides the grid)
            if(bytes[1]!=192 || bytes[3]!=112 || images.size()!=1 || (!exact(0,100,4,4) && !exact(0,100,128,128)))return {};
            return Work{{u32((count+255)/256),1,1},4,1,1,4,0};
        }
        if(!force && (bytes[2]!=16 || bytes[3]!=64))return {};
        return linear(count,256,paint?0x18u:1u<<wet);
    }
    case 0x1930bb5e: {
        if(images.size()!=5 || bytes.size()!=3 || bytes[1]!=4416 || bytes[2]!=32) return {};
        const auto dst=images[0];
        if(dst.format!=9 || !dst.width || !dst.height ||
           images[2].width!=dst.width*2 || images[2].height!=dst.height*2 ||
           images[2].format!=64 || !exact(1,130,dst.width,dst.height) || !exact(3,103,90,1) || !exact(4,103,128,1)) return {};
        const u32 x=(dst.width+15)/16,y=(dst.height+15)/16;
        if(bytes[0]!=u64(x)*y*8) return {};
        return Work{{x,y,1},3,5,2,0,1};
    }
    case 0xb3400085: {
        // The occlusion's tile cull (cs_saotilecull). It writes the list the occlusion reads: 8 bytes for each tile of 16x16
        // texels of the half-size depth. In the cave it runs 5x3 groups for 10x6 tiles. The third block, 128 bytes, changes every frame.
        if(images.size()!=2 || bytes.size()!=3 || bytes[0]!=4416 || bytes[2]!=128) return {};
        const auto dst=images[0];
        if(dst.format!=9 || !dst.width || !dst.height || !exact(1,130,dst.width,dst.height)) return {};
        const u32 x=(dst.width+15)/16,y=(dst.height+15)/16;
        if(bytes[1]!=u64(x)*y*8) return {};
        return Work{{(x+1)/2,(y+1)/2,1},3,2,1,1u<<1,0};
    }
    case 0x572b61b9: {
        if(images.size()!=10 || bytes.size()!=6 || bytes[0]!=688 || bytes[1]!=608 ||
           bytes[2]!=16 || bytes[3]!=192 || bytes[4]!=1472 || bytes[5]!=94208) return {};
        for(unsigned i=0;i<4;i++) if(images[i].format!=126 || images[i].width!=images[0].width || images[i].height!=images[0].width || !igpu::ShadowInput(images[i].width)) return {};
        // The four shaft textures: the 8x8 default, or a light's 512x512 projector texture. The recordings hold three defaults and one
        // projector; live (fogchk2, 19 Dec) 78 of 165 sampled frames had four defaults. Sampled only: their shape sets no group and no write.
        for(unsigned i=4;i<8;i++) if(!exact(i,44,8,8) && !exact(i,139,512,512))return {};
        for(unsigned i=8;i<10;i++) if(!FogVolume(images[i]) || images[i].width!=images[9].width || images[i].height!=images[9].height) return {};
        return Work{{(images[9].width+7)/8,(images[9].height+7)/8,1},6,10,2,0,1u<<9};
    }
    // The two programs that follow the fog volume (census of shapes, m4ref1: one shape each, once a frame, groups of 8x8).
    // lightvolumerasterize: the new volume and the view's depth into a picture of half the size.
    case 0x8bcef68b:
        if(bytes.size()!=3 || bytes[0]!=16 || bytes[1]!=688 || bytes[2]!=608 || images.size()!=3 || !exact(0,122,images[1].width/2,images[1].height/2) ||
           !images[0].width || !images[0].height || images[1].format!=130 || images[1].depth!=1 || !FogVolume(images[2]))return {};
        return Work{{(images[0].width+7)/8,(images[0].height+7)/8,1},3,3,1,0,1};
    // lightvolumechromaticaberration: that picture into a second one of the same size.
    case 0x8d146043:
        if(bytes.size()!=1 || bytes[0]!=608 || images.size()!=2 || !images[0].width || !images[0].height ||
           !exact(0,122,images[1].width,images[1].height) || images[1].format!=122 || images[1].depth!=1)return {};
        return Work{{(images[0].width+7)/8,(images[0].height+7)/8,1},1,2,1,0,1};
    default: return {};
    }
}
} // namespace frame_passes
