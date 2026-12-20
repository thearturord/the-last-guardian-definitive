// SPDX-License-Identifier: GPL-2.0-or-later
#include "render_core/m5_publication.h"
#include <cassert>
#include <cstdio>

int main() {
    using namespace render::publication;
    UploadPacket packet;
    for (unsigned n:{65536u,491520u,6400u}) {
        assert(!Eligible(n,n,0,1,false,0,true));
        assert(Eligible(n,n,0,1,false,0,true,true));
        assert(!Eligible(n,n,0,1,false,2,true,true));
        assert(!Eligible(n,n,0,1,true,1,true,true));
        assert(!Eligible(n,n,0,1,false,0,false,true));
        assert(!Eligible(n,n,0,0,false,0,true,true));
    }
    assert(!packet.Add(1,65536,true));
    assert(packet.Add(1,491520,true));
    assert(packet.Bytes()==557056 && packet.Count()==2);
    assert(!packet.Add(2,6400,true));
    assert(!packet.Add(2,448,true));
    assert(packet.Add(2,1920,true));
    assert(packet.Bytes()==8768 && packet.Count()==3);
    for (unsigned i=0;i<5;i++) {
        auto stamp=i+3;
        assert(!packet.Add(stamp,448,true));
        assert(!packet.Add(stamp,i==0?0:i==1?3:i==2?1048576:1920,i<3));
        assert(!packet.Add(stamp,1920,true));
    }
    assert(packet.Add(8,1920,true));
    assert(!packet.Add(0,1920,true));
    std::puts("PASS CPU packet eligibility, mixed sources, bounds, rejection and next packet");
}
