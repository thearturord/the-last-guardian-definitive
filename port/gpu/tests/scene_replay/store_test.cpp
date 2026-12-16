// SPDX-License-Identifier: GPL-2.0-or-later
// The dataset's storage with made-up memory: pieces (dedupe, damage, a cut-off file), the sweep (what changed), traced reads (torn writes), the map back.
#include <atomic>
#include <filesystem>
#include <fstream>
#include <set>
#include <sys/mman.h>
#include <unistd.h>
#include "scene_replay/memory.h"

using namespace replay;
namespace {
int g_checks = 0, g_failed = 0;
#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_failed; std::printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)
std::vector<u8> Noise(std::size_t n, u32 seed) {
    std::vector<u8> v(n);
    u64 x = seed * 0x9e3779b97f4a7c15ull + 1;
    for (auto& b : v) x ^= x << 13, x ^= x >> 7, x ^= x << 17, b = static_cast<u8>(x);
    return v;
}
void Pieces(const std::string& dir) {
    const std::string path = dir + "/a.pieces";
    const auto noise = Noise(70'000, 1), other = Noise(4096, 2);
    const std::vector<u8> flat(1 << 20, 7), nothing;
    Name a, b, c, d;
    {
        PieceWriter w;
        CHECK(w.Open(path) && !w.Open(path));
        a = w.Put(std::span<const u8>{noise}), b = w.Put(std::span<const u8>{flat}), c = w.Put(std::vector<u8>{other}), d = w.Put(std::span<const u8>{nothing});
        CHECK(a == w.Put(std::vector<u8>{noise}) && w.Flush());
        const auto n = w.Now();
        CHECK(n.puts == 5 && n.pieces == 4 && n.piece_bytes == noise.size() + flat.size() + other.size() && n.file_bytes < noise.size() + other.size() + 4096);
        CHECK(w.Close() && !w.Close());
        PieceWriter again;
        CHECK(!again.Open(path)); // (never written over)
    }
    std::set<std::string> names{a.Text(), b.Text(), c.Text(), d.Text()};
    CHECK(names.size() == 4 && Name::Parse(a.Text()) == a && !Name::Parse("xyz"));
    for (std::size_t n = 0; n < 200; ++n) names.insert(NameOf({flat.data(), n}).Text()); // (the length counts)
    CHECK(names.size() == 203); // (the empty one is there already)
    std::string why;
    {
        PieceReader r;
        CHECK(r.Open(path).empty() && r.Pieces() == 4 && !r.Torn() && r.Get(a, why) == noise && r.Get(b, why) == flat && r.Get(c, why) == other && r.Get(d, why) == nothing && r.Bytes(b) == flat.size());
        CHECK(!r.Get(Name{1, 2}, why) && why.find("not in the file") != std::string::npos);
    }
    const auto size = std::filesystem::file_size(path);
    const auto damaged = [&](auto&& edit) {
        const std::string copy = dir + "/b.pieces";
        std::filesystem::copy_file(path, copy, std::filesystem::copy_options::overwrite_existing);
        edit(copy);
        auto r = std::make_unique<PieceReader>();
        CHECK(r->Open(copy).empty());
        return r;
    };
    const auto cut = damaged([&](const std::string& f) { std::filesystem::resize_file(f, size - 3); });
    CHECK(cut->Torn() && cut->Pieces() == 3);
    const auto flipped = damaged([&](const std::string& f) {
        std::fstream s{f, std::ios::in | std::ios::out | std::ios::binary};
        std::string all{std::istreambuf_iterator<char>{s}, {}};
        const auto at = all.find(std::string{reinterpret_cast<const char*>(noise.data()) + 500, 64});
        CHECK(at != std::string::npos);
        s.clear(), s.seekp(static_cast<std::streamoff>(at)), s.put(static_cast<char>(noise[500] ^ 1));
    });
    CHECK(!flipped->Get(a, why) && why.find("not what its name says") != std::string::npos && flipped->Get(b, why) == flat);
    PieceReader none;
    CHECK(!none.Open(dir + "/missing").empty());
}
void Memory(const std::string& dir) {
    constexpr u64 Pages = 64;
    auto* mem = static_cast<u8*>(mmap(reinterpret_cast<void*>(0x1000000000ull), Pages * PageBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0));
    const u64 base = reinterpret_cast<u64>(mem);
    const std::vector<Range> all{{base, base + Pages * PageBytes}};
    const auto fill = [&](u64 page, u32 seed) { const auto n = Noise(PageBytes, seed); std::memcpy(mem + page * PageBytes, n.data(), PageBytes); };
    for (u64 p = 0; p < 40; ++p) fill(p, static_cast<u32>(p + 1));
    PieceWriter w;
    CHECK(w.Open(dir + "/m.pieces"));
    Sweep sweep;
    const auto first = sweep.Take(all, w, 4);
    CHECK(sweep.Last().held == 40 && sweep.Last().changed == 40 && sweep.Last().pages == Pages);
    CHECK(sweep.Take(all, w, 2).empty());
    std::vector<std::vector<u8>> state{{mem, mem + Pages * PageBytes}};
    fill(5, 100), mem[50 * PageBytes + 9] = 1, std::memset(mem + 7 * PageBytes, 0, PageBytes); // (changed, new, turned zero)
    const auto second = sweep.Take(all, w, 4);
    CHECK(second.size() == 3 && sweep.Last().changed == 3);
    state.emplace_back(mem, mem + Pages * PageBytes);
    // what a moment's reader saw, while another thread writes: answers and kept pages agree
    TracedMemory trace;
    struct Pair { u64 a, b; };
    std::atomic<bool> stop{false};
    std::thread writer{[&] { for (u64 i = 1; !stop.load(); ++i) { const Pair p{i, i}; std::memcpy(mem + 3 * PageBytes + 64, &p, 16); } }};
    Pair seen{};
    u64 across = 0;
    trace.Read(base + 3 * PageBytes + 64, &seen, 16), trace.Read(base + 11 * PageBytes - 3, &across, 8);
    for (int i = 0; i < 1000; ++i) {
        Pair more{};
        trace.Read(base + 3 * PageBytes + 64, &more, 16);
        if (std::memcmp(&more, &seen, 16) != 0) { CHECK(false); break; }
    }
    stop = true, writer.join();
    CHECK(trace.Pages() == 3);
    const auto moment = trace.Keep(w);
    CHECK(moment.size() == 3 && trace.Pages() == 0);
    const auto packed = Pack(first);
    CHECK(Unpack(packed) == first && !Unpack({packed.data(), 23}));
    CHECK(w.Close());
    u64 wanted_across = 0;
    std::memcpy(&wanted_across, state[1].data() + 11 * PageBytes - 3, 8);
    CHECK(across == wanted_across);
    munmap(mem, Pages * PageBytes);

    PieceReader r;
    CHECK(r.Open(dir + "/m.pieces").empty());
    Mapped back;
    CHECK(back.Reserve(all).empty());
    const auto same = [&](const std::vector<u8>& want) { // (pages nobody put read as nothing: they were zero)
        for (u64 p = 0; p < Pages; ++p) {
            const u8* is = reinterpret_cast<const u8*>(base + p * PageBytes);
            if (back.Holds(base + p * PageBytes, PageBytes) ? std::memcmp(is, &want[p * PageBytes], PageBytes) != 0 : std::any_of(&want[p * PageBytes], &want[p * PageBytes] + PageBytes, [](u8 b) { return b != 0; })) return false;
        }
        return true;
    };
    CHECK(back.Put(first, r).empty() && same(state[0]) && back.Put(second, r).empty() && same(state[1]));
    CHECK(back.Overlay(moment, r).empty() && std::memcmp(reinterpret_cast<const void*>(base + 3 * PageBytes + 64), &seen, 16) == 0);
    CHECK(!back.Put(second, r).empty());
    back.Lift();
    CHECK(same(state[1]));
    const u64 hole = base + 60 * PageBytes + 5;
    u8 got = 0;
    CHECK(back.Guarded([&] { got = *reinterpret_cast<const volatile u8*>(hole); }) == hole);
    CHECK(!back.Guarded([&] { got = *reinterpret_cast<const volatile u8*>(base + 5 * PageBytes); }) && got == state[1][5 * PageBytes]);
    back.Clear();
    CHECK(back.Guarded([&] { got = *reinterpret_cast<const volatile u8*>(base); }) == base && back.Pages() == 0);
    CHECK(back.Put(first, r).empty() && back.Overlay(std::vector<Run>{{base + 60 * PageBytes, moment[0].name}}, r).empty() && back.Holds(hole, 1));
    back.Lift();
    CHECK(!back.Holds(hole, 1) && back.Guarded([&] { got = *reinterpret_cast<const volatile u8*>(hole); }) == hole);
    Mapped second_map;
    CHECK(!second_map.Reserve(all).empty() && !back.Put(std::vector<Run>{{base + Pages * PageBytes, moment[0].name}}, r).empty());
    CHECK(!ReadableRanges(base, base + Pages * PageBytes).empty());
}
} // namespace
int main() {
    const std::string dir = (std::filesystem::temp_directory_path() / ("replay-test-" + std::to_string(getpid()))).string();
    std::filesystem::create_directory(dir);
    Pieces(dir);
    Memory(dir);
    std::filesystem::remove_all(dir);
    std::printf("%s dataset storage: %d checks, %d failed\n", g_failed == 0 ? "PASS" : "FAIL", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
