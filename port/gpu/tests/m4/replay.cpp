// SPDX-License-Identifier: GPL-2.0-or-later
#include "frame_passes/work.h"
#include "scene_replay/dispatch.h"
#include <iostream>
#include <set>
#include "finish.h"

namespace {
using namespace frame_passes;
using dataset::Dispatch;
struct Stats {
    unsigned submitted{}, matched{}, changed{}, caught{}, dimensions{}, bad{}, reordered{};
};
std::optional<Work> Derive(const Dispatch& d) {
    std::vector<u64> amounts;
    std::vector<Image> shapes;
    for(auto& b:d.bindings) amounts.push_back(b.bytes);
    if(!d.whole.is_null()) for(auto& v:d.whole.at("images")) {
        const auto& s=v.at("size");
        if(s.at(2)!=1 || s.at(3)!=1 || v.at("format")!=v.at("view_format"))return {};
        shapes.push_back({s.at(0),s.at(1),v.at("format"),v.at("depth")});
    }
    return Plan(std::stoull(d.program,nullptr,16),amounts,shapes);
}
bool Conforms(const Dispatch& d,Work p) {
    if(p.groups!=d.groups || p.buffers!=d.bindings.size()) return false;
    for(unsigned i=0;i<p.buffers;++i) if(p.WritesBuffer(i)!=d.bindings[i].written)return false;
    if(d.whole.is_null())return !p.images && !p.samplers;
    if(d.whole.at("samplers").size()!=p.samplers || d.whole.at("images").size()!=p.images)return false;
    for(unsigned i=0;i<p.images;++i)if(p.WritesImage(i)!=d.whole.at("images").at(i).at("written").get<bool>())return false;
    return true;
}
// Group append order varies across workgroups. Count, arguments,
// untouched suffix and the multiset of live indices must all be exact.
// This is a separate verdict. It cannot certify any consuming draw.
bool Permuted(const dataset::Set& set,const Dispatch& d,const dataset::Again::Outcome& out) {
    if(d.program!="00000000a3c4525b" || !out.refused.empty() || out.differ || !out.bytes_differ)return false;
    const auto args=set.Bytes(d.bindings.at(7).piece);
    if(args.size()<24 || args!=out.wrote.at(7))return false;
    auto wanted=set.Bytes(d.bindings.at(8).piece),actual=out.wrote.at(8);
    u32 count{};
    std::memcpy(&count,args.data()+4,4);
    if(actual.size()!=wanted.size() || !count || count>wanted.size()/4)return false;
    auto order=[&](auto& bytes){
        std::vector<u32> ids(count);
        std::memcpy(ids.data(),bytes.data(),count*4);
        std::sort(ids.begin(),ids.end());
        std::memcpy(bytes.data(),ids.data(),count*4);
    };
    order(wanted);order(actual);
    return wanted==actual;
}
}
int main(int argc,char** argv) try {
    if(argc!=3) throw std::runtime_error("expected a dataset and a private output directory");
    const std::string overlay=argv[2];
    replay::PieceWriter extra;
    if(!extra.Open(overlay+"/extra",1))throw std::runtime_error("private piece file");
    std::ofstream changes(overlay+"/lists.jsonl");
    if(!changes)throw std::runtime_error("private list map");
    auto emit=[&](const Dispatch& d,const dataset::Again::Outcome& out){
        // Only a candidate for use in the next frame. The consumer must
        // independently identify its matching recorded device buffer.
        const auto& b=d.bindings.at(8);
        const auto& bytes=out.wrote.at(8);
        const auto name=extra.Put(bytes);
        auto wrong=bytes;
        std::fill(wrong.begin(),wrong.end(),0);
        const auto broken=extra.Put(std::move(wrong));
        changes<<dataset::json::array({d.whole.at("frame"),b.address,b.bytes,b.piece.Text(),name.Text(),broken.Text()})<<'\n';
    };
    dataset::Set set;
    if(auto why=set.Open(argv[1]);!why.empty())throw std::runtime_error(why);
    dataset::Content content;
    content.d.Open(headless::Pick::Gpu,true,headless::Programs::Materials);
    const auto size=content.d.gpu.getProperties2<vk::PhysicalDeviceProperties2,vk::PhysicalDeviceSubgroupSizeControlProperties>().get<vk::PhysicalDeviceSubgroupSizeControlProperties>();
    const bool asks=size.maxSubgroupSize>=64 && (size.requiredSubgroupSizeStages & vk::ShaderStageFlagBits::eCompute);
    const bool always=size.minSubgroupSize==64 && size.maxSubgroupSize==64;
    dataset::Again again(set,content,asks || always ? 64 : 0, asks);
    bool failedFinal=false;
    unsigned finalFrames=0;
    try{
    final_test::Test finish(set,content,again);
    for(auto& frame:set.about.at("whole_frames")){
        if(!frame.at("n").is_number_unsigned())continue;
        finish.Frame(frame.at("late"));
        ++finalFrames;
    }
    std::cout<<"SMAA "<<finalFrames<<" frames, temporal colour exact, history links "<<finish.historyLinks<<", edge RG exact, raw differing B "<<finish.rawEdgeDifferences<<", weights and final colour exact with B=0 and B=1, "<<finalFrames*3<<" omission controls"<<std::endl;
    }catch(const std::exception& e){std::cerr<<e.what()<<std::endl;failedFinal=true;}
    std::map<std::string,Stats> stats;
    using Pair=std::pair<unsigned,std::string>;
    std::map<Pair,unsigned> counts;
    unsigned errors=failedFinal;
    auto check=[&](const Dispatch& d){
        auto& s=stats[d.program];
        ++s.submitted;
        const auto p=Derive(d);
        if(!p || !Conforms(d,*p)){
            if(!s.bad++) std::cerr<<d.program<<" unsupported or wrong shape at "<<d.order<<"\n";
            ++errors;
            return;
        }
        auto spoiled=*p;
        spoiled.groups[0]++;
        if(Conforms(d,spoiled))throw std::runtime_error("bad grid passed");
        spoiled=*p;
        if(p->buffers)spoiled.writeBuffers^=1; else spoiled.writeImages^=1;
        if(Conforms(d,spoiled))throw std::runtime_error("bad access passed");
        // Compare what the graph would be told with the independent
        // access bits from the device. Lists of bindings are not allocation IDs.
        std::vector<render::Key> buffers,images;
        for(unsigned i=0;i<p->buffers;i++)buffers.push_back({1,i,1,render::Kind::Resource});
        for(unsigned i=0;i<p->images;i++)images.push_back({1,p->buffers+i,1,render::Kind::Resource});
        const auto decl=frame_passes::Compute(d.program,*p,buffers,images);
        if(!decl || decl->uses.size()!=p->buffers+p->images)throw std::runtime_error("graph binding count");
        for(unsigned i=0;i<decl->uses.size();i++){
            const auto& use=decl->uses.at(i);
            const bool write=i<p->buffers?d.bindings.at(i).written:d.whole.at("images").at(i-p->buffers).at("written").get<bool>();
            if(use.resource.index!=i || use.stage!=render::Stage::Compute || use.write!=write || use.keeps!=write)
                throw std::runtime_error("incorrect compute declaration");
        }
        ++s.dimensions;
        if(d.whole.is_null())return;
        auto native=d;
        native.groups=p->groups;
        const auto out=again.Run(native);
        if(Permuted(set,d,out)){
            ++s.reordered;
            emit(d,out);
            auto wrong=out;
            wrong.wrote.at(8).at(0)^=1;
            if(Permuted(set,d,wrong))throw std::runtime_error("damaged instance list passed");
            return;
        }
        if(!out.refused.empty() || out.differ || out.bytes_differ || !(out.bytes || out.texels)){
            if(!s.bad++)std::cerr<<d.program<<" failed at "<<d.order<<" "<<out.refused<<" "<<out.first<<"\n";
            ++errors;
            return;
        }
        ++s.matched;
        if(d.program=="00000000a3c4525b")emit(d,out);
        if(out.changed || out.bytes_changed) {
            ++s.changed;
            if(!s.caught){
                const auto omit=again.Run(native,{.omit=true});
                if(!omit.refused.empty() || omit.bytes_differ!=out.bytes_changed || omit.differ!=out.changed)
                    throw std::runtime_error("omission control failed for "+d.program);
                ++s.caught;
            }
        }
    };
    for(auto& d:set.dispatches)check(d);
    for(auto& d:set.whole){
        const auto hash=std::stoull(d.program,nullptr,16);
        switch(hash){ // Existing M3 lighting tests exercise the other six dispatches.
        case 0x9c667237:case 0xd3bcee20:case 0x63375a84:case 0xc7bc26c4:case 0xf3d1253d:case 0x775d0654:continue;
        }
        if(!d.whole.at("frame").is_number_unsigned())throw std::runtime_error("unassigned dispatch");
        auto idx=d.whole.at("frame").get<unsigned>();
        ++counts[{idx,d.program}];
        const auto& late=set.about.at("whole_frames").at(idx).at("late");
        if(hash==0x252f2091){
            auto& in=d.whole.at("images").at(0);
            auto& scene=late.at("snapshots").at("before23").at(0);
            if(in.at("before")!=scene.at("piece"))throw std::runtime_error("post input version changed");
        }
        if(hash==0x572b61b9){
            const auto& blocks=late.at("inputs").at("after20").at("reference").at("draws").at(0).at("ps").at("buffers");
            for(unsigned i=0;i<2;++i)if(blocks.at(i).at(4)!=d.bindings.at(i).piece.Text() ||
                 blocks.at(i).at(3)!=d.bindings.at(i).bytes)throw std::runtime_error("fog/view constants differ from resolve");
        }
        check(d);
    }
    unsigned frames=0;
    std::set<unsigned> numbers;
    auto& intervals=set.about.at("whole_frames");
    std::map<std::string,unsigned> observedTotals;
    for(unsigned idx=0;idx<intervals.size();++idx){
        auto& f=intervals.at(idx);
        if(!f.at("n").is_number_unsigned())continue;
        unsigned n=f.at("n");
        if(!numbers.insert(n).second || !f.at("seen_to_the_end").get<bool>())++errors;
        ++frames;
        auto& observed=f.at("observed");
        for(auto& [key,count]:observed.items())observedTotals[key]+=count.get<unsigned>();
        auto require=[&](const std::string& id,unsigned cap){
            const auto need=std::min(cap,observed.at(id).get<unsigned>());
            if(!need || counts[{idx,id}]!=need || f.at("came_by").at(id)!=need){
                ++errors;
                std::cerr<<"incomplete sample "<<n<<" "<<id<<"\n";
            }
        };
        for(auto id:{"1930bb5e","572b61b9","252f2091"}) require(std::string("00000000")+id,1);
        for(auto id:{"eb218825","a3c4525b"})require(std::string("00000000")+id,8);
        for(auto id:{"cdb2ad36","07d8296d","08d09057","3cc5f11c"})require(std::string("00000000")+id,3);
        if(n==0)for(auto id:{"1171c360","a4f2ed2d","82c47ba4","7a83ef95"})require(std::string("00000000")+id,1);
    }
    const unsigned planned=set.about.at("bursts").get<unsigned>()*set.about.at("frames_a_burst").get<unsigned>();
    if(planned<6 || frames!=planned || !numbers.contains(0) || *numbers.rbegin()!=frames-1 ||
       set.about.at("given_up")!=0 || finalFrames!=frames ||
       set.about.at("dispatches").at("whole_missing_something")!=0 ||
       set.about.at("dispatches").at("whole")!=set.whole.size() ||
       set.about.at("dispatches").at("kept")!=set.whole.size()+set.dispatches.size())++errors;
    for(auto& [key,s]:stats){
        if(!s.submitted || s.bad || s.submitted!=s.dimensions ||
           (key!="00000000b5a91460" && key!="00000000bdcd8c92" && s.matched+s.reordered!=s.submitted))++errors;
        std::cout<<key<<" observed "<<observedTotals[key]<<" plans "<<s.dimensions<<"/"<<s.submitted<<" GPU "<<s.matched<<" permuted "<<s.reordered<<" changed "<<s.changed<<" omission "<<s.caught<<"\n";
    }
    for(auto id:{"00000000b5a91460","00000000bdcd8c92"})if(!stats.contains(id) || stats.at(id).submitted!=observedTotals[id])++errors;
    const unsigned lost=set.about.at("dispatches").at("left_out");
    if(!frames || set.dispatches.empty() || content.d.validation || lost)++errors;
    std::cout<<"capture gaps "<<lost<<"\n";
    std::cout<<"frames "<<frames<<" validation "<<content.d.validation<<" errors "<<errors<<"\n";
    changes.close();
    if(!changes || !extra.Close())throw std::runtime_error("cannot finalize private lists");
    return errors?1:0;
}catch(const std::exception& e){std::cerr<<e.what()<<"\n";return 1;}
