// SPDX-License-Identifier: GPL-2.0-or-later
#include "render_core/frame_seal.h"
#include "render_core/present_pixels.h"
#include <cassert>
#include <array>
#include <cstdio>

int main() {
    using Seal=render::FrameSeal;
    using Stop=Seal::Stop;
    Seal initial;
    assert(initial.Finish()==Stop::MissingPass);
    assert(initial.Add(0,0,0,false,0,0,false));
    assert(initial.Add(0,1,44,false,0,0,false));
    assert(initial.Add(3,2,44,true,0,0,false));
    assert(initial.Add(3,0,0,true,0,0,false));
    assert(initial.Add(0,0,0,false,1,0,false));
    assert(initial.Add(0,0,0,false,1,0,false));
    assert(initial.Finish()==Stop::MissingPass);
    assert(initial.Add(0,0,0,false,2,0,false));
    assert(initial.Finish()==Stop::Ready && initial.graphics==4 &&
           initial.external==1 && initial.markers==2);
    auto damaged=initial;
    assert(!damaged.Add(3,0,0,false,0,0,false));
    assert(!damaged.Add(3,0,0,true,0,0,false));
    assert(damaged.Finish()==Stop::Engine);
    damaged=initial;
    assert(!damaged.Add(0,0,0,true,0,0,false));
    damaged=initial;
    assert(!damaged.Add(0,1,0,false,0,0,false));
    damaged=initial;
    assert(!damaged.Add(0,0,0,false,0,0,true));
    damaged=initial;
    assert(!damaged.Add(0,0,0,false,0,-1,false));
    damaged=initial;
    assert(damaged.Add(0,0,0,false,0,1,false));
    assert(damaged.Finish()==Stop::Query);
    assert(damaged.Add(0,0,0,false,0,-1,false));
    assert(damaged.Finish()==Stop::Ready);
    assert(damaged.Add(0,0,0,false,2,0,false));
    assert(damaged.Finish()==Stop::MissingPass);
    // Work recorded ahead: counted, in place, and refused as anything but graphics.
    damaged=initial;
    assert(damaged.Add(0,0,0,false,0,0,false,true) && damaged.recorded==1 && damaged.graphics==5);
    assert(damaged.Finish()==Stop::Ready);
    Seal ahead;
    assert(ahead.Add(0,0,0,false,0,0,false,true) && ahead.Add(0,0,0,false,1,0,false,true) &&
           ahead.Add(0,0,0,false,1,0,false,true) && ahead.Add(0,0,0,false,2,0,false,true));
    assert(ahead.Finish()==Stop::Ready && ahead.recorded==4 && ahead.spots==2 && ahead.cameras==1);
    for (int wrong=0;wrong<5;++wrong) {
        damaged=initial;
        const bool taken=wrong==0 ? damaged.Add(3,0,0,true,0,0,false,true)
            : wrong==1 ? damaged.Add(0,1,44,false,0,0,false,true)
            : wrong==2 ? damaged.Add(0,0,0,false,0,1,false,true)
            : wrong==3 ? damaged.Add(0,0,0,true,0,0,false,true)
                       : damaged.Add(0,0,0,false,0,0,true,true);
        assert(!taken && damaged.recorded==0 && damaged.Finish()==(wrong==3 ? Stop::Engine : Stop::Unsupported));
    }
    std::array<std::uint32_t,6> src{4,5,6,7,8,9};
    std::array<std::uint32_t,20> dst{};
    dst.fill(0xff000000u);
    for(unsigned i=0;i<6;++i) dst[6+i%3+5*(i/3)]=src[i];
    auto check=[&]{return render::CheckPresent(src,3,2,dst,5,4);};
    assert(!check().different && check().control==1 && check().visible==6);
    for(auto& d:dst) {
        d^=1;
        assert(check().different==1);
        d^=1;
    }
    assert(render::CheckPresent(dst,5,4,src,3,2).different);
    src={0xc0000000,0xc0000000,0xc0000000,0xc0000000,0xc0000000,0xe0000000};
    dst.fill(0xc0000000);
    dst[13]=0xe0000000;
    auto hdr=render::CheckPresent(src,3,2,dst,5,4,true);
    assert(!hdr.different && hdr.control==1 && hdr.visible==1);
    assert(check().different==14);
    dst[13]^=0x40000000;
    assert(render::CheckPresent(src,3,2,dst,5,4,true).different==1);
    std::puts("PASS whole-list refusal, generation order, query pairing, pixels, controls and borders");
}
