// SPDX-License-Identifier: GPL-2.0-or-later
#include "../scene_replay/wet_device.h"
int main(int argc,char** argv) {
    if(argc!=6) return 2;
    std::ifstream file(argv[1],std::ios::binary);
    List l{};
    std::vector<List> lists;
    while(file.read(reinterpret_cast<char*>(&l),sizeof l)) {
        if(l.count>128 || lists.size()>512)return 2;
        lists.push_back(l);
    }
    if(lists.empty() || !file.eof() || file.gcount())return 2;
    Gpu g;
    constexpr u32 all=969472;
    auto positions=g.Make(32ull*all), constants=g.Make(4096), records=g.Make(128*64);
    auto wet=g.Make(4ull*all), paint=g.Make(4ull*all), words=g.Make(65536);
    float identity[16]={1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
    std::memcpy(constants.at,identity,64);
    float colour[4]={.25f,.5f,.75f,1};
    std::memcpy(constants.at+64,colour,16);
    std::fill_n(reinterpret_cast<u32*>(words.at),16384,all);
    // A mix of vertices inside and outside the force radius catches a
    // broken active path even if a zero position would pass the test.
    for (u32 i=0;i<65536;i++) {
        const float xyz[]={float(i%17)-8.f, float(i%11)-5.f, float(i%7)-3.f};
        std::memcpy(positions.at+32*i,xyz,sizeof xyz);
    }
    for (u32 i : {0u,16u,256u,318u}) std::memset(positions.at + 32*i, 0, 12);
    unsigned tested=0;
    for(int variant=0;variant<2;++variant) {
        const std::vector<Buffer> b=variant?std::vector{positions,constants,records,paint,wet,words}:std::vector{positions,constants,records,wet,words};
        const Program base{g,argv[2+variant],b}, trial{g,argv[4+variant],b};
        constexpr u32 bytes=4*65536;
        std::vector<u8> ref(2*bytes);
        auto bind=[&](const List& a) {
            std::memcpy(records.at,a.records.data(),8192);
            const auto count=static_cast<u32>(a.count);
            std::memcpy(constants.at+80,&count,4);
        };
        auto run=[&](const List& a,bool control,u32 size=65536) {
            std::fill_n(reinterpret_cast<u32*>(words.at),16384,size);
            bind(a);
            auto clear=[&] {
                std::memset(paint.at,0xab,bytes);
                std::memset(wet.at,0,bytes);
                for(u32 i=0;i<65536;i++)reinterpret_cast<u16*>(wet.at)[i]=control ? 0x3800 : u16(i);
            };
            clear();
            base.Run(g,size);
            if(control) {
                unsigned changed=0;
                for(u32 i=0;i<size;i++)changed+=reinterpret_cast<u16*>(wet.at)[i]!=0x3800 || reinterpret_cast<u32*>(paint.at)[i]!=0xabababab;
                if(!changed || changed==size){std::printf("blind control %d, n=%llu\n",variant,(unsigned long long)a.count);return false;}
            }
            std::memcpy(ref.data(),wet.at,bytes);
            std::memcpy(ref.data()+bytes,paint.at,bytes);
            clear();
            trial.Run(g,size);
            ++tested;
            return !std::memcmp(ref.data(),wet.at,bytes) && !std::memcmp(ref.data()+bytes,paint.at,bytes);
        };
        for(auto& a:lists)if(!run(a,false))return 3;
        List empty{};
        if(!run(empty,false))return 4;
        for(u32 n:{1u,32u,64u,65u,87u,128u}) {
            List a{.count=n};
            if(!run(a,false))return 5;
            auto at=a.records.data()+64*(n-1);
            const u32 flag=variant?0x90:0x81;
            const float one=1, strength=-1, radius=5;
            for(u32 off:{32u,48u})std::memcpy(at+off,&one,4);
            std::memcpy(at+56,&strength,4);std::memcpy(at+60,&flag,4);std::memcpy(at+12,&radius,4);
            // Cover all half encodings on active lists as well as a known response.
            if(!run(a,false) || !run(a,true))return 6;
            // Keep voting at the end of partial groups, even if the lane
            // that reads the acting record has no vertex to write.
            if(n==128) for(u32 size : {17u,257u,319u})
                if(!run(a,true,size) || !run(empty,false,size))return 8;
        }
        std::fill_n(reinterpret_cast<u32*>(words.at),16384,all);
        const u32 vertices=variant?28416u:all;
        for(int active=0;active<=1;++active){
            List a=lists.front();
            if(!a.count)return 7;
            if(active) {
                const u32 flags=0x91;
                std::memcpy(a.records.data()+60,&flags,4);
            }
            bind(a);
            std::memset(wet.at,0,wet.bytes);
            base.Run(g,vertices,8); trial.Run(g,vertices,8);
            for(unsigned i=0;i<12;++i){
                const u32 repeats=variant?64:6;
                double x=(i%2?base:trial).Run(g,vertices,repeats)/repeats;
                double y=(i%2?trial:base).Run(g,vertices,repeats)/repeats;
                if(i%2==0)std::swap(x,y);
                std::printf("pair %d %d %.5f %.5f\n",variant,active,x,y);
            }
        }
    }
    std::printf("PASS %u full buffer comparisons, 18 active controls\n",tested);
}
