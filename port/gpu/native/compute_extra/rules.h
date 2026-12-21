// SPDX-License-Identifier: GPL-2.0-or-later
// Planning rules for the cave's compute programs that frame_passes::Plan (work.h) does not know: the 42 of the live plan check
// (launches aoown1, fog1, fogown1: one set in all three). Header-only, engine-free, and of the same kind as work.h: the producer gives
// the buffer sizes and images it binds, the rule gives the groups and what is written, or refuses. A slot is a role, never an address.
//
// Where a rule comes from (native plan/opus-m4-compute.md): the live shape census (vkb.compute.m4_shapes) of five launches, every shape
// with its count; the KB's gpu_shaders families; the light11 Vulkan capture for lifetimes. tests/m4/compute_extra/rules.cpp holds every
// rule against every recorded shape and against broken ones. A rule is written only where the groups follow from what is bound;
// where they come from a count inside the constants (not in the census), the program is listed with that reason and refused.
#pragma once
#include "../frame_passes/igpu.h"
#include <array>
#include <optional>
#include <span>
#include "../frame_passes/work.h"

namespace compute_extra {
using frame_passes::Image;
using frame_passes::ParticleBatch;
using frame_passes::u32;
using frame_passes::u64;
using frame_passes::Work;

enum class Family : std::uint8_t { VertexCluster, Raycast, Normals, InstanceCount, Fur, Grass, Water, Rain, Particles, Lighting, FogVolume, Post, Skinning };
inline constexpr std::array<const char*, 13> FamilyNames{"vertex cluster", "gpu raycast", "normal reconstruction", "instance counts", "fur", "grass",
                                                          "water", "rain", "particles", "lighting", "fog volume", "post", "skinning"};
/// How a program is planned here
enum class Basis : std::uint8_t {
    Sizes,     ///< groups follow from a bound buffer's or image's size
    Fixed,     ///< one layout, one grid in every launch (the grid is a constant of the layout)
    Batch,     ///< the particle batch in the constants (work.h ParticleBatch), the layout of a ruled particle program
    Constants, ///< refused: the count is in the constants and not identified
    Indirect,  ///< refused: indirect arguments (the lighting's own tables, native/lighting)
};
struct Program {
    u32 hash;
    const char* name; ///< KB gpu_shaders.family
    Family family;
    Basis basis;
    const char* owner; ///< who issues it in a93235bb: "game", or the native stage that already does
};
/// The 42 programs without a work.h rule (a93235bb), largest first by live dispatches (fog1)
inline constexpr std::array<Program, 42> Programs{{
    {0x54b67dbe, "cs_simvertexcluster_cs_applyvertexcluster", Family::VertexCluster, Basis::Constants, "game"},
    {0xcda6fb39, "cs_simvertexcluster_cs_animvertexcluster", Family::VertexCluster, Basis::Sizes, "game"},
    {0xe15f3156, "cs_raycast_cs_raycast", Family::Raycast, Basis::Constants, "game"},
    {0x48ff2aab, "cs_fixvertexnormal_cs_clearnormal", Family::Normals, Basis::Constants, "skin stage (frame_passes/skin.h)"},
    {0x9a6cbac7, "cs_fixvertexnormal_cs_calculatenormal", Family::Normals, Basis::Constants, "skin stage (frame_passes/skin.h)"},
    {0xf9a5a832, "cs_fixvertexnormal_cs_normalizenormal", Family::Normals, Basis::Sizes, "skin stage (frame_passes/skin.h)"},
    {0x96d32d22, "cs_instancecullsort_cs_clearinstanccount", Family::InstanceCount, Basis::Sizes, "game"},
    {0xee29a0b1, "cs_simfur_cs_instanceupdate", Family::Fur, Basis::Sizes, "game"},
    {0x9369a7f3, "cs_aabb_cs_aabb", Family::Raycast, Basis::Constants, "game"},
    {0x63375a84, "cs_tilecull_cs_tilecullreduce", Family::Lighting, Basis::Sizes, "M3 lighting (native/lighting)"},
    {0x9c667237, "cs_tilecull_cs_clearindirectargs", Family::Lighting, Basis::Fixed, "M3 lighting (native/lighting)"},
    {0xd3bcee20, "cs_tilecull_cs_tileculldepthrange", Family::Lighting, Basis::Sizes, "M3 lighting (native/lighting)"},
    {0x3720723f, "cs_cs_simparticle_simparticle", Family::Particles, Basis::Batch, "game"},
    {0x270e7baa, "cs_ambientlighting_cs_ambientlighting", Family::Lighting, Basis::Fixed, "game"},
    {0xc7bc26c4, "deferred_cs_deferred", Family::Lighting, Basis::Indirect, "M3 lighting (native/lighting)"},
    {0xf3d1253d, "deferred_cs_deferred", Family::Lighting, Basis::Indirect, "M3 lighting (native/lighting)"},
    {0x576b40da, "lightvolume_cs_clearlightvolume", Family::FogVolume, Basis::Sizes, "game"},
    {0x9878bcc6, "cs_simwater_cs_watersimulate", Family::Water, Basis::Sizes, "game"},
    {0x368c02c1, "deferredindirect_cs_deferred_indirect", Family::Lighting, Basis::Sizes, "game"},
    {0x91e828e6, "cs_simwater_cs_waternormal", Family::Water, Basis::Sizes, "game"},
    {0x950403da, "cs_tracking_cs_tracking", Family::Raycast, Basis::Fixed, "game"},
    {0x1d99a308, "cs_simgrass_cs_instanceupdate", Family::Grass, Basis::Sizes, "game"},
    {0x703f6ea8, "cs_simwater_cs_waternormal", Family::Water, Basis::Sizes, "game"},
    {0xb664417a, "cs_trackoffsetraycast_cs_trackoffsetraycast", Family::Raycast, Basis::Constants, "game"},
    {0xb83c7cee, "cs_simwater_cs_waterforce", Family::Water, Basis::Sizes, "game"},
    {0xc47e2cf0, "cs_simvertexcluster_cs_simvertexcluster", Family::VertexCluster, Basis::Constants, "game"},
    {0x775d0654, "deferredindirect_cs_deferred_indirect", Family::Lighting, Basis::Sizes, "M3 lighting (native/lighting)"},
    {0xa213a5b9, "cs_simrain_cs_simrain", Family::Rain, Basis::Sizes, "game"},
    {0xd73a8ecd, "cs_simwater_cs_waternormal", Family::Water, Basis::Sizes, "game"},
    {0x8da019a4, "cs_instancecullsort_cs_copyinstanccount", Family::InstanceCount, Basis::Fixed, "game"},
    {0x13c0900c, "cs_simparticle_cs_pushupdateparticle", Family::Particles, Basis::Constants, "game"},
    {0x144587bf, "cs_postprocess_postprocess2", Family::Post, Basis::Sizes, "game"},
    {0xc8ea8671, "cs_postprocess_postprocess", Family::Post, Basis::Sizes, "game"},
    {0xcd3a202a, "fogvolume_cs_fogvolume", Family::FogVolume, Basis::Fixed, "game"},
    {0x759de64b, "lightvolume_cs_lightvolume", Family::FogVolume, Basis::Sizes, "game"},
    {0x42ea4492, "cs_simwater_cs_watermove", Family::Water, Basis::Sizes, "game"},
    {0x5d756296, "cs_cs_simparticle_simparticle", Family::Particles, Basis::Batch, "game"},
    {0x65e17b1c, "cs_simwater_cs_waternoise", Family::Water, Basis::Sizes, "game"},
    {0x2222f99c, "cs_skinning_cs_skinning", Family::Skinning, Basis::Sizes, "game"},
    {0xe0a98145, "cs_simfur_cs_instanceprepro", Family::Fur, Basis::Sizes, "game"},
    {0x2c06b143, "deferred_cs_deferred", Family::Lighting, Basis::Indirect, "game"},
    {0xe9523c39, "deferred_cs_deferred", Family::Lighting, Basis::Indirect, "game"},
}};
inline constexpr const Program* Find(u64 hash) {
    for (const Program& p : Programs) if (p.hash == hash) return &p;
    return nullptr;
}

/// Images whose size a program's plan does not depend on (they change with the room or the scene; their formats are still checked)
constexpr bool SizeFree(u64 program, unsigned image) {
    switch (program) {
    case 0x270e7baa: return image < 10;
    case 0x368c02c1: return image == 6;
    case 0x775d0654: return (image >= 6 && image <= 15) || image == 17;
    default: return false;
    }
}

// Only predict dispatch dimensions at an existing recording site. The
// indirect GPU arguments are offsets, never host-visible group counts.
constexpr std::optional<u32> TileOffset(u64 program) {
    switch (program) {
    case 0xf3d1253d: case 0x2c06b143: return 0;
    case 0xc7bc26c4: case 0xe9523c39: return 12;
    default: return {};
    }
}
inline std::optional<Work> FromConstants(u64 program, std::span<const std::uint8_t> block) {
    u32 offset=0;
    Work w{{0,1,1}};
    switch (program) {
    case 0x54b67dbe:
        if (block.size()!=48) return {};
        w={w.groups,6,1,1,32,0};
        break;
    case 0xc47e2cf0:
        if (block.size()!=32) return {};
        w={w.groups,9,0,0,4,0};
        break;
    case 0xe15f3156: case 0x9369a7f3: case 0xb664417a:
        if (block.size()!=96) return {};
        offset=8;
        w={w.groups,program==0xe15f3156?7u:8u,0,0,
           program==0xe15f3156?48u:program==0x9369a7f3?80u:96u,0};
        break;
    case 0x13c0900c:
        if (block.size()!=496) return {};
        offset=416;
        w={w.groups,12,0,0,1380,0};
        break;
    default: return {}; // normals depend on the mesh, see skin::Schedule
    }
    u32 count{};
    std::memcpy(&count,block.data()+offset,4);
    if (!count || count > 65535u*64u) return {};
    w.groups[0]=(count+63)/64;
    return w;
}

/// The plan of one dispatch, or nothing (refused: the game keeps it). `batch`: only the two particle variants read it.
constexpr std::optional<Work> Plan(u64 program, std::span<const u64> bytes, std::span<const Image> images, ParticleBatch batch = {}) {
    if (bytes.size() > 31 || images.size() > 31) return {};
    for (u64 n : bytes)
        if (!n || (n > (1ull << 30) && !(program == 0x950403da && n == ~u64{0}))) return {};
    for (const Image& image : images)
        if (!image.width || !image.height || !image.depth || !image.format ||
            image.width > 16384 || image.height > 16384 || image.depth > 2048) return {};
    const auto groups = [](u64 n, u64 per) { return u32((n + per - 1) / per); };
    const auto is = [&](unsigned i, u32 format, u32 w, u32 h, u32 d = 1) {
        return i < images.size() && images[i] == Image{w, h, format, d};
    };
    const auto shadow = [&](unsigned i, unsigned first) {
        return first < images.size() && igpu::ShadowInput(images[first].width) &&
               is(i, 126, images[first].width, images[first].width);
    };
    const auto square = [&](unsigned i, u32 format) { // (the water's grids: a square of a multiple of 8)
        return i < images.size() && images[i].format == format && images[i].width == images[i].height && images[i].depth == 1 &&
               images[i].width % 8 == 0 && images[i].width >= 8 && images[i].width <= 4096;
    };
    const auto all = [&](std::initializer_list<u64> want) { // (0: any size, checked by the rule itself)
        if (bytes.size() != want.size()) return false;
        unsigned i = 0;
        for (u64 w : want) {
            if (w != 0 && bytes[i] != w) return false;
            ++i;
        }
        return true;
    };
    constexpr u64 Whole = ~u64{0};
    switch (program) {
    // Vertex clusters. The animation step runs a thread a cluster of 8 bytes (binding 1), 64 a group, and writes binding 1.
    case 0xcda6fb39:
        if (!images.empty() || !all({32, 0, 4096000, 64}) || bytes[1] % 8 || bytes[1] / 8 > 65535ull * 64) return {};
        return Work{{groups(bytes[1], 512), 1, 1}, 4, 0, 0, 0b10, 0};
    // Normal reconstruction, last step: a thread a vertex of 32 bytes (binding 1). (frame_passes/skin.h schedules it from the mesh.)
    case 0xf9a5a832:
        if (!images.empty() || !all({6291456, 0, 64}) || bytes[1] % 32 || bytes[1] > 65535ull * 2048) return {};
        return Work{{groups(bytes[1], 2048), 1, 1}, 3, 0, 0, 0b10, 0};
    // Instance counts around the two culls of work.h (eb218825 and a3c4525b bind the same 216- or 432-byte counter block).
    case 0x96d32d22:
        if (!images.empty() || bytes.size() != 2 || (bytes[0] != 216 && bytes[0] != 432) || bytes[1] != 64) return {};
        return Work{{9, u32(bytes[0] / 216), 1}, 2, 0, 0, 0b1, 0};
    case 0x8da019a4:
        if (!images.empty() || !all({432, 64})) return {};
        return Work{{9, 1, 1}, 2, 0, 0, 0b1, 0};
    // Fur: the preparation reads n instances of 16 bytes (binding 1, the 5n-byte binding 2 is their 80-byte records) and writes binding 1;
    // the update a thread an instance of 80 bytes (binding 1), with records of 16, 128, 176 and 128 bytes beside them.
    case 0xe0a98145:
        if (!images.empty() || bytes.size() != 4 || bytes[0] != 608 || bytes[1] % 16 || bytes[1] > 65535ull * 1024 || bytes[2] != 5 * bytes[1] || bytes[3] != bytes[1]) return {};
        return Work{{groups(bytes[1], 1024), 1, 1}, 4, 0, 0, 0b10, 0};
    case 0xee29a0b1: {
        if (!images.empty() || bytes.size() != 14 || bytes[1] % 80) return {};
        const u64 n = bytes[1] / 80;
        if (n > 65535ull * 64) return {};
        if (!all({608, 0, 128 * n, 32, 270400, 16 * n, 176 * n, 16 * n, 16900, 270400, 12000, 7680, 6400, 128 * n}) || bytes[1] != 80 * n) return {};
        return Work{{groups(n, 64), 1, 1}, 14, 0, 0, (1u << 5) | (1u << 6) | (1u << 7) | (1u << 13), 0};
    }
    // Grass: a thread an instance; 112, 176 and 128 bytes an instance in bindings 1, 2 and 3 (and 8 = 3); writes bindings 2 and 8.
    case 0x1d99a308: {
        if (!images.empty() || bytes.size() != 10 || bytes[3] % 128) return {};
        const u64 n = bytes[3] / 128;
        if (n > 65535ull * 64) return {};
        if (!all({288, 112 * n, 176 * n, 128 * n, 8000, 1536, 32, 6400, 128 * n, 160})) return {};
        return Work{{groups(n, 64), 1, 1}, 10, 0, 0, (1u << 2) | (1u << 8), 0};
    }
    // Rain: a thread a drop of 192 bytes (bindings 1 and 5), one square shadow map (format 126) and one sampler.
    case 0xa213a5b9: {
        if (bytes.size() != 7 || bytes[1] % 192 || images.size() != 1 || !shadow(0, 0)) return {};
        const u64 n = bytes[1] / 192;
        if (n > 65535ull * 64) return {};
        if (!all({224, 192 * n, 8000, 1536, 848, 192 * n, 160})) return {};
        return Work{{groups(n, 64), 1, 1}, 7, 1, 1, (1u << 1) | (1u << 5), 0};
    }
    // Water: grids of N x N (format 100 heights, 78 normals), 8x8 a group. Each program's images and what it writes, in order.
    case 0x9878bcc6: // simulate: three heights (previous, next, current); writes the second
        if (!all({48}) || images.size() != 3 || !square(0, 100) || images[1] != images[0] || images[2] != images[0]) return {};
        return Work{{images[0].width / 8, images[0].width / 8, 1}, 1, 3, 0, 0, 0b10};
    case 0x91e828e6: case 0x703f6ea8: // normal: heights in, normals (78) and a height out
        if (!all({48}) || images.size() != 3 || !square(0, 100) || images[1] != Image{images[0].width, images[0].width, 78, 1} || images[2] != images[0]) return {};
        return Work{{images[0].width / 8, images[0].width / 8, 1}, 1, 3, 0, 0, 0b110};
    case 0xd73a8ecd: // normal with a 16x16 detail grid and a sampler
        if (!all({48}) || images.size() != 4 || !square(0, 100) || images[1] != Image{images[0].width, images[0].width, 78, 1} || !square(2, 100) ||
            images[2].width >= images[0].width || images[3] != images[0])
            return {};
        return Work{{images[0].width / 8, images[0].width / 8, 1}, 1, 4, 1, 0, 0b1010};
    case 0xb83c7cee: // force: the forces of a frame (512 and 1,056 bytes) into one height grid
        if (!all({32, 512, 1056}) || images.size() != 1 || !square(0, 100)) return {};
        return Work{{images[0].width / 8, images[0].width / 8, 1}, 3, 1, 0, 0, 0b1};
    case 0x42ea4492: // move: four height grids, writes the last two
        if (!all({16}) || images.size() != 4 || !square(0, 100) || images[1] != images[0] || images[2] != images[0] || images[3] != images[0]) return {};
        return Work{{images[0].width / 8, images[0].width / 8, 1}, 1, 4, 0, 0, 0b1100};
    case 0x65e17b1c: // noise into one height grid
        if (!all({48, 1056}) || images.size() != 1 || !square(0, 100)) return {};
        return Work{{images[0].width / 8, images[0].width / 8, 1}, 2, 1, 0, 0, 0b1};
    // Fog volume: the clear of the 128x72x128 volume (format 97), 8x8 a group over its first two axes, every slice in each group
    case 0x576b40da:
        if (!bytes.empty() || images.size() != 1 || images[0].format != 97 || images[0].depth != 128 || images[0].width % 8 || images[0].height % 8 ||
            images[0].width > 1024 || images[0].height > 1024)
            return {};
        return Work{{images[0].width / 8, images[0].height / 8, 1}, 0, 1, 0, 0, 0b1};
    // The other light volume program (seen outside m4ref1's frames): the fog's 572b61b9's layout with a 1,472-byte light list, the two
    // volumes in images 8 and 9, writes the second
    case 0x759de64b:
        if (!all({1472, 688, 16, 608}) || images.size() != 10) return {};
        for (unsigned i = 0; i < 4; ++i) if (!shadow(i, 0) || !is(4 + i, 44, 8, 8)) return {};
        if (!is(8, 97, 128, 72, 128) || !is(9, 97, 128, 72, 128)) return {};
        return Work{{16, 9, 1}, 4, 10, 2, 0, 1u << 9};
    // fogvolume: one layout, one grid (1x36: the volume's height), writes the 64x36x128 volume (format 76)
    case 0xcd3a202a:
        if (!all({688, 848, 608, 112}) || images.size() != 2 || !shadow(0, 0) || !is(1, 76, 64, 36, 128)) return {};
        return Work{{1, 36, 1}, 4, 2, 1, 0, 0b10};
    // Lighting. The tile cull as native/lighting/deferred.cpp binds it: clear (one 24-byte argument block), depth range (32x32
    // tiles of the 320x180 depth, format 130), the reduce (a group a tile row)
    case 0x9c667237:
        if (!images.empty() || !all({24})) return {};
        return Work{{1, 1, 1}, 1, 0, 0, 0b1, 0};
    case 0xd3bcee20: {
        if (!all({24, 7680, 176, 480, 176}) || images.size() != 3 || !is(0, 130, 320, 180) || images[1] != Image{images[0].width, images[0].height, 37, 1} ||
            images[2] != images[0])
            return {};
        return Work{{groups(images[0].width, 32), groups(images[0].height, 32), 1}, 5, 3, 0, 0b1011, 0};
    }
    case 0x63375a84:
        if (!images.empty() || !all({176, 480, 94208, 7680, 32768, 16384, 1920, 16384, 960, 160})) return {};
        return Work{{1, 6, 1}, 10, 0, 0, (1u << 3) | (1u << 6) | (1u << 8), 0};
    // The two full-screen lighting programs, 8x8 a group over the screen pictures (format 64 colour, 130 depth, 37 and 122 G-buffer),
    // then a 128x128 table (format 143) and one picture that changes with the scene (512x512 format 143, or 1x1 / 128x128 format 37);
    // 775d0654 also the room's probe volumes as the ambient lighting binds them
    case 0x368c02c1: {
        if (!all({688, 192, 1920, 16384}) || images.size() != 7) return {};
        const Image s = images[0];
        if (s.format != 64 || s.depth != 1 || !is(1, 130, s.width, s.height) || !is(2, 37, s.width, s.height) || !is(3, 37, s.width, s.height) ||
            !is(4, 122, s.width, s.height) || !is(5, 143, 128, 128) || (images[6].format != 143 && images[6].format != 37))
            return {};
        return Work{{groups(s.width, 8), groups(s.height, 8), 1}, 4, 7, 2, 0, 1u << 4};
    }
    case 0x775d0654: {
        if (!all({688, 16384, 192, 1920, 16384}) || images.size() != 18) return {};
        const Image s = images[0];
        if (s.format != 64 || s.depth != 1 || !is(1, 130, s.width, s.height) || !is(2, 122, s.width, s.height) || !is(3, 37, s.width, s.height) ||
            !is(4, 37, s.width, s.height) || !is(5, 122, s.width, s.height) || !is(16, 143, 128, 128) || (images[17].format != 143 && images[17].format != 37))
            return {};
        for (unsigned i : {7u, 8u, 9u}) if (images[i].format != 98) return {};
        for (unsigned i : {6u, 10u, 11u, 12u, 13u, 14u, 15u}) if (images[i].format != 97 || images[i] != images[6]) return {};
        return Work{{groups(s.width, 8), groups(s.height, 8), 1}, 5, 18, 2, 0, 1u << 5};
    }
    // Ambient lighting: one group, the 688-byte view block (a 176-byte one came in 4 dispatches, refused), 15 images, writes binding 7.
    // Images 0, 2, 3 (format 98) and the six probe volumes 1, 4..9 (format 97, one size) change size with the room (2x2x2 / 7x5x5,
    // 3x4x4 / 36x36x441, 4x2x3 / 36x36x81 seen); the program is one group whatever their size, so only their formats are checked.
    case 0x270e7baa:
        if (!all({352, 16384, 688, 192, 848, 94208, 32768, 163840}) || images.size() != 15) return {};
        for (unsigned i = 10; i < 15; ++i) if (!shadow(i, 10)) return {};
        for (unsigned i : {0u, 2u, 3u}) if (images[i].format != 98) return {};
        for (unsigned i : {1u, 4u, 5u, 6u, 7u, 8u, 9u}) if (images[i].format != 97 || images[i] != images[1]) return {};
        return Work{{1, 1, 1}, 8, 15, 2, 1u << 7, 0};
    // Tracking: one layout, one group
    case 0x950403da:
        if (!images.empty() || !all({96, 28672, 354404, 106464, 10240, 1024, Whole, 112})) return {};
        return Work{{1, 1, 1}, 8, 0, 0, (1u << 4) | (1u << 5) | (1u << 6), 0};
    // Particles: the layouts of 82c47ba4 (no optional streams) and 7a83ef95 (the four extra streams), so their rule (work.h)
    case 0x3720723f: return frame_passes::Plan(0x82c47ba4, bytes, images, batch);
    case 0x5d756296: return frame_passes::Plan(0x7a83ef95, bytes, images, batch);
    // The post variants (outside m4ref1's frames): Post 2's grid (16x8 a group) and Post 1's (8x8), one 608-byte block, one sampler
    case 0x144587bf:
        if (!all({608}) || images.size() != 4 || images[0].format != 122 || images[1] != images[0] || !is(2, 44, 64, 64, 64) || !is(3, 44, 64, 64, 64)) return {};
        return Work{{groups(images[0].width, 16), groups(images[0].height, 8), 1}, 1, 4, 1, 0, 0b1};
    case 0xc8ea8671:
        if (!all({608}) || images.size() != 2 || images[0].format != 122 || images[1] != images[0]) return {};
        return Work{{groups(images[0].width, 8), groups(images[0].height, 8), 1}, 1, 2, 1, 0, 0b10};
    // The eighth skinning variant: 16 bytes a vertex in binding 1, 64 in 2, 32 out in bindings 5 to 8 (writes 6, 7, 8), the pools of
    // bdcd8c92 (1,798,912 and 4 MiB)
    case 0x2222f99c: {
        if (!images.empty() || bytes.size() != 10 || bytes[1] % 16) return {};
        const u64 v = bytes[1] / 16;
        if (!all({384, 16 * v, 64 * v, 1798912, 4194304, 32 * v, 32 * v, 32 * v, 32 * v, 160}) || v > 65535ull * 64) return {};
        return Work{{groups(v, 64), 1, 1}, 10, 0, 0, (1u << 6) | (1u << 7) | (1u << 8), 0};
    }
    default: return {}; // (Basis::Constants and Basis::Indirect, and anything else)
    }
}
} // namespace compute_extra
