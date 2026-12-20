// SPDX-License-Identifier: GPL-2.0-or-later
#include "render_core/m5_publication.h"
#include <algorithm>
#include <cassert>
#include <cstdio>

int main() {
    using namespace render::publication;
    for (unsigned size: {448u,1920u}) {
        for (auto k:{0u,1u}) {
            assert(Eligible(size,size,0,9,false,k,true));
            assert(!Eligible(size,size+4,0,9,false,k,true));
            assert(!Eligible(size,size,4,9,false,k,true));
            assert(!Eligible(size,size,0,0,false,k,true));
            assert(!Eligible(size,size,0,9,true,k,true));
            assert(!Eligible(size,size,0,9,false,k,false));
        }
        assert(!Eligible(size,size,0,9,false,2,true));
        std::vector<std::uint8_t> source(size,42);
        Frozen first{source};
        const auto initial=first.Tag();
        source.back()=17;
        Frozen second{source};
        assert(first.Tag()==initial && first.bytes.back()==42 && second.Tag()!=initial);
        std::fill(source.begin(),source.end(),0);
        assert(second.bytes.back()==17 && first.bytes.front()==42);
    }
    for (unsigned size:{0u,4u,447u,449u,1924u,16384u,94208u})
        assert(!Eligible(size,size,0,9,false,0,true));
    for (unsigned i=0;i<8;i++) assert(PlainCombine(i&1,i&2,i&4)==(i==0));
    std::puts("PASS CPU snapshots, address reuse, rejected sources and combine conditions");
}
