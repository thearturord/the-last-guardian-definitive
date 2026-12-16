// SPDX-License-Identifier: GPL-2.0-or-later
// Shadow scene experiment (exp-shadow-scene): the PC renderer's own spotlight shadow, one uncached light, atlas slot 0.
// Pure C++20: no guest memory, game state, Vulkan, shader binaries or singletons. Converters from engine data live outside this directory.
// Design: native plan/shadow-scene-offline.md. Provenance of every engine-derived rule: shadow_scene/SOURCES.md.
#pragma once
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <variant>

namespace shadow {
using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

/// A typed registry identity: the load epoch it was made in, a dense index and the generation of that index (bumped at reuse). All three must
/// match for a key to name a live record; an index reused after removal has another generation; a world reset moves the epoch.
enum class Kind : u8 { Instance, Mesh, Material, Light, Resource, Group, Count };
struct Key {
    u64 epoch{};
    u32 index{}, generation{};
    Kind kind{Kind::Count};
    bool operator==(const Key&) const = default;
    [[nodiscard]] bool valid() const { return epoch != 0 && generation != 0 && kind != Kind::Count; }
};
/// Strict total order (deterministic tie break)
inline bool operator<(const Key& a, const Key& b) {
    if (a.epoch != b.epoch) return a.epoch < b.epoch;
    if (a.kind != b.kind) return a.kind < b.kind;
    if (a.index != b.index) return a.index < b.index;
    return a.generation < b.generation;
}

/// A sealed frame: load epoch, frame number, material epoch (the publication's material version; never a later one)
struct FrameStamp {
    u64 load{}, frame{}, material{};
    bool operator==(const FrameStamp&) const = default;
    [[nodiscard]] bool valid() const { return load != 0 && frame != 0 && material != 0; }
};

/// Every refusal is typed; nothing is silently skipped. `subject` names the record when there is one.
enum class Code : u8 {
    // store
    DeadHandle, WrongEpoch, WrongKind, InvalidRecord, StaleSeal, NoRetireProof,
    // selection / planning
    Stale, NoView, CachedLight, BorderLight, NotSlotZero, InvalidLight, InvalidBounds, UnprovenFeature, MissingMesh, MissingMaterial,
    SkinBoundsUnpublished, OccluderInputMissing, CutoutInputMissing, PoseUnpublished, MissingGroup, GroupRuleUnproven, GroupShapeUnimplemented,
    GroupListUnpublished, CustomShaderUnimplemented, InstanceSourceUnimplemented,
    UnknownMaterialMode, InvalidRange,
    // resources / graph
    NoTarget, TargetMismatch, MissingProducer, PendingWriter, StorageRenamedWithoutLease, RangeOutOfLease, AliasConflict,
    AtlasOverlap, Cycle, MissingWriter,
    // record
    NotRecorded, Cancelled, AlreadyCommitted, SinkRefused,
    Count
};
const char* CodeName(Code c);
struct Refusal {
    Code code{Code::Count};
    Key subject{};
    std::string detail;
};
template <typename T>
using Result = std::variant<T, Refusal>;
template <typename T>
bool ok(const Result<T>& r) {
    return std::holds_alternative<T>(r);
}

// ----- math (float, explicit operation order: the order is part of the decision)
using Vec3 = std::array<float, 3>;
struct Box {
    Vec3 lo{}, hi{};
};
struct Plane {
    Vec3 n{};
    float d{};
};
/// World from object: three rows of four, column vectors (world[r] = m[4r] x + m[4r+1] y + m[4r+2] z + m[4r+3])
using Mat34 = std::array<float, 12>;
/// Clip from world in the engine's memory layout, row vectors: clip[c] = x m[c] + y m[4+c] + z m[8+c] + m[12+c]
using Mat44 = std::array<float, 16>;
inline bool Finite(float f) {
    return std::isfinite(f);
}
inline bool Finite(const Vec3& v) {
    return Finite(v[0]) && Finite(v[1]) && Finite(v[2]);
}
template <std::size_t N>
bool Finite(const std::array<float, N>& a) {
    for (const float f : a) {
        if (!Finite(f)) return false;
    }
    return true;
}
inline bool Finite(const Box& b) {
    return Finite(b.lo) && Finite(b.hi);
}
/// FNV-1a over bytes (trace payload identity; not a security hash)
inline u64 Fnv(const void* p, std::size_t n, u64 h = 0xcbf29ce484222325ull) {
    const auto* b = static_cast<const u8*>(p);
    for (std::size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}
} // namespace shadow
