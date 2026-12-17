// SPDX-License-Identifier: GPL-2.0-or-later
// The wetness simulation (Water_SimulateCompute 0x0199bf00) in a cave dataset, without the game: the whole memory at its own addresses, the engine's wet systems walked as GenerateWet does, and
// every job's wetness buffer (one half float a vertex, in the low 16 bits) as the frame found it. wet DATASET [--raw | --forces FILE]
#include <bit>
#include <cmath>
#include <cstdio>
#include <set>
#include "dataset.h"
namespace {
using dataset::u32, dataset::u64, dataset::u8;
template <class T> T R(u64 a) { T v; std::memcpy(&v, reinterpret_cast<const void*>(a), sizeof v); return v; }
constexpr u64 Base = 0x8'0000'0000ull;
constexpr u64 Global(u64 ghidra) { return Base + ghidra - 0x1000000; }
float Half(u32 h) {
    const u32 s = h >> 15 & 1, e = h >> 10 & 31, m = h & 1023;
    const float v = e == 0 ? std::ldexp(static_cast<float>(m), -24) : e == 31 ? INFINITY : std::ldexp(static_cast<float>(m | 1024), static_cast<int>(e) - 25);
    return s != 0 ? -v : v;
}
u64 Hash(const void* p, u64 n) { u64 h = 0xcbf29ce484222325ull; const u8* b = static_cast<const u8*>(p); for (u64 i = 0; i < n; ++i) h = (h ^ b[i]) * 0x100000001b3ull; return h; }
struct Buffer { u64 address{}; u32 stride{}, count{}; };
Buffer Decode(u64 at) { const auto w = R<std::array<u32, 4>>(at); return {w[0] | (u64{w[1] & 0xfffu} << 32), w[1] >> 16 & 0x3fff, w[2]}; }
bool Apart(u64 a_lo, u64 a_hi, u64 lo, u64 hi) { // the engine's box test: true, they do not touch
    for (u32 k = 0; k < 12; k += 4) if (R<float>(a_lo + k) > R<float>(hi + k) || R<float>(a_hi + k) < R<float>(lo + k)) return true;
    return false;
}
} // namespace
int main(int argc, char** argv) {
    dataset::Set set;
    if (const std::string why = set.Open(argv[1]); !why.empty()) return std::printf("FAIL %s\n", why.c_str()), 1;
    const bool raw = argc > 2 && std::string{argv[2]} == "--raw";
    std::FILE* const keep = argc > 3 && std::string{argv[2]} == "--forces" ? std::fopen(argv[3], "wb") : nullptr; // every list as it was: frame, count, 128 records of 64 bytes
    replay::Mapped memory;
    std::vector<replay::Range> places{{0x8'0000'0000ull, 0x8'4000'0000ull}, {0x10'0000'0000ull, 0x20'0000'0000ull}};
    if (const std::string why = memory.Reserve(places); !why.empty()) return std::printf("FAIL %s\n", why.c_str()), 1;
    const auto put = [&](const std::string& runs) { if (const std::string why = memory.Put(set.Runs(runs), set.pieces); !why.empty()) std::printf("FAIL %s\n", why.c_str()), std::exit(1); };
    put(set.about["base"]["runs"]);
    // the same buffer as the device had it, where a frame or one of its passes copied it (the memory of the process may hold nothing of what the GPU wrote)
    const auto device = [&](const dataset::Frame& f, u64 s, const Buffer& b, u32 touch, bool force) {
        for (const auto* list : {&set.frames, &set.passes}) for (const auto& x : *list) if (x.Number() == f.Number()) for (const auto& [k, c] : x.buffers) if (k.first <= b.address && b.address + 2ull * b.count <= k.first + k.second && c.piece.valid()) {
            const auto bytes = set.Bytes(c.piece);
            u32 wet = 0; float most = 0;
            for (u32 i = 0; i < b.count; ++i) { std::uint16_t v; std::memcpy(&v, bytes.data() + (b.address - k.first) + 2ull * i, 2); if (v != 0) ++wet, most = std::max(most, Half(v)); }
            std::printf("DEV %llu %llx %llx %u %u %.5f %u %d %d %016llx %s\n", (unsigned long long)f.Number(), (unsigned long long)s, (unsigned long long)b.address, b.count, wet, most, touch, force, c.on_device, (unsigned long long)Hash(bytes.data() + (b.address - k.first), 2ull * b.count), list == &set.passes ? "pass" : "frame");
        }
    };
    std::map<u64, std::pair<u64, u64>> last; // wetness buffer -> its hash, the memory's number
    u64 W = 0, lacking = 0;
    for (const auto& [order, runs] : set.memory) {
        put(runs);
        const dataset::Frame* f = nullptr;
        for (const auto& x : set.frames) if (dataset::Set::Order(x.line) == order) f = &x;
        if (f == nullptr) continue;
        if (W == 0) { // the wet system: the object whose first word is the class's table
            const u64 vt = Global(0x026dc488);
            for (const replay::Range& r : places) {
                if (r.from == Base) continue;
                for (u64 p = r.from; p < r.from + (u64{6} << 30) && W == 0; p += 4096) if (memory.Holds(p, 4096)) for (u64 q = p; q < p + 4096; q += 8) if (R<u64>(q) == vt && memory.Holds(q, 0x100)) {
                    std::printf("wet system at %llx: systems %u, on %d\n", (unsigned long long)q, R<u32>(q + 0x58), R<int>(q + 0x68));
                    if (R<u32>(q + 0x58) > 0 && R<u32>(q + 0x58) <= 64) { W = q; break; }
                }
            }
            if (W == 0) return std::puts("FAIL no wet system in the memory"), 1;
        }
        static std::set<u64> frames;
        if (frames.empty()) for (u64 p = places[1].from; p < places[1].from + (u64{6} << 30); p += 4096) if (memory.Holds(p, 4096)) for (u64 at = p; at < p + 4096; at += 8) {
            const u64 b = R<u64>(at);
            if (b < places[1].from || b >= places[1].to || (b & 7) != 0 || !memory.Holds(b, 0x90) || R<u32>(b + 0x40) != 1 || R<u32>(b + 0x44) != 0x40 || R<u32>(b + 0x58) != 0x2000) continue;
            const u64 F = at - 0x31ed0;
            if (!memory.Holds(F + 0x31eb0, 0x40)) continue;
            frames.insert(F);
            std::printf("force buffer %llx held at %llx: count %d, cpu copy %llx\n", (unsigned long long)b, (unsigned long long)at, R<int>(b + 0x48), (unsigned long long)R<u64>(b + 0x50));
        }
        for (const u64 F : frames) if (memory.Guarded([&] {
                const u64 b = R<u64>(F + 0x31ed0); const int n = R<int>(b + 0x48); int acts = 0;
                std::printf("FORCES %llu frame object %llx count %d box %.1f %.1f %.1f .. %.1f %.1f %.1f:", (unsigned long long)f->Number(), (unsigned long long)F, n, R<float>(F + 0x31eb0), R<float>(F + 0x31eb4), R<float>(F + 0x31eb8), R<float>(F + 0x31ec0), R<float>(F + 0x31ec4), R<float>(F + 0x31ec8));
                for (int i = 0; i < n && i < 128; ++i) { const u64 e = R<u64>(b + 0x50) + 64ull * i; const u32 fl = R<u32>(e + 60); const bool on = (fl & 0x11) != 0 && (fl & 0x180) != 0; acts += on; std::printf(" [%x%s r %.1f s %.3f at %.1f %.1f %.1f]", fl, on ? " ACTS" : "", R<float>(e + 12), R<float>(e + 56), R<float>(e), R<float>(e + 4), R<float>(e + 8)); }
                std::printf(" acting %d\n", acts);
                if (keep != nullptr && n > 0 && n <= 128 && R<float>(F + 0x31eb0) < -1000.f) { // (a frame object: the box around the camera is set)
                    const u64 head[2] = {f->Number(), static_cast<u64>(n)};
                    std::fwrite(head, 8, 2, keep), std::fwrite(reinterpret_cast<const void*>(R<u64>(b + 0x50)), 1, 128 * 64, keep);
                }
            })) std::printf("FORCES %llx: not in the dataset\n", (unsigned long long)F);
        const u64 F = frames.empty() ? 0 : *frames.begin();
        const auto missing = memory.Guarded([&] {
            const u64 G = R<u64>(Global(0x069a1b40)), water = F != 0 ? R<u64>(F + 0x31ed0) : 0;
            std::vector<u64> bodies; // the water bodies: their boxes
            const u64 ring = W + (R<u32>(W + 0x78) ^ 1) * 0x18ull;
            for (u32 i = 0, n = R<u32>(ring + 0xa8); i < n; ++i) { const u64 o = R<u64>(R<u64>(ring + 0xa0) + 16ull * i), rd = R<u64>(o + 0x38); if (rd != 0 && R<int>(rd + 0x30) != 0) bodies.push_back(o); }
            std::printf("frame %llu: dt %.5f, %u systems, %zu water bodies, %d water forces\n", (unsigned long long)f->Number(), R<float>(G + 0x19c), R<u32>(W + 0x58), bodies.size(), water != 0 ? R<int>(water + 0x48) : -1);
            for (u32 i = 0; i < R<u32>(W + 0x58); ++i) {
                const u64 s = R<u64>(R<u64>(W + 0x50) + 8ull * i);
                if (R<int>(s + 0x30) == 0 || R<int>(s + 0x1d4) == 0) { std::printf("  system %llx resting (%d, %d)\n", (unsigned long long)s, R<int>(s + 0x30), R<int>(s + 0x1d4)); continue; }
                const u64 box = static_cast<u64>(R<int>(s + 0x54) ^ 1) * 0x20, hi = s + 0x220 + box, lo = s + 0x210 + box;
                u32 touch = 0;
                for (const u64 o : bodies) { const u64 B = R<u64>(R<u64>(o + 0x38) + 0x28); touch += B != 0 && (R<u8>(B + 0x24) & 1) != 0 && !Apart(B + 0x170, B + 0x180, lo, hi); }
                const bool force = water != 0 && R<int>(water + 0x48) != 0 && !Apart(F + 0x31eb0, F + 0x31ec0, lo, hi);
                std::printf("  system %llx rate %.5f flags %x bodies %u force %d box %.1f %.1f %.1f .. %.1f %.1f %.1f, %u jobs\n", (unsigned long long)s, R<float>(s + 0x1c8), R<u32>(s + 0x1b8), touch, force, R<float>(lo), R<float>(lo + 4), R<float>(lo + 8), R<float>(hi), R<float>(hi + 4),
                            R<float>(hi + 8), R<u32>(s + 0x1a8));
                for (u32 j = 0; j < R<u32>(s + 0x1a8); ++j) {
                    const u64 e = R<u64>(s + 0x1a0) + 0x20ull * j, o = R<u64>(e), rd = R<u64>(R<u64>(R<u64>(o + 0x60) + 0x60) + 0x38), view = rd != 0 ? R<u64>(rd + 0x30) : 0;
                    const int n = R<int>(e + 0x18);
                    if (view == 0) { std::printf("    job %llx: no view\n", (unsigned long long)o); continue; }
                    if (raw) { for (u32 k = 0; k < 0x100; k += 8) std::printf("%s+%x %016llx", k % 32 ? " " : "\n      ", k, (unsigned long long)R<u64>(view + k)); std::printf("\n    vertices %d\n", n); if (j > 1) return; continue; }
                    const Buffer b = Decode(view + 0x74); // (the descriptor of an unordered access view; a shader resource view has it at + 0x78)
                    if (b.stride != 2 || b.count != static_cast<u32>(n) || !memory.Holds(b.address, 2ull * b.count)) { std::printf("    job %llx: %llx stride %u count %u of %d: not in the dataset\n", (unsigned long long)o, (unsigned long long)b.address, b.stride, b.count, n); ++lacking; device(*f, s, b, touch, force); continue; }
                    const u64 h = Hash(reinterpret_cast<const void*>(b.address), 2ull * b.count);
                    u32 wet = 0; float most = 0, sum = 0;
                    for (u32 k = 0; k < b.count; ++k) if (const float v = Half(R<std::uint16_t>(b.address + 2ull * k)); v != 0) ++wet, most = std::max(most, v), sum += v;
                    const auto it = last.find(b.address);
                    const char* since = it == last.end() ? "first" : it->second.first == h ? "same" : "changed";
                    last[b.address] = {h, order}; device(*f, s, b, touch, force);
                    std::printf("JOB %llu %llx %llx %llx %u %u %.5f %.2f %u %d %u %s\n", (unsigned long long)f->Number(), (unsigned long long)s, (unsigned long long)o, (unsigned long long)b.address, b.count, wet, most, sum, touch, force, R<u32>(s + 0x180), since);
                }
            }
        });
        if (missing) std::printf("  the dataset lacks %llx\n", (unsigned long long)*missing);
        if (raw) break;
    }
    if (keep != nullptr) std::fclose(keep);
    std::printf("jobs whose buffer the dataset lacks: %llu\n", (unsigned long long)lacking);
}
