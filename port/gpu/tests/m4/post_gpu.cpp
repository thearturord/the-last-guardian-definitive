// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the two captured, image-only R8 kernels on constructed data.
// No game pixel reference. The second stage must see the first stage's bytes.
#include "scene_replay/dispatch.h"
#include "selectors.h"
#include "post_links.h"

using namespace frame_passes;
using Bytes=std::vector<std::uint8_t>;
using json=dataset::json;
static void check(bool v,const char* why){if(!v)throw std::runtime_error(why);}
static Bytes read(std::string path){
    std::ifstream f(path,std::ios::binary);
    check(f.good(),"missing post shader");
    return {std::istreambuf_iterator<char>(f),{}};
}
int main(int argc,char** argv)try {
    check(argc==3,"post_gpu MODULES SCRATCH");
    m4_test::LoadSelectors();
    const std::string dir=argv[1];
    replay::PieceWriter store;
    check(store.Open(argv[2]),"new private pieces");
    auto x=store.Put(read(dir+"/sh3177")).Text(), y=store.Put(read(dir+"/sh3181")).Text();
    constexpr unsigned size=160*90;
    auto zero=store.Put(Bytes(size)).Text();
    check(store.Close(),"piece write");
    dataset::Set set;
    check(set.pieces.Open(argv[2]).empty(),"piece read");
    dataset::Content context;
    context.d.Open(headless::Pick::Gpu,true,headless::Programs::Materials);
    dataset::Again gpu(set,context,0,false);
    const json parts={{0,1,0,0,160,90,1}};
    auto filter=[&](u64 h,const Bytes& input,bool omit=false) {
        const bool horizontal=h==BilateralX;
        const u64 src=horizontal?1:2,dst=3-src;
        const Image extent{160,90,9};
        const std::array views{PostView{extent,src},PostView{extent,dst}};
        const auto plan=m4_test::selectPost(h,{},views);
        check(plan && *plan==Work{{20,12,1},0,2,0,0,2},"unexpected bilateral selector");
        dataset::Dispatch cmd;
        cmd.groups=plan->groups;
        cmd.program=horizontal?"00000000a78f138e":"000000003face583";
        json images=json::array();
        for(unsigned i=0;i<2;++i){
            const auto texture=views[i].texture;
            images.push_back({{"texture",texture},{"view",texture},{"as",1},{"dimensions",1},
                {"format",9},{"view_format",9},{"size",{160,90,1,1}},{"depth",1},{"aspect",1},
                {"channels",{0,0,0,0}},{"written",plan->WritesImage(i)},{"before",zero},
                {"after",zero},{"parts",parts}});
        }
        cmd.whole={{"missing",""},{"subgroup",0},{"push",Bytes(128)},{"push_offsets",{0,0}},
                   {"module",horizontal?x:y},{"images",images},{"samplers",json::array()}};
        auto out=gpu.Run(cmd,{.omit=omit,.textures={{src,input}}});
        if(!out.refused.empty())throw std::runtime_error(out.refused);
        check(out.texels==size && out.left.size()==1,"missing output");
        return out.left.at(dst);
    };
    Bytes input(size);
    for(unsigned i=0;i<size;++i)input[i]=(i*41+(i/160)*73)%251;
    auto first=filter(BilateralX,input);
    m4_test::PostLinks links;
    const PostView mid{{160,90,9},2};
    links.put(BilateralX,mid,first);
    auto bound=first;
    check(links.supply(BilateralY,0,0,mid,parts,bound),"unconnected blur");
    auto last=filter(BilateralY,bound);
    check(first==filter(BilateralX,input) && last==filter(BilateralY,first),"unstable blur");
    check(last!=filter(BilateralY,filter(BilateralX,input,true)) &&
          last!=filter(BilateralY,first,true) && last!=filter(BilateralY,input),"ineffective blur control");
    bound.at(123)^=1;
    bool caught=false;
    try {links.supply(BilateralY,0,0,mid,parts,bound);}
    catch(const std::runtime_error&){caught=true;}
    check(caught && !context.d.validation,"version control or validation");
    std::cout<<"PASS two bilateral GPU stages, 14400 synthetic texels, exact repeats, four controls, 0 game pictures\n";
}catch(const std::exception& e){std::cerr<<e.what()<<"\n";return 1;}
