// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "work.h"
#include <vector>

// The schedule is local to one publication. The version numbers are logical
// and never authorize discarding, reordering or recycling a backing store.
namespace frame_passes::skin {
enum class Phase : unsigned { Pose, Clear, Accumulate, Normalize };
struct Mesh {
    u64 key;
    u32 vertices, indices, bones;
    bool active, normals;
    std::array<u64,4> shaders;
};
struct Command {
    u64 key, shader;
    Phase phase;
    u32 groups, matrix, scratch;
};
struct Layout { u32 hash, buffers, writes, images; Phase phase; };
constexpr Layout layouts[]={
    {0xb5a91460,7,0x30,0,Phase::Pose},{0xbdcd8c92,13,0xcc0,0,Phase::Pose},
    {0x46e97de8,7,0x30,0,Phase::Pose},{0x54e22353,7,0x30,0,Phase::Pose},
    {0xdca25e50,8,0x60,1,Phase::Pose},{0x06b8f121,8,0x60,1,Phase::Pose},
    {0xa2f5a6cc,12,0x700,1,Phase::Pose},
    {0x48ff2aab,1,1,0,Phase::Clear},{0x9a6cbac7,4,8,0,Phase::Accumulate},
    {0xf9a5a832,3,2,0,Phase::Normalize}
};
constexpr unsigned count=std::size(layouts);
constexpr unsigned Match(u64 hash,Phase phase,u32 buffers,u32 writes,u32 images,u32 samplers) {
    for(unsigned i=0;i<count;++i) {
        const auto& l=layouts[i];
        if(l.hash==hash && phase==l.phase && buffers==l.buffers && writes==l.writes &&
           images==l.images && samplers==images)return i;
    }
    return count;
}
inline bool Schedule(std::span<const Mesh> meshes,u64 matrixBytes,std::vector<Command>& out) {
    out.clear();
    u64 bones=0;
    for(const Mesh& m:meshes) {
        if(!m.active && !m.normals)continue;
        if(!m.key || !m.vertices || m.vertices>65535*64u)return false;
        if(m.active && (!m.shaders[0] || (bones+=m.bones)>matrixBytes/64 || bones>65536))return false;
        if(m.normals && (!m.shaders[1] || !m.shaders[2] || !m.shaders[3] ||
           !m.indices || m.indices%3 || m.indices/3>65535*64u))return false;
    }
    u32 matrix=0, version=0;
    for(const Mesh& m:meshes)if(m.active) {
        out.push_back({m.key,m.shaders[0],Phase::Pose,(m.vertices+63)/64,matrix,0});
        matrix+=m.bones;
    }
    // Read pose (or the published mesh), then rewrite in place. Scratch may
    // be cleared for the next mesh only after this normalize has consumed it.
    for(const Mesh& m:meshes)if(m.normals) {
        ++version;
        for(auto phase:{Phase::Clear,Phase::Accumulate,Phase::Normalize}) {
            const auto items=phase==Phase::Accumulate?m.indices/3:m.vertices;
            out.push_back({m.key,m.shaders[unsigned(phase)],phase,(items+63)/64,0,version});
        }
    }
    return !out.empty();
}
}
