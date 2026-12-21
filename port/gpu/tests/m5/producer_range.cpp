// SPDX-License-Identifier: GPL-2.0-or-later
// g++ -std=c++20 -O2 -Inative tests/m5/producer_range.cpp -o /tmp/producer-range
// /tmp/producer-range
// env -u TLG_VKB_PRODUCER_RANGE /tmp/producer-range 2
// for m in 0 1 2; do TLG_VKB_PRODUCER_RANGE="$m" /tmp/producer-range "$m" || exit 1; done
// TLG_VKB_PRODUCER_RANGE= /tmp/producer-range 0
// TLG_VKB_PRODUCER_RANGE=20 /tmp/producer-range 0
#include "render_core/producer_range.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

using namespace producer_range;
static unsigned checks;
static void check(bool result, int line) {
    ++checks;
    if (!result) {
        std::fprintf(stderr, "failed at line %d\n", line);
        std::exit(1);
    }
}
#define REQUIRE(expr) check((expr), __LINE__)
constexpr U base = 0x10000000;
constexpr Map known{base, Capacity, base, 54, 0x1c4594d, 37 * Stride, Stride, 8, true};

int main(int argc, char** argv) {
    // A generation per Map can certify no additional page in the
    // producer's prefix: every one intersects this write. Even identical
    // calls may have one changed byte on any of those pages.
    for (U records=1;records<Capacity/Stride;++records) {
        const U written=records*Stride;
        const U scanned=(written+Page-1)/Page*Page;
        REQUIRE(scanned<=Capacity && scanned-Page<written && scanned>=written);
    }
    {
        Tracker active;
        Map m=known;
        m.length=Capacity-Stride;
        std::vector<unsigned char> data(Capacity);
        for(U offset=0;offset<m.length;offset+=Page) {
            const auto s=active.select(active.begin(m),base,m.id,Capacity,true,Mode::Use);
            const U byte=std::min(offset+Page,m.length)-1;
            data[byte]^=1;
            REQUIRE(s.bytes(Capacity)>byte && data[byte]!=0);
            active.finish(s,false);
        }
    }
    Tracker t;
    auto next = [&](Map m, Mode md = Mode::Use, bool baseline = true) {
        const auto s = t.select(t.begin(m), m.base, m.id, m.bytes, baseline, md);
        t.finish(s, false);
        return s;
    };
    // The setting is cached per process. Exercise each mode in a fresh run.
    if (argc == 2) {
        const auto expected = argv[1];
        REQUIRE(std::strlen(expected) == 1 && *expected >= '0' && *expected <= '2');
        REQUIRE(mode() == static_cast<Mode>(*expected - '0'));
        REQUIRE(!next(known, mode()).reduced);
        const auto scan = next(known, mode());
        REQUIRE(scan.reduced == (*expected != '0'));
        REQUIRE(scan.audit == (*expected == '1'));
        REQUIRE(scan.bytes(Capacity) == (*expected == '2' ? Page * 2 : Capacity));
        return 0;
    }
    REQUIRE(argc == 1);
    REQUIRE(!next(known).reduced);
    REQUIRE(next(known).bytes(Capacity) == Page * 2);
    REQUIRE(next(known, Mode::Check).bytes(Capacity) == Capacity);
    REQUIRE(!next(known, Mode::Off).reduced);
    REQUIRE(!next(known, Mode::Use, false).reduced);
    for (int i = 0; i < 10; ++i) {
        auto wrong = known;
        switch (i) {
        case 0: wrong.caller++; break;
        case 1: wrong.stride--; break;
        case 2: wrong.id = 0; break;
        case 3: wrong.pointer++; break;
        case 4: wrong.length = 0; break;
        case 5: wrong.length = Capacity + Stride; break;
        case 6: wrong.length--; break;
        case 7: wrong.bytes--; break;
        case 8: wrong.bind |= 0x80; break;
        case 9: wrong.discard = false; break;
        }
        REQUIRE(!t.begin(wrong));
        REQUIRE(!next(known).reduced);
    }
    t.invalidate(base - Page, Page);
    t.invalidate(base + Capacity, 1);
    REQUIRE(next(known).reduced);
    t.invalidate(base - 2, 3);
    REQUIRE(!next(known).reduced);
    t.invalidate(base + Capacity - 1, 4);
    REQUIRE(!next(known).reduced);
    auto reused = known;
    reused.id++;
    REQUIRE(!next(reused).reduced);
    REQUIRE(!next(known).reduced);
    auto stale = t.begin(known);
    auto later = t.begin(known);
    REQUIRE(!t.select(stale, base, known.id, Capacity, true, Mode::Use).reduced);
    REQUIRE(!t.select(later, base, known.id, Capacity, true, Mode::Use).reduced);
    REQUIRE(!next(known).reduced);
    REQUIRE(!t.select(t.begin(known), base, reused.id, Capacity, true, Mode::Use).reduced);
    REQUIRE(!next(known).reduced);
    const auto pending = t.select(t.begin(known), base, known.id, Capacity, true, Mode::Use);
    t.invalidate(base + Page, Page);
    t.finish(pending,false);
    REQUIRE(!next(known).reduced);
    // Compare the entire resulting device image to an independent full-copy
    // oracle while growing, shrinking, rewriting and occasionally aliasing.
    std::vector<unsigned char> live(Capacity), sent(Capacity);
    std::mt19937 gen(731);
    unsigned audits = 0, reduced = 0;
    for (unsigned i = 0; i < 320; ++i) {
        auto m = known;
        m.length = (1 + gen() % 63999) * Stride;
        auto ticket = t.begin(m);
        if (i%5) {
            live[m.length-1] ^= 0x40;
            live[gen()%m.length] ^= 1;
        }
        if (i%71 == 0) {
            t.invalidate(base + Capacity - 1, 1);
            live.back() ^= 8;
        }
        const auto s = t.select(ticket, base, m.id, Capacity, true, Mode::Use);
        reduced += s.reduced;
        audits += s.audit;
        REQUIRE(s.bytes(Capacity) >= m.length);
        REQUIRE(s.bytes(Capacity) <= Capacity);
        std::copy_n(live.data(), s.bytes(Capacity), sent.data());
        REQUIRE(live == sent);
        t.finish(s, false);
    }
    REQUIRE(reduced > 300 && audits >= 4);
    // A changed but undeclared page must fail the audit, remain in the
    // complete scan, and disarm the optimization for the rest of the run.
    const Scan s = t.select(t.begin(known),base,known.id,Capacity,true,Mode::Check);
    REQUIRE(s.audit && s.bytes(Capacity)==Capacity);
    sent.back() ^= 1;
    bool missed = false;
    for (U a=0; a<s.bytes(Capacity); a+=Page) {
        if (std::memcmp(&live[a],&sent[a],Page)!=0) {
            missed |= s.outside(a);
            std::memcpy(&sent[a],&live[a],Page);
        }
    }
    REQUIRE(missed && sent == live);
    t.finish(s,missed);
    REQUIRE(!t.begin(known));
    std::printf("PASS %u checks, %u differential updates, %u periodic audits\n", checks, reduced, audits);
}
