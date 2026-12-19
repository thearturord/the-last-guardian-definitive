// SPDX-License-Identifier: GPL-2.0-or-later
#include "frame_passes/work.h"
#include "frame_passes/particles.h"
#include "particle_trial.h"
#include "post_links.h"
#include <iomanip>
#include <sstream>
#include "scene_replay/dispatch.h"
#include <iostream>
#include <set>
#include "finish.h"
#include "sphere.h"
#include "facing.h"
#include "facing_v1.h"
#include "facing_shared.h"

namespace {
using namespace frame_passes;
using dataset::Dispatch;
using u8=std::uint8_t;
struct Stats {
    unsigned submitted{}, matched{}, changed{}, caught{}, dimensions{}, bad{}, reordered{};
};
std::optional<Work> Derive(const dataset::Set& set,const Dispatch& d,std::vector<PostView>& post) {
    std::vector<u64> amounts;
    std::vector<Image> shapes;
    const auto hash=std::stoull(d.program,nullptr,16);
    for(auto& b:d.bindings) amounts.push_back(b.bytes);
    if(!d.whole.is_null()) for(auto& v:d.whole.at("images")) {
        const auto& s=v.at("size");
        if(s.at(3)!=1 || v.at("format")!=v.at("view_format"))return {};
        shapes.push_back({s.at(0),s.at(1),v.at("format"),v.at("depth")});
        if(PostCount(hash)){
            if(v.at("base_layer")!=0 || d.whole.at("indirect"))return {};
            post.push_back({shapes.back(),v.at("texture"),v.at("base_mip"),s.at(2)});
        }else if(s.at(2)!=1)return {};
    }
    if(PostCount(hash))return m4_test::selectPost(hash,amounts,post);
    const bool own=d.program=="00000000a3c4525b" && !d.whole.is_null() && d.whole.contains("reference_module");
    const auto program=own ? frame_passes::OwnFacing : std::stoull(d.program,nullptr,16);
    ParticleBatch batch;
    if(IsParticle(program)) {
        if(d.bindings.empty() || d.bindings[0].written || d.whole.is_null() || d.whole.at("indirect"))return {};
        const auto constants=set.Bytes(d.bindings[0].piece);
        if(constants.size()!=amounts[0])return {};
        batch=ParticleBatch::Read(constants);
    }
    return m4_test::selectWork(program,amounts,shapes,batch);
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
u32 Camera(const dataset::Set& set,const Dispatch& d) {
    const auto select=set.Bytes(d.bindings.at(0).piece);
    u32 camera{};
    std::memcpy(&camera,select.data()+8,4);
    if(camera>8)throw std::runtime_error("unexpected culling camera");
    return camera;
}
// The same arguments, the same visible instances whatever their order, the same bytes behind them.
// `ascending`: and the second list holds them in the order of the input.
bool SameMembers(std::vector<u8> wantedArgs,std::vector<u8> wanted,const std::vector<u8>& args,std::vector<u8> actual,u32 camera,bool ascending=false) {
    if(args.size()<24*camera+24 || args!=wantedArgs)return false;
    u32 count{};
    std::memcpy(&count,args.data()+24*camera+4,4);
    if(actual.size()!=wanted.size() || count>wanted.size()/4)return false;
    auto order=[&](auto& bytes,bool check){
        std::vector<u32> ids(count);
        if(count)std::memcpy(ids.data(),bytes.data(),count*4);
        if(check && std::adjacent_find(ids.begin(),ids.end(),std::greater_equal<u32>{})!=ids.end())return false;
        std::sort(ids.begin(),ids.end());
        if(count)std::memcpy(bytes.data(),ids.data(),count*4);
        return true;
    };
    order(wanted,false);
    return order(actual,ascending) && wanted==actual;
}
bool Permuted(const dataset::Set& set,const Dispatch& d,const dataset::Again::Outcome& out) {
    if(d.program!="00000000a3c4525b" || !out.refused.empty() || out.differ || !out.bytes_differ)return false;
    u32 count{};
    const auto args=set.Bytes(d.bindings.at(7).piece);
    std::memcpy(&count,args.data()+24*Camera(set,d)+4,4);
    return count && SameMembers(args,set.Bytes(d.bindings.at(8).piece),out.wrote.at(7),out.wrote.at(8),Camera(set,d));
}
}
int main(int argc,char** argv) try {
    if(argc!=3) throw std::runtime_error("expected a dataset and a private output directory");
    m4_test::LoadSelectors();
    const std::string overlay=argv[2];
    replay::PieceWriter extra;
    if(!extra.Open(overlay+"/extra",1))throw std::runtime_error("private piece file");
    std::ofstream changes(overlay+"/lists.jsonl");
    if(!changes)throw std::runtime_error("private list map");
    dataset::Set set;
    auto emit=[&](const Dispatch& d,const dataset::Again::Outcome& out,const std::vector<u8>* ordered=nullptr){
        // Only a candidate for use in the next frame. The consumer must
        // independently identify its matching recorded device buffer.
        const bool simple=d.program=="00000000eb218825";
        if(simple){
            const auto select=set.Bytes(d.bindings.at(0).piece);
            u32 view{};
            std::memcpy(&view,select.data()+8,4);
            if(view!=0)return; // other cameras do not feed the main G-buffer
        }
        const unsigned slot=simple ? 4 : 8;
        const auto& b=d.bindings.at(slot);
        const auto& bytes=out.wrote.at(slot);
        const auto name=extra.Put(bytes);
        auto wrong=bytes;
        std::fill(wrong.begin(),wrong.end(),0);
        const auto broken=extra.Put(std::move(wrong));
        // For a facing list also the same members backwards (every texel that depends on the order changes) and in our own order.
        std::string backwards,own;
        if(!simple){
            if(!ordered)throw std::runtime_error("a facing list without our own");
            auto turned=set.Bytes(b.piece);
            u32 count{};
            std::memcpy(&count,set.Bytes(d.bindings.at(7).piece).data()+24*Camera(set,d)+4,4);
            if(count>turned.size()/4)throw std::runtime_error("facing count");
            std::vector<u32> ids(count);
            if(count)std::memcpy(ids.data(),turned.data(),count*4);
            std::reverse(ids.begin(),ids.end());
            if(count)std::memcpy(turned.data(),ids.data(),count*4);
            backwards=extra.Put(std::move(turned)).Text();
            own=extra.Put(*ordered).Text();
        }
        changes<<dataset::json::array({d.whole.at("frame"),b.address,b.bytes,b.piece.Text(),name.Text(),broken.Text(),simple ? "sphere" : "facing",backwards,own})<<'\n';
    };
    if(auto why=set.Open(argv[1]);!why.empty())throw std::runtime_error(why);
    dataset::Content content;
    content.d.Open(headless::Pick::Gpu,true,headless::Programs::Materials);
    const auto size=content.d.gpu.getProperties2<vk::PhysicalDeviceProperties2,vk::PhysicalDeviceSubgroupSizeControlProperties>().get<vk::PhysicalDeviceSubgroupSizeControlProperties>();
    const bool asks=size.maxSubgroupSize>=64 && (size.requiredSubgroupSizeStages & vk::ShaderStageFlagBits::eCompute);
    const bool always=size.minSubgroupSize==64 && size.maxSubgroupSize==64;
    dataset::Again again(set,content,asks || always ? 64 : 0, asks);
    dataset::Again sphere(set,content,asks || always ? 64 : 0, asks,"00000000eb218825",M4_SPHERE);
    dataset::Again facing(set,content,asks || always ? 64 : 0, asks,"00000000a3c4525b",M4_FACING);
    // The same program built with its other path alone (run.sh, ONLY_SHARED): the one for a device where a subgroup
    // does not hold the whole group, which shares a sum and waits at every step.
    dataset::Again facingShared(set,content,asks || always ? 64 : 0, asks,"00000000a3c4525b",M4_FACING_SHARED);
    if(sizeof(M4_FACING_SHARED)==sizeof(M4_FACING) && !std::memcmp(M4_FACING_SHARED,M4_FACING,sizeof(M4_FACING)))
        throw std::runtime_error("the two builds of the facing cull are one program");
    unsigned sphereChecks=0,liveSphere=0,facingChecks=0,liveFacing=0,facingOrdered=0,facingCut=0,facingOwnLimits=0,facingNarrowChecks=0,liveFacingFirst=0;
    // Our facing cull on what the game's program read: the same arguments and members as the game left, in the order
    // of the input, the same twice. `reference`: the game's program on these inputs (a live recording of ours has it).
    auto own_facing=[&](const Dispatch& d,const dataset::Again::Outcome* reference){
        auto one=d;
        one.groups={1,1,1};
        const u32 camera=Camera(set,d);
        auto mine=facing.Run(one);
        const auto again_mine=facing.Run(one);
        const auto wantArgs=reference ? reference->wrote.at(7) : set.Bytes(d.bindings.at(7).piece);
        const auto wantList=reference ? reference->wrote.at(8) : set.Bytes(d.bindings.at(8).piece);
        if(!mine.refused.empty() || !mine.bytes || mine.wrote!=again_mine.wrote ||
           !SameMembers(wantArgs,wantList,mine.wrote.at(7),mine.wrote.at(8),camera,true))
            throw std::runtime_error("native facing discrepancy "+std::to_string(d.order)+" "+mine.refused+" "+mine.first);
        {
            const auto other=facingShared.Run(one);
            if(!other.refused.empty() || other.wrote!=mine.wrote)
                throw std::runtime_error("the two paths of the native facing cull differ at "+std::to_string(d.order)+" "+other.refused);
            ++facingNarrowChecks;
        }
        auto damaged=mine.wrote.at(8);
        damaged.at(0)^=1;
        u32 count{};
        std::memcpy(&count,mine.wrote.at(7).data()+24*camera+4,4);
        if(count && SameMembers(wantArgs,wantList,mine.wrote.at(7),damaged,camera))throw std::runtime_error("damaged facing list passed");
        facingOrdered+=mine.wrote.at(8)!=wantList;
        if(facingChecks%8<2){ // (two lists of every frame)
            // Both tests, each to both ends, against the game's program on the same changed input: the planes
            // moved (everything inside, nothing inside) and the view's direction turned round.
            auto ref=d;
            if(d.whole.contains("reference_module"))ref.whole["module"]=d.whole.at("reference_module"),ref.groups={64,1,1};
            const auto planes=set.Bytes(d.bindings.at(2).piece);
            const auto view=set.Bytes(d.bindings.at(1).piece);
            std::vector<dataset::Change> trials;
            for(float distance : {-100000.0f,100000.0f}){
                auto moved=planes;
                for(unsigned i=0;i<6;++i)std::memcpy(moved.data()+16+96*camera+16*i+12,&distance,4);
                trials.push_back({.buffers={{2,moved}}});
            }
            auto turned=view;
            for(unsigned word : {2u,6u,10u,14u})turned.at(4*word+3)^=0x80;
            trials.push_back({.buffers={{1,turned}}});
            // In the cave every limit lets every direction through. Stricter limits make the facing sum decide:
            // a half space, the other half, and a narrow cone.
            auto limits=set.Bytes(d.bindings.at(4).piece);
            float loosest=-2.0f;
            for(std::size_t at=0;at+4<=limits.size() && at/16<=d.bindings.at(8).bytes/4;at+=16){
                float limit;
                std::memcpy(&limit,limits.data()+at,4);
                loosest=std::max(loosest,limit);
            }
            std::cout<<"facing limits at "<<d.order<<": the largest is "<<loosest<<"\n";
            for(float limit : {0.0f,-0.75f}){
                for(std::size_t at=0;at+4<=limits.size();at+=16)std::memcpy(limits.data()+at,&limit,4);
                trials.push_back({.buffers={{4,limits}}});
                trials.push_back({.buffers={{1,turned},{4,limits}}});
            }
            std::vector<u32> counts;
            for(const auto& change : trials){
                auto trial=facing.Run(one,change);
                auto want=again.Run(ref,change);
                if(!trial.refused.empty() || !want.refused.empty() ||
                   !SameMembers(want.wrote.at(7),want.wrote.at(8),trial.wrote.at(7),trial.wrote.at(8),camera,true))
                    throw std::runtime_error("facing control failed");
                std::memcpy(&count,trial.wrote.at(7).data()+24*camera+4,4);
                counts.push_back(count);
            }
            u32 kept{},base{}; // (a list can go on from a count another dispatch left)
            std::memcpy(&kept,mine.wrote.at(7).data()+24*camera+4,4);
            std::memcpy(&base,set.Bytes(dataset::Set::Of(d.whole.at("written_before").at(7))).data()+24*camera+4,4);
            if(base>kept)throw std::runtime_error("facing count went down");
            kept-=base;
            for(auto& c : counts){
                if(c<base)throw std::runtime_error("facing control count went down");
                c-=base;
            }
            // No plane: only the facing test is left. A control that changes nothing shows nothing.
            if(counts.at(0)<kept || (counts.at(0)==kept && counts.at(1)==kept && counts.at(2)==kept))
                throw std::runtime_error("facing control counts");
            // The two half spaces together hold what the planes hold, less those exactly across; the cone holds fewer.
            std::cout<<"facing controls at "<<d.order<<": "<<kept<<" kept after "<<base<<"; no planes "<<counts.at(0)<<", planes that hold nothing "<<counts.at(1)<<", view turned round "<<counts.at(2)
                     <<"; limit 0: "<<counts.at(3)<<" and turned "<<counts.at(4)<<"; limit -0.75: "<<counts.at(5)<<" and turned "<<counts.at(6)<<std::endl;
            // (the game's own limits can be stricter than a half space for some instances: no rule ties `kept` to the trials)
            if(counts.at(5)>counts.at(3) || counts.at(6)>counts.at(4) || counts.at(3)>counts.at(0) || counts.at(4)>counts.at(0))
                throw std::runtime_error("facing limit controls");
            facingCut+=counts.at(3)!=kept && counts.at(4)!=kept && counts.at(5)!=counts.at(3);
            facingOwnLimits+=counts.at(2)!=kept;
        }
        ++facingChecks;
        return mine;
    };
    bool failedFinal=false;
    unsigned finalFrames=0;
    try{
    final_test::Test finish(set,content,again);
    for(auto& frame:set.about.at("whole_frames")){
        if(!frame.at("n").is_number_unsigned())continue;
        finish.Frame(frame.at("late"));
        ++finalFrames;
    }
    if(finish.hdrTrials)std::cout<<"HDR conversion trials "<<finish.hdrTrials<<" repeats and controls passed, game pictures compared "<<finish.hdrMatched<<"\n";
    for(auto& [step,n]:finish.colourChanges)
        std::cout<<"Late colour to "<<step<<" from preceding snapshot: "<<n<<" changed texels (observed only)\n";
    if((set.about.value("effects_capture",false) && finish.hdrMatched!=finalFrames) ||
       (std::getenv("M4_HDR_TRIAL") && finish.hdrTrials!=finalFrames))failedFinal=true;
    std::cout<<"SMAA "<<finalFrames<<" frames, temporal colour exact, history links "<<finish.historyLinks<<", edge RG exact, raw differing B "<<finish.rawEdgeDifferences<<", weights and final colour exact with B=0 and B=1, "<<finalFrames*3<<" omission controls"<<std::endl;
    }catch(const std::exception& e){std::cerr<<e.what()<<std::endl;failedFinal=true;}
    std::map<std::string,Stats> stats;
    using Pair=std::pair<unsigned,std::string>;
    std::map<Pair,unsigned> counts;
    unsigned errors=failedFinal;
    unsigned particleCount=0,largeParticles=0,ownedParticles=0,publishedParticles=0;
    const bool requireParticles=std::getenv("M4_REQUIRE_PARTICLES")!=nullptr;
    const bool trialParticles=std::getenv("M4_PARTICLE_TRIAL")!=nullptr;
    std::set<u64> triedParticles;
    const bool effects=set.about.value("effects_capture",false);
    const bool capturedPost=set.about.value("post_capture",false);
    if(!capturedPost && std::getenv("M4_REQUIRE_POST"))throw std::runtime_error("post capture required");
    std::map<unsigned,m4_test::PostLinks> history;
    unsigned postConnected=0,postImported=0,occlusionWhole=0;
    auto check=[&](const Dispatch& d){
        auto& s=stats[d.program];
        ++s.submitted;
        std::vector<PostView> post;
        const auto p=Derive(set,d,post);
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
        for(unsigned i=0;i<post.size();++i)for(unsigned j=0;j<i;++j)
            if(post[i].texture==post[j].texture)images[i]=images[j];
        const auto decl=post.empty()?frame_passes::Compute(d.program,*p,buffers,images):
            DeclarePost(d.program,*p,buffers,images,post);
        if(!decl || decl->uses.size()!=p->buffers+p->images)throw std::runtime_error("graph binding count");
        for(unsigned i=0;i<decl->uses.size();i++){
            const auto& use=decl->uses.at(i);
            const bool write=i<p->buffers?d.bindings.at(i).written:d.whole.at("images").at(i-p->buffers).at("written").get<bool>();
            if(use.resource!=(i<p->buffers?buffers[i]:images[i-p->buffers]) || use.stage!=render::Stage::Compute || use.write!=write || use.keeps!=write)
                throw std::runtime_error("incorrect compute declaration");
        }
        ++s.dimensions;
        if(d.whole.is_null())return;
        auto native=d;
        native.groups=p->groups;
        dataset::Change change{};
        const auto hash=std::stoull(d.program,nullptr,16);
        if(!post.empty()){
            if(!capturedPost)throw std::runtime_error("unexpected post dispatch");
            const unsigned window=d.whole.at("frame").get<unsigned>();
            auto& links=history[window];
            // Post 2 finishes the picture of the interval before (post_links.h); a burst's first interval has none.
            const auto* earlier=window%set.about.at("frames_a_burst").get<unsigned>() && history.contains(window-1)?&history.at(window-1):nullptr;
            auto& list=native.whole.at("images");
            for(unsigned i=0;i<post.size();++i)if(!p->WritesImage(i)){
                const auto& v=list.at(i);
                auto data=set.Bytes(dataset::Set::Of(v.at("before")));
                if(links.supply(hash,i,post.back().mip,post[i],v.at("parts"),data,earlier))
                    change.textures.emplace(post[i].texture,std::move(data));
            }
            if(hash==Bright)m4_test::PostLinks::splitBright(list);
        }
        if(IsParticle(hash)){
            std::vector<u64> sizes;
            u32 mask=0;
            for(unsigned i=0;i<d.bindings.size();++i) {
                sizes.push_back(d.bindings[i].bytes);
                if(d.bindings[i].written)mask|=1u<<i;
            }
            const auto gpu=set.Bytes(d.bindings.at(0).piece);
            auto input=gpu;
            if(effects) {
                input=set.Bytes(dataset::Set::Of(d.whole.at("particle_publication")));
                const auto source=set.Bytes(dataset::Set::Of(d.whole.at("particle_source")));
                if(input!=source)throw std::runtime_error("published particle constants differ from the original GPU range");
                if(input!=gpu)throw std::runtime_error("published particle constants differ from binding 0");
                ++publishedParticles;
                ownedParticles+=d.whole.at("particle_owned").get<bool>();
            }
            auto command=Particles(hash,sizes,input,mask);
            std::fill(input.begin(),input.end(),0xff); // overwrite the producer's version
            if(!d.async || !command || command->work!=*p || command->work.groups!=d.groups ||
               !std::ranges::equal(command->constants,gpu))
                throw std::runtime_error("particle command version, layout or grid");
            native.groups=command->work.groups;
            change.buffers.emplace(0,std::vector<u8>(command->constants.begin(),command->constants.end()));
            ++particleCount;
            largeParticles+=d.groups[0]>1;
            if(trialParticles && triedParticles.insert(hash).second)
                m4_test::ParticleTrial(set,again,d,hash,sizes,mask);
        }
        const auto out=again.Run(native,change);
        if(d.program=="00000000eb218825"){
            if(d.whole.at("push_offsets").at(0)!=16)throw std::runtime_error("sphere push offset");
            auto mine=sphere.Run(native);
            if(!mine.refused.empty() || !mine.bytes || mine.bytes_differ || mine.wrote!=out.wrote)
                throw std::runtime_error("native sphere discrepancy "+std::to_string(d.order)+" "+mine.refused+" "+mine.first);
            if(d.whole.contains("reference_module")){
                const auto code=set.Bytes(dataset::Set::Of(native.whole.at("module")));
                if(code.size()!=sizeof(M4_SPHERE) || std::memcmp(code.data(),M4_SPHERE,sizeof(M4_SPHERE)))
                    throw std::runtime_error("live sphere module differs from tested program");
                auto original=native;
                original.whole["module"]=d.whole.at("reference_module");
                if(original.whole["module"]==native.whole["module"])throw std::runtime_error("identical sphere modules");
                auto ref=again.Run(original);
                if(!ref.refused.empty() || !ref.bytes || ref.bytes_differ || ref.wrote!=out.wrote)
                    throw std::runtime_error("live sphere differs from game shader: "+ref.first);
                ++liveSphere;
            }
            if(!sphereChecks){
                // Exercise both extremes of visibility using the same inputs.
                auto ref=native;
                if(d.whole.contains("reference_module"))ref.whole["module"]=d.whole.at("reference_module");
                std::vector<std::uint8_t> planes(d.bindings.at(1).bytes);
                const auto meta=set.Bytes(d.bindings.at(0).piece);
                u32 camera{};
                std::memcpy(&camera,meta.data()+8,4);
                if(camera>8)throw std::runtime_error("unexpected culling camera");
                for(float distance : {-100000.0f,100000.0f}){
                    for(unsigned i=0;i<6;++i)std::memcpy(planes.data()+16+96*camera+16*i+12,&distance,4);
                    dataset::Change moved{.buffers={{1,planes}}};
                    auto trial=sphere.Run(native,moved);
                    auto want=again.Run(ref,moved);
                    if(!trial.refused.empty() || !want.refused.empty() || !trial.bytes_differ || trial.wrote!=want.wrote)
                        throw std::runtime_error("sphere camera control failed");
                    u32 count{};
                    std::memcpy(&count,trial.wrote.at(3).data()+4+24*camera,4);
                    if(count!=(distance<0 ? d.bindings.at(4).bytes/4 : 0))throw std::runtime_error("sphere camera count");
                }
            }
            emit(d,mine);
            ++sphereChecks;
        }
        if(d.program=="00000000a3c4525b" && d.whole.contains("reference_module")){
            // A live recording of our own program: the module that ran is the tested one, its result is exactly
            // what the replay of it leaves, and the game's program on the same inputs keeps the same members.
            const auto code=set.Bytes(dataset::Set::Of(d.whole.at("module")));
            const bool current=code.size()==sizeof(M4_FACING) && !std::memcmp(code.data(),M4_FACING,sizeof(M4_FACING));
            const bool first=code.size()==sizeof(M4_FACING_V1) && !std::memcmp(code.data(),M4_FACING_V1,sizeof(M4_FACING_V1));
            if(!current && !first)
                throw std::runtime_error("live facing module is neither the tested program nor its first version");
            liveFacingFirst+=first;
            if(!out.refused.empty() || out.bytes_differ || !out.bytes)
                throw std::runtime_error("live facing result is not what its program leaves: "+out.first);
            auto original=d;
            original.whole["module"]=d.whole.at("reference_module");
            original.groups={64,1,1};
            if(original.whole["module"]==d.whole["module"])throw std::runtime_error("identical facing modules");
            const auto ref=again.Run(original);
            if(!ref.refused.empty() || !ref.bytes)throw std::runtime_error("the game's facing program did not run: "+ref.refused);
            const auto mine=own_facing(d,&ref);
            if(mine.wrote!=out.wrote)throw std::runtime_error("our facing list is not the recorded one");
            ++liveFacing;
            ++s.matched;
            emit(d,ref,&mine.wrote.at(8)); // (the consumer test also draws with the game's program's own list)
            return;
        }
        if(d.program=="00000000a3c4525b"){
            const auto mine=own_facing(d,nullptr);
            if(Permuted(set,d,out)){
                ++s.reordered;
                emit(d,out,&mine.wrote.at(8));
                auto wrong=out;
                wrong.wrote.at(8).at(0)^=1;
                if(Permuted(set,d,wrong))throw std::runtime_error("damaged instance list passed");
                return;
            }
            if(!out.refused.empty() || out.differ || out.bytes_differ || !out.bytes){
                if(!s.bad++)std::cerr<<d.program<<" failed at "<<d.order<<" "<<out.refused<<" "<<out.first<<"\n";
                ++errors;
                return;
            }
            ++s.matched;
            emit(d,out,&mine.wrote.at(8));
            return;
        }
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
        if(!post.empty()){
            auto& links=history.at(d.whole.at("frame").get<unsigned>());
            for(unsigned i=0;i<post.size();++i)if(p->WritesImage(i))
                links.put(hash,post[i],out.left.at(native.whole.at("images").at(i).at("texture").get<u64>()));
        }
        ++s.matched;
        // The occlusion stage declares these four outputs as written whole (frame_passes/occlusion.h): the tile list, the
        // capsule target and both blur targets. Started from other contents, each must come out byte for byte the same.
        if(hash==0xb3400085 || hash==0x1930bb5e || hash==BilateralX || hash==BilateralY){
            auto fresh=change;
            fresh.blank_targets=true;fresh.scrub_written=true;
            const auto again2=again.Run(native,fresh);
            if(!again2.refused.empty() || again2.wrote!=out.wrote || again2.left!=out.left)
                throw std::runtime_error("an occlusion output keeps what was in it before: "+d.program+" "+again2.refused);
            ++occlusionWhole;
        }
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
    // The occlusion's tile cull and the occlusion of one frame (recordings since m4ao1 hold the cull).
    std::map<unsigned,const Dispatch*> tileCulls,occlusions;
    for(auto& d:set.dispatches)check(d);
    for(auto& d:set.whole){
        const auto hash=std::stoull(d.program,nullptr,16);
        switch(hash){ // Existing M3 lighting tests exercise the other six dispatches.
        case 0x9c667237:case 0xd3bcee20:case 0x63375a84:case 0xc7bc26c4:case 0xf3d1253d:case 0x775d0654:continue;
        }
        if(!d.whole.at("frame").is_number_unsigned())throw std::runtime_error("unassigned dispatch");
        auto idx=d.whole.at("frame").get<unsigned>();
        ++counts[{idx,d.program}];
        if(hash==0xb3400085)tileCulls[idx]=&d;
        if(hash==0x1930bb5e)occlusions[idx]=&d;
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
    // What the cull left is what the occlusion read: the list byte for byte, with the same constants and depth, and nothing of the
    // recording between them. (The cull itself ran again from its recorded inputs in check() above, like every whole dispatch.)
    const bool withTileCull=!tileCulls.empty() || std::getenv("M4_REQUIRE_AO");
    unsigned occlusionChains=0;
    for(auto& [idx,cull]:tileCulls){
        if(!occlusions.contains(idx))throw std::runtime_error("tile cull without its occlusion");
        const auto& ao=*occlusions.at(idx);
        if(!cull->bindings.at(1).written || cull->order>=ao.order ||
           cull->bindings.at(1).piece.Text()!=ao.bindings.at(0).piece.Text() || cull->bindings.at(1).bytes!=ao.bindings.at(0).bytes ||
           cull->bindings.at(0).piece.Text()!=ao.bindings.at(1).piece.Text() ||
           cull->whole.at("images").at(1).at("before")!=ao.whole.at("images").at(1).at("before") ||
           cull->whole.at("images").at(0).at("texture")!=ao.whole.at("images").at(0).at("texture") ||
           cull->whole.at("images").at(0).at("before")!=ao.whole.at("images").at(0).at("before"))
            throw std::runtime_error("the occlusion did not read what its tile cull left, frame "+std::to_string(idx));
        ++occlusionChains;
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
        if(std::getenv("M4_REQUIRE_LIVE") && !f.at("late").at("inputs").at("after24").at("reference").value("planned_smaa",false))
            throw std::runtime_error("SMAA was on fallback");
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
        if(capturedPost){
            for(auto h:PostPrograms){
                std::ostringstream key;
                key<<std::hex<<std::setw(16)<<std::setfill('0')<<h;
                require(key.str(),PostCount(h));
                if(observed.at(key.str())!=PostCount(h))throw std::runtime_error("post dispatch count");
            }
            const auto& links=history.at(idx);
            const bool first=idx%set.about.at("frames_a_burst").get<unsigned>()==0;
            if(links.connected+links.imported!=18 || links.imported!=(first?1u:0u))throw std::runtime_error("missing post links");
            postConnected+=links.connected;postImported+=links.imported;
        }
        if(withTileCull)require("00000000b3400085",1);
        for(auto id:{"eb218825","a3c4525b"})require(std::string("00000000")+id,8);
        for(auto id:{"cdb2ad36","07d8296d","08d09057","3cc5f11c"})require(std::string("00000000")+id,3);
        if(n==0)for(auto id:{"1171c360","a4f2ed2d","82c47ba4","7a83ef95"})require(std::string("00000000")+id,1);
        if(effects && n && n<=ParticlePrograms.size()) {
            std::ostringstream key;
            key<<std::hex<<std::setw(16)<<std::setfill('0')<<ParticlePrograms[n-1];
            const auto id=key.str();
            if(counts[{idx,id}]!=f.at("came_by").value(id,0u) || counts[{idx,id}]>1)++errors;
        }
    }
    std::cout<<"Particle commands "<<particleCount<<" larger "<<largeParticles<<" captured CPU publications "<<publishedParticles<<" recorded with private constants "<<ownedParticles<<"\n";
    if(trialParticles && triedParticles.size()!=ParticlePrograms.size())
        throw std::runtime_error("missing particle trial program");
    if((effects && (!largeParticles || publishedParticles!=particleCount)) ||
       (requireParticles && (!effects || ownedParticles!=particleCount)))++errors;
    std::cout<<"Native sphere visibility: "<<sphereChecks<<" full argument and list comparisons\n";
    std::cout<<"Live native sphere dispatches compared to original shader: "<<liveSphere<<"\n";
    std::cout<<"Native facing visibility: "<<facingChecks<<" argument and member comparisons, "<<facingOrdered<<" in another order than the game's, each in the order of the input\n";
    std::cout<<"Native facing, the path for smaller subgroups built alone: "<<facingNarrowChecks<<" results equal to the ballot path byte for byte"<<(size.maxSubgroupSize>=64 ? "" : " (no subgroup of 64 here: both builds ran the shared path)")<<"; recorded dispatches that ran the first version: "<<liveFacingFirst<<"\n";
    std::cout<<"Live native facing dispatches compared to original shader: "<<liveFacing<<"\n";
    if(!sphereChecks || (std::getenv("M4_REQUIRE_LIVE") && liveSphere!=sphereChecks))++errors;
    std::cout<<"Occlusion tile cull: "<<occlusionChains<<" frames in which its list is the occlusion's input byte for byte, with the same constants, depth and target\n";
    if(withTileCull && occlusionChains!=frames)++errors;
    if(withTileCull){
        if(occlusionWhole<2*frames)++errors;
        std::cout<<"Occlusion outputs written whole: "<<occlusionWhole<<" (tile list, capsule target"<<(capturedPost?", both blur targets":"")
                 <<"; each started from other contents, each the same byte for byte)\n";
    }
    std::cout<<"Facing controls in which stricter limits decided: "<<facingCut<<"; lists whose own limits turn instances away: "<<facingOwnLimits<<"\n";
    if(!facingChecks || facingCut<4 || (std::getenv("M4_REQUIRE_FACING") && liveFacing!=facingChecks) || facingNarrowChecks!=facingChecks)++errors;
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
    // Skinning is sampled from the burst's first shadow view to its last, and counted from the first frame mark to the
    // end of the last interval: the poses of frame k+1 are dispatched during interval k. The two counts agree when every
    // sample before the first frame mark really came before it. Two dispatches of each program a frame are asynchronous
    // and may come just after the mark (m4ref1: 2 + 2 did): they are then both sampled and counted. So the count may
    // exceed the samples by at most the asynchronous samples ahead of the first whole dispatch, never the other way.
    const u64 firstWhole=set.whole.empty()?~u64{0}:std::ranges::min(set.whole,{},&Dispatch::order).order;
    unsigned lateSkinning=0;
    for(auto id:{"00000000b5a91460","00000000bdcd8c92"}){
        const unsigned early=std::ranges::count_if(set.dispatches,[&](const Dispatch& d){return d.program==id && d.async && d.order<firstWhole;});
        if(!stats.contains(id) || observedTotals[id]<stats.at(id).submitted || observedTotals[id]-stats.at(id).submitted>early)++errors;
        else lateSkinning+=observedTotals[id]-stats.at(id).submitted;
    }
    if(lateSkinning)std::cout<<"Skinning: "<<lateSkinning<<" asynchronous dispatches sampled ahead of the first interval were also counted inside it\n";
    const unsigned lost=set.about.at("dispatches").at("left_out");
    if(!frames || set.dispatches.empty() || content.d.validation || lost)++errors;
    if(capturedPost)std::cout<<"Post links: "<<postConnected<<" inputs are the bytes an earlier program of this replay left ("<<frames<<" intervals of 18), "
        <<postImported<<" imported (Post 2's bloom in the first interval of a burst: its producer ran before the recording)\n";
    std::cout<<"capture gaps "<<lost<<"\n";
    std::cout<<"frames "<<frames<<" validation "<<content.d.validation<<" errors "<<errors<<"\n";
    changes.close();
    if(!changes || !extra.Close())throw std::runtime_error("cannot finalize private lists");
    return errors?1:0;
}catch(const std::exception& e){std::cerr<<e.what()<<"\n";return 1;}
