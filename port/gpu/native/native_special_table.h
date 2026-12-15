// SPDX-License-Identifier: GPL-2.0-or-later
// C8 special entries, native leaf (TLG_C8_NATIVE_LEAVES=1 with TLG_C8_SPECIAL=1; native plan/c8/c8r-special-table-leaf.md): the vertex modifier entry's
// resource table virtual (vtable 0x26dbfc8 + 0x58 = 0x0198c800) and the surface snapshot it takes (0x01d894e0), read off out/eboot.elf instruction by
// instruction. Header only: the port (native_zpass_gen.cpp) and the offline harness (native plan/c8/c8r-tools/st_test.cpp, the engine's machine code
// against this on random worlds) include it with their own environment.
//
// Env provides: u64 G(u64 ghidra) (a global's address), u64 Lookup(u64 table, u64 object) (FUN_01c59060), u64 Tcb() (the guest thread block),
// u64 Self() / void MutexLock(u64) / void MutexUnlock(u64) (the libc imports the engine calls), void Release(u64 object) (a counted object's reference
// dropped as the engine does: + 8, 0xdeadc0de, TCB - 0x48 bit 0: slot + 0x10, else the deferred delete 0x01cd54c0).

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>
#include <immintrin.h>

namespace SpecialTable {

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s32 = std::int32_t;

template <class T>
inline T Rd(u64 a) {
    T v;
    std::memcpy(&v, reinterpret_cast<const void*>(a), sizeof(T));
    return v;
}
template <class T>
inline void Wr(u64 a, T v) {
    std::memcpy(reinterpret_cast<void*>(a), &v, sizeof(T));
}
/// one scalar single operation (vmulss / vaddss: lane 0 of src1 op src2), the hardware's own instruction in the engine's operand order
inline u32 Mul(u32 a, u32 b) {
    return static_cast<u32>(_mm_cvtsi128_si32(_mm_castps_si128(_mm_mul_ss(_mm_castsi128_ps(_mm_cvtsi32_si128(static_cast<int>(a))),
                                                                          _mm_castsi128_ps(_mm_cvtsi32_si128(static_cast<int>(b)))))));
}
inline u32 Add(u32 a, u32 b) {
    return static_cast<u32>(_mm_cvtsi128_si32(_mm_castps_si128(_mm_add_ss(_mm_castsi128_ps(_mm_cvtsi32_si128(static_cast<int>(a))),
                                                                          _mm_castsi128_ps(_mm_cvtsi32_si128(static_cast<int>(b)))))));
}

constexpr u64 App = 0x069a1b40, ObjectTable = 0x0689eed8, SurfaceList = 0x06888928, ClassTable = 0x069ae948, HandleTable = 0x02716230;
constexpr u32 Dead = 0xdeadc0deu;

/// the engine's recursive lock (mutex at m, owner + 8, depth + 0x10)
template <class Env>
inline void RecLock(Env& e, u64 m) {
    const u64 self = e.Self();
    if (Rd<u64>(m + 8) != self) {
        e.MutexLock(m);
        Wr<u64>(m + 8, self);
    }
    Wr<s32>(m + 0x10, Rd<s32>(m + 0x10) + 1);
}
template <class Env>
inline void RecUnlock(Env& e, u64 m) {
    Wr<s32>(m + 0x10, Rd<s32>(m + 0x10) - 1);
    if (Rd<s32>(m + 0x10) == 0) {
        Wr<u64>(m + 8, 0);
        e.MutexUnlock(m);
    }
}

/// 0x01d894e0(list, vector): the list's live surfaces, each with one reference taken, under the class table's lock and the list's (hash buckets + 0x60,
/// count + 0x68, chain + 0x10, the object at node + 8; live: its handle (+ 0xc) has an object whose + 0x16 bit 2 is set, or the thread's TCB - 0x38 bit 0)
template <class Env>
inline void Snapshot(Env& e, u64 list, std::vector<u64>& out) {
    const u64 classes = Rd<u64>(e.G(ClassTable));
    RecLock(e, classes + 0x201028);
    RecLock(e, list + 0x90);
    u32 bucket = 0;
    u64 node = 0;
    for (const u32 n = Rd<u32>(list + 0x68); bucket < n;) {
        node = Rd<u64>(Rd<u64>(list + 0x60) + u64{bucket} * 8);
        ++bucket;
        if (node != 0) {
            break;
        }
    }
    while (node != 0) {
        const u64 cur = node;
        node = Rd<u64>(cur + 0x10);
        if (node == 0) {
            const u32 n = Rd<u32>(list + 0x68);
            while (bucket < n) {
                node = Rd<u64>(Rd<u64>(list + 0x60) + u64{bucket} * 8);
                ++bucket;
                if (node != 0) {
                    break;
                }
            }
        }
        const u64 object = Rd<u64>(cur + 8);
        const u64 handle = Rd<u64>(e.G(HandleTable) + 0x18 + u64{Rd<u32>(object + 0xc)} * 0x20);
        if (handle == 0) {
            continue;
        }
        if ((Rd<u8>(handle + 0x16) & 4) == 0 && (Rd<u8>(e.Tcb() - 0x38) & 1) != 1) {
            continue;
        }
        if (Rd<u32>(object + 8) != Dead) { // (the engine: one reference taken, the push's taken, the temporary's dropped)
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(object + 8)).fetch_add(1);
        }
        out.push_back(object);
    }
    {
        const u64 c = Rd<u64>(e.G(ClassTable)); // (the engine re-reads the global for the unlock)
        RecUnlock(e, c + 0x201028);
    }
    RecUnlock(e, list + 0x90);
}

