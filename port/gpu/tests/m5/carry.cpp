// SPDX-License-Identifier: GPL-2.0-or-later
// Independent shader oracle for m4ref1 only. Keep the game's tile lists and
// every sampled input fixed. Replace ONLY the initial read/write target.
#include "scene_replay/dispatch.h"
#include "scene_replay/survivors.h"
#include <array>
#include <cstdio>

namespace {
using namespace dataset;
void require(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s\n", message);
        std::_Exit(1);
    }
}
using Bytes = std::vector<u8>;
void run(const char* root) {
    Set set;
    require(set.Open(root).empty(), "recording");
    const auto& frames = set.about.at("whole_frames");
    require(frames.size()==6 && set.about.at("frames_a_burst")==6, "need one complete six-frame burst");
    Content content;
    content.d.Open(headless::Pick::Gpu,true,headless::Programs::Materials);
    const auto size = content.d.gpu.getProperties2<vk::PhysicalDeviceProperties2,
        vk::PhysicalDeviceSubgroupSizeControlProperties>().get<vk::PhysicalDeviceSubgroupSizeControlProperties>();
    const bool ask = size.maxSubgroupSize>=64 && (size.requiredSubgroupSizeStages & vk::ShaderStageFlagBits::eCompute);
    require(ask || (size.minSubgroupSize==64 && size.maxSubgroupSize==64), "wave size");
    Again gpu(set,content,64,ask);
    const auto bytes=[&](const json& name){
        auto b=set.Bytes(Set::Of(name));
        require(b.size()==320*180*4,"picture size");
        return b;
    };
    constexpr std::array names{"00000000c7bc26c4","00000000f3d1253d","00000000775d0654"};
    unsigned total=0, changed=0;
    for (unsigned f=1; f<6; ++f) {
        require(frames[f].at("n")==f && frames[f-1].at("n")==f-1,"frame gap");
        const auto& snaps=frames[f-1].at("late").at("snapshots");
        const auto snap=[&](const char* key){return bytes(snaps.at(key).at(0).at("piece"));};
        std::vector<const Dispatch*> stages;
        for (const auto& d : set.whole) {
            if (d.whole.at("frame")!=f || std::find(names.begin(),names.end(),d.program)==names.end()) continue;
            require(stages.size()<3 && d.program==names[stages.size()],"lighting order");
            stages.push_back(&d);
        }
        require(stages.size()==3,"missing lighting");
        const auto& first=stages.front()->whole.at("images");
        const auto& colour=first.at(5);
        require(first.at(0).at("format")==NormalsFormat && colour.at("written")==true && colour.at("format")==122,"formats");
        const auto normals=bytes(first.at(0).at("before"));
        const u64 target=colour.at("texture");
        auto render=[&](Bytes seed, bool compare) {
            for (const auto* d : stages) {
                Change change;
                if (!seed.empty()) change.textures[target]=std::move(seed);
                auto result=gpu.Run(*d,change);
                require(result.refused.empty() && result.left.contains(target),"missing output");
                if (compare) require(!result.differ,"reference stage bytes");
                seed=std::move(result.left.at(target));
            }
            return seed;
        };
        // A/A first. Only the first dispatch may read captured prior colour.
        const auto a=render({},true);
        require(render({},true)==a,"repeat");
        const auto history=snap("after21");
        require(history==snap("before23") && history==bytes(colour.at("before")),"handoff");
        require(render(history,true)==a,"previous transparency");
        const auto older=snap("after20"), damaged=render(older,false);
        unsigned sensitive=0, wrong=0;
        for (size_t i=0; i<a.size(); i+=4) {
            const bool inherited=normals[i+3]>>6;
            const auto& expected=inherited ? older : a;
            require(std::memcmp(&damaged[i],&expected[i],4)==0,"older colour reached wrong pixel");
            sensitive+=inherited;
            wrong+=std::memcmp(&damaged[i],&a[i],4)!=0;
        }
        require(wrong>0,"control missed");
        std::printf("frame %u inherited %u pre-transparency differences %u\n",f,sensitive,wrong);
        total+=sensitive;
        changed+=wrong;
    }
    require(!content.d.validation,"Vulkan validation");
    std::printf("PASS 5 adjacent pairs, 5 repeats, 5 controls, %u inherited pixels, %u different with older colour\n",total,changed);
    std::fflush(stdout);
    std::_Exit(0);
}
}
int main(int argc,char** argv) {
    require(argc==2,"supply m4ref1");
    run(argv[1]);
}