/// 0x0198c800(entry W, out O = {u64 constants block, u64 texture slots[8]}, material P, mode m) -> flags (3 when W + 0x40, else P + 0x170 or 0; | 1 << 31 when W
/// has no source, W + 0x38, and then nothing else is written)
template <class Env>
inline u32 Body(Env& e, u64 w, u64 o, u64 p, u32 m) {
    u32 flags = 3;
    if (Rd<u64>(w + 0x40) == 0) {
        flags = p != 0 ? Rd<u32>(p + 0x170) : 0;
    }
    const u64 holder = Rd<u64>(Rd<u64>(e.G(App)) + 0x38);
    const u64 data = e.Lookup(Rd<u64>(e.G(ObjectTable)), Rd<u64>(holder + 0x38));
    const u64 dflt = data != 0 ? Rd<u64>(data + 0x48) : 0;
    const auto ready = [](u64 s) {
        const u64 q = Rd<u64>(s + 0x50);
        return static_cast<u32>(q) != 0 && (q >> 32) != 0 && Rd<u32>(s + 0x30) != 0 && Rd<u32>(s + 0x58) != 0;
    };
    const auto view = [](u64 h) -> u64 { return h != 0 ? Rd<u64>(h + 0x48) : 0; };
    const auto slot_at = [&](u32 i) { return Rd<u64>(o + 8) + u64{i} * 8; };
    if (const u64 a = Rd<u64>(w + 0x40); a != 0 && ready(a)) {
        const u64 v3 = view(Rd<u64>(Rd<u64>(a + 0x108) + 0x1e8));
        Wr<u64>(slot_at(3), v3 != 0 ? v3 : dflt);
        const u64 v4 = view(Rd<u64>(Rd<u64>(a + 0x108) + 0x1f0));
        Wr<u64>(slot_at(4), v4 != 0 ? v4 : dflt);
    } else {
        Wr<u64>(slot_at(3), dflt);
        Wr<u64>(slot_at(4), dflt);
    }
    const u64 source = Rd<u64>(w + 0x38);
    if (source == 0) {
        return flags | 0x80000000u;
    }
    const u64 mx = Rd<u64>(source + 0x28); // r15: the source's transform block
    std::array<std::array<u32, 16>, 2> rows{};
    u32 slot = 1, used = 0;
    bool early = false;
    if (const u64 c = Rd<u64>(w + 0x48); c != 0 && ready(c)) {
        const u32 own = Rd<u32>(c + 0xa4);
        const u64 v0 = view(Rd<u64>(Rd<u64>(c + 0x108) + 0x1f0));
        Wr<u64>(slot_at(0), v0 != 0 ? v0 : dflt);
        early = own != 0;
    } else {
        Wr<u64>(slot_at(0), dflt);
    }
    if (!early && mx == 0) {
        early = true;
    }
    if (!early) {
        thread_local std::vector<u64> items;
        items.clear();
        Snapshot(e, Rd<u64>(e.G(SurfaceList)), items);
        const u64 head = Rd<u64>(e.G(SurfaceList));
        const auto M = [&](u32 off) { return Rd<u32>(mx + off); };
        for (const u64 it : items) {
            u64 link = Rd<u64>(it + 0x18);
            bool member = link == head;
            while (!member && link != 0) {
                link = Rd<u64>(link);
                member = link == head;
            }
            if (!member || Rd<u32>(it + 0x50) == 0 || Rd<u32>(it + 0x30) == 0) {
                continue;
            }
            if (used > 1) {
                break;
            }
            const u64 v = view(Rd<u64>(Rd<u64>(it + 0x108) + 0x1f0));
            if (slot <= 7) {
                Wr<u64>(slot_at(slot), v != 0 ? v : dflt);
            }
            std::array<u32, 16>& r = rows[used];
            if (m == 1) {
                r = {Rd<u32>(it + 0x110), Rd<u32>(it + 0x114), Rd<u32>(it + 0x118), Rd<u32>(it + 0x11c), 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
            } else {
                const u32 x0 = Rd<u32>(it + 0xb0), x1 = Rd<u32>(it + 0xb4), x4 = Rd<u32>(it + 0x124), x5 = Rd<u32>(it + 0x128);
                const u32 r9 = M(0x1ac), r10 = M(0x1bc);
                const u32 x2 = Add(x0, M(0x1c0)), x3 = Add(x1, M(0x1c8));
                const u32 y1 = Rd<u32>(it + 0x120);
                const u32 x9 = Mul(x4, M(0x194)), x10 = Mul(x5, M(0x198)), x12 = Mul(x4, M(0x1a4)), x13 = Mul(x5, M(0x1a8)), x7 = Mul(x4, M(0x1b4)),
                          z0 = Mul(x5, M(0x1b8));
                const u32 x8 = Mul(y1, M(0x190)), x11 = Mul(y1, M(0x1a0)), x6 = Mul(y1, M(0x1b0));
                const u32 z1 = Mul(y1, x2), z2 = Mul(x4, M(0x1c4)), z3 = Mul(x5, x3);
                r = {x8, x9, x10, M(0x19c), x11, x12, x13, r9, x6, x7, z0, r10, z1, z2, z3, 0x3f800000u};
            }
            ++slot;
            ++used;
        }
        for (const u64 it : items) {
            if (it != 0) {
                e.Release(it);
            }
        }
    }
    for (; used < 2; ++used) {
        if (slot <= 7) {
            Wr<u64>(slot_at(slot), dflt);
        }
        rows[used] = {};
        ++slot;
    }
    const u64 block = Rd<u64>(o);
    if (m == 1) {
        Wr<u32>(block + 0x0, rows[1][0]);
        Wr<u32>(block + 0x4, rows[1][1]);
        Wr<u32>(block + 0x8, rows[1][2]);
        Wr<u32>(block + 0xc, Rd<u32>(w + 0xa0));
        Wr<u32>(block + 0x10, rows[0][0]);
        Wr<u32>(block + 0x14, rows[0][1]);
        Wr<u32>(block + 0x18, rows[0][2]);
        Wr<u32>(block + 0x1c, Rd<u32>(w + 0xa4));
        return flags;
    }
    const u32 w90 = Rd<u32>(w + 0x90), w50 = Rd<u32>(w + 0x50), w98 = Rd<u32>(w + 0x98), w58 = Rd<u32>(w + 0x58), w78 = Rd<u32>(w + 0x78), w70 = Rd<u32>(w + 0x70);
    const u32 x8 = Mul(w98, Rd<u32>(w + 0x88)), x4 = Mul(w90, w50), x5 = Mul(w58, w98);
    const u32 w60 = Rd<u32>(w + 0x60);
    const u32 x1 = Mul(w90, Rd<u32>(w + 0x80));
    const u32 w68 = Rd<u32>(w + 0x68);
    const std::array<u32, 4> a = {w70, w78, w70, w68}, b = {w50, w58, w60, w78};
    Wr<u32>(block + 0x0, rows[0][0]);
    Wr<u32>(block + 0x4, rows[0][8]);
    Wr<u32>(block + 0x8, rows[0][12]);
    Wr<u32>(block + 0xc, x4);
    Wr<u32>(block + 0x10, rows[0][2]);
    Wr<u32>(block + 0x14, rows[0][10]);
    Wr<u32>(block + 0x18, rows[0][14]);
    Wr<u32>(block + 0x1c, x5);
    Wr<u32>(block + 0x20, rows[1][0]);
    Wr<u32>(block + 0x24, rows[1][8]);
    Wr<u32>(block + 0x28, rows[1][12]);
    Wr<u32>(block + 0x2c, x1);
    Wr<u32>(block + 0x30, rows[1][2]);
    Wr<u32>(block + 0x34, rows[1][10]);
    Wr<u32>(block + 0x38, rows[1][14]);
    Wr<u32>(block + 0x3c, x8);
    for (u32 i = 0; i < 4; ++i) {
        Wr<u32>(block + 0x40 + i * 4, Mul(a[i], b[i])); // (vmulps %xmm2,%xmm0: lane i = xmm0[i] * xmm2[i])
    }
    return flags;
}

} // namespace SpecialTable
