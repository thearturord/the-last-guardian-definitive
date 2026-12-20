// SPDX-License-Identifier: GPL-2.0-or-later
// Reference branch only. Replay the recorded program IDs, bindings and grids,
// without the port's display planner. Use the same frozen S21, history, depth,
// LUTs and constants for two independent executions. One interval of latency.
#include "m4/display_stage/gpu.h"
#include "m4/post_links.h"
#include "published.h"
#include <iostream>

namespace {
using namespace display_gpu;
using dataset::Set;
using Bytes=std::vector<u8>;
constexpr unsigned Area=W*H*4;
constexpr auto General=vk::ImageLayout::eGeneral;
void require(bool v,const std::string& msg) { if (!v) throw std::runtime_error(msg); }

struct Reference {
    const Set& set;
    dataset::Content content;
    vk::DescriptorPool pool{};
    std::array<Target,4> out;
    bool request{};
    const char* layers{};
    explicit Reference(const Set& data):set(data) {
        auto& d=content.d;
        d.Open(headless::Pick::Gpu,true,headless::Programs::Materials,true);
        auto p=d.gpu.getProperties2<vk::PhysicalDeviceProperties2,vk::PhysicalDeviceSubgroupSizeControlProperties>()
            .get<vk::PhysicalDeviceSubgroupSizeControlProperties>();
        request=p.minSubgroupSize<=64 && p.maxSubgroupSize>=64 &&
                (p.requiredSubgroupSizeStages & vk::ShaderStageFlagBits::eCompute);
        require(request || (p.minSubgroupSize==64 && p.maxSubgroupSize==64),"wave size");
        using T=vk::DescriptorType;
        const std::array counts{vk::DescriptorPoolSize{T::eStorageBuffer,32},
            vk::DescriptorPoolSize{T::eSampledImage,32},vk::DescriptorPoolSize{T::eSampler,16}};
        pool=headless::Vk(d.device.createDescriptorPool({.maxSets=4,.poolSizeCount=3,.pPoolSizes=counts.data()}));
        for(unsigned i=0;i<4;i++){
            const u32 fmt=std::array{122u,37u,122u,58u}[i];
            out[i]=MakePicture(d,fmt,i==3?64:fmt,vk::ImageUsageFlagBits::eColorAttachment|vk::ImageUsageFlagBits::eSampled);
        }
    }
    ~Reference(){
        for(auto& o:out) content.d.device.destroyImageView(o.view);
        content.d.device.destroyDescriptorPool(pool);
    }
    Bytes bytes(const json& key) const {return set.Bytes(Set::Of(key));}

    Bytes draw(unsigned n, const json& input, const Bytes& source, Programs& pg, dataset::Again& gpu, bool control){
        auto& d=content.d;
        const auto& ref=input.at("reference");
        const auto& cmd=ref.at("draws").at(n==3?0:n);
        const auto& state=ref.at("states").at(cmd.at("state").get<unsigned>());
        require(cmd.at("submitted")==true && cmd.at("a").at(0)==3 && cmd.at("instances")==1 &&
            cmd.at("depth")==0 && cmd.at("first_vertex")==0 && state.at("color_enabled")==true &&
            state.at("viewport")==json::array({0,H,W,-int(H),0,1}) &&
            state.at("scissor")==json::array({0,0,W,H}),"unhandled draw");
        const unsigned id=cmd.at("program");
        std::string why;
        auto* pipe=pg.Draw(id,out[n].view_format,n==0?3:15,H,why);
        require(pipe!=nullptr,why);
        auto ds=headless::Vk(d.device.allocateDescriptorSets({.descriptorPool=pool,.descriptorSetCount=1,.pSetLayouts=&pipe->desc})).at(0);
        using T=vk::DescriptorType;
        u32 slot=0;
        auto put=[&](T type,const vk::DescriptorBufferInfo* b,const vk::DescriptorImageInfo* i){
            const vk::WriteDescriptorSet w{.dstSet=ds,.dstBinding=slot++,.descriptorCount=1,
                .descriptorType=type,.pImageInfo=i,.pBufferInfo=b};
            d.device.updateDescriptorSets(w,{});
        };
        bool linked=false;
        for(auto part:{"ps","vs"}){
            auto& desc=cmd.at(part);
            auto& spec=pg.Spec(id).at(part);
            for(auto key:{"buffers","images","samplers"})
                require(desc.at(key).size()==spec.at(key).size(),"descriptor counts");
            for(auto& buf:desc.at("buffers")){
                auto v=buf[0]=="none"?content.Blank(256):content.Buffer(set,Set::Of(buf[4]));
                require(bool(v.buffer),"missing constants");
                const vk::DescriptorBufferInfo info{v.buffer,v.offset,v.bytes};
                put(T::eStorageBuffer,&info,nullptr);
            }
            unsigned k=0;
            for(auto& tex:desc.at("images")){
                const auto& all=input.at("device").at("textures");
                auto m=std::find_if(all.begin(),all.end(),[&](const json& x){return x.at("view")==tex[1];});
                require(m!=all.end(),"unknown view");
                json x=*m;
                x["before"]=x.at("piece"); x["written"]=false;
                x["as"]=spec.at("images").at(k++).at(5);
                vk::ImageView view;
                if (n==1 && x.at("format")==122) view=out[0].view;
                else if (n==2 && x.at("format")==37) view=out[1].view;
                else if (x.at("format")==122) {
                    require((n==0 || n>=2) && source.size()==Area &&
                            (control || source==bytes(x.at("piece"))),"wrong interval source");
                    view=gpu.Bind(x,&source).view;
                    linked=true;
                } else view=gpu.Bind(x).view;
                require(bool(view),"missing texture");
                const vk::DescriptorImageInfo info{{},view,General};
                put(T::eSampledImage,nullptr,&info);
            }
            for(auto& s:desc.at("samplers")){
                auto& samplers=ref.at("samplers");
                auto m=std::find_if(samplers.begin(),samplers.end(),[&](const json& x){return x[0]==s;});
                require(m!=samplers.end(),"missing sampler");
                const vk::DescriptorImageInfo info{gpu.SamplerOf((*m)[1])};
                put(T::eSampler,nullptr,&info);
            }
        }
        require(linked==(n!=1),"missing image link");
        render::gpu::HostBuffer read;
        require(read.Make(d.vma,Area,render::gpu::HostBuffer::For::Reading),"readback");
        d.Run([&](vk::CommandBuffer cb){
            d.Everything(cb);
            const vk::RenderingAttachmentInfo target{.imageView=out[n].view,.imageLayout=General,
                .loadOp=vk::AttachmentLoadOp::eClear,.storeOp=vk::AttachmentStoreOp::eStore};
            cb.beginRendering({.renderArea={{0,0},{W,H}},.layerCount=1,.colorAttachmentCount=1,.pColorAttachments=&target});
            const std::array<float,32> push{W/2.f,H/2.f,W/2.f,-H/2.f};
            cb.bindPipeline(vk::PipelineBindPoint::eGraphics,pipe->pipe);
            cb.bindDescriptorSets(vk::PipelineBindPoint::eGraphics,pipe->layout,0,ds,{});
            cb.pushConstants(pipe->layout,Stages,0,sizeof(push),push.data());
            cb.draw(3,1,0,0);
            cb.endRendering();
            d.Everything(cb);
            const vk::BufferImageCopy copy{.imageSubresource={vk::ImageAspectFlagBits::eColor,0,0,1},.imageExtent={W,H,1}};
            cb.copyImageToBuffer(out[n].image,General,read.Handle(),copy);
            d.Everything(cb);
        });
        return {read.As<u8>(),read.As<u8>()+Area};
    }
    void matched(unsigned f,const std::string& tag,const Bytes& data,bool repeat){
        const auto path=std::filesystem::path(layers)/(tag+"-"+std::to_string(f));
        if(repeat){
            Bytes other(data.size());
            std::ifstream in(path,std::ios::binary);
            require(in.read(reinterpret_cast<char*>(other.data()),other.size()) && in.peek()==EOF && other==data,
                    "unstable "+tag);
        }else{
            std::ofstream out(path,std::ios::binary);
            out.write(reinterpret_cast<const char*>(data.data()),data.size());
            out.close();
            require(bool(out),"write failed "+tag);
        }
    }
    Bytes picture(unsigned f, bool control,bool substitute=false,bool repeat=false){
        using namespace frame_passes;
        require(content.d.device.resetDescriptorPool(pool)==vk::Result::eSuccess,"descriptor pool");
        dataset::Again gpu(set,content,64,request);
        Programs programs(set,content);
        require(programs.Wave64(),"draw wave size");
        auto& frames=set.about.at("whole_frames");
        auto& first=frames.at(f).at("late");
        auto& late=frames.at(f+1).at("late");
        require(first.at("n")==f && late.at("n")==f+1,"interval gap");
        auto snap=[&](const json& l,const char* k){return bytes(l.at("snapshots").at(k).at(0).at("piece"));};
        auto seed=snap(first,"after21");
        if(layers){
            std::ifstream file(std::filesystem::path(layers)/std::to_string(f),std::ios::binary);
            Bytes prior(Area);
            require(file.read(reinterpret_cast<char*>(prior.data()),Area) && file.peek()==EOF &&
                    prior==seed,"incomplete or different transparency input");
            seed=std::move(prior);
        }
        require(seed==snap(first,"before23") && seed.size()==Area,"missing scene publication");
        // The ordinary replay above this branch verifies the raw snapshots.
        // On the second path propagate changed pixels through every mip and
        // judge the display encoder independently against these commands.
        if(substitute){
            std::ifstream src(std::filesystem::path(layers)/("matched-"+std::to_string(f)),std::ios::binary);
            require(src.read(reinterpret_cast<char*>(seed.data()),Area) && src.peek()==EOF,"short alternate scene");
        }
        m4_test::PostLinks made,tail;
        Bytes t,blend;
        std::map<u64,unsigned> counts;
        u64 last=0;
        for(auto d:set.whole){
            u64 h=std::stoull(d.program,nullptr,16);
            const bool final=h==Post2;
            if (!PostCount(h) || h==BilateralX || h==BilateralY ||
                d.whole.at("frame")!=(final?f+1:f)) continue;
            require(d.order>last && ++counts[h]<=PostCount(h),"bad dispatch order or count");
            last=d.order;
            if(final) {
                require(t.size()==Area && (substitute || t==snap(late,"before24")),"post 1 handoff");
                if(control) std::fill(t.begin(),t.end(),0);
                auto& input=late.at("inputs").at("after24");
                require(input.at("reference").at("draws").size()==3,"SMAA incomplete");
                for(unsigned n=0;n<3;n++){
                    blend=draw(n,input,t,programs,gpu,control || substitute);
                    if(substitute)matched(f,"aa"+std::to_string(n),blend,repeat);
                }
                if(!substitute && !control)require(blend==snap(late,"after24"),"blend");
            }
            auto& images=d.whole.at("images");
            std::vector<PostView> views;
            for(auto& x:images){
                const auto& s=x.at("size");
                views.push_back({{s.at(0),s.at(1),x.at("format"),x.at("depth")},x.at("texture"),x.at("base_mip"),s.at(2)});
            }
            auto& links=final?tail:made;
            dataset::Change changes;
            for(unsigned k=0;k<images.size();++k) {
                auto& x=images.at(k);
                if(x.at("written").get<bool>())continue;
                auto data=bytes(x.at("before"));
                if((h==Bright && k==1) || (h==DofY && k==0)){
                    require(data==snap(first,"after21"),"wrong source scene");
                    changes.textures[views[k].texture]=seed;
                } else if(final && k==1) {
                    require(substitute || control || data==blend,"post 2 handoff");
                    changes.textures[views[k].texture]=blend;
                } else if(links.supply(h,k,views.back().mip,views[k],x.at("parts"),data,final?&made:nullptr,substitute))
                    changes.textures[views[k].texture]=std::move(data);
            }
            if(final && substitute)matched(f,"bloom",changes.textures.at(views[2].texture),repeat);
            if(h==Bright)m4_test::PostLinks::splitBright(images);
            auto result=gpu.Run(d,changes);
            require(result.refused.empty(),"dispatch refused "+d.program+" "+result.refused);
            if(!substitute && (!control || !final))require(!result.differ && !result.bytes_differ,"dispatch mismatch "+d.program);
            for(unsigned k=0;k<images.size();++k)if(images[k].at("written").get<bool>()){
                const auto& value=result.left.at(images[k].at("texture").get<u64>());
                links.put(h,views[k],value);
                if(substitute && (h==Bright || h==BloomX || h==BloomY || h==BloomAdd))
                    matched(f,m5_test::Mip(h,views[k].mip),value,repeat);
                if(h==Post1 || h==Post2)t=value;
                if(substitute && (h==DofY || h==DofX || h==Post1 || h==Post2))
                    matched(f,h==DofY?"dofy":h==DofX?"dofx":h==Post1?"post1":"post2",value,repeat);
            }
        }
        for(auto h:{Bright,BloomX,BloomY,BloomAdd,DofY,DofX,Post1,Post2})
            require(counts[h]==PostCount(h),"incomplete post group");
        require(!tail.imported && tail.connected && made.connected,"missing bloom");
        require(snap(late,"before26")==snap(late,"hdrRead") && snap(late,"hdrScene")==snap(late,"hdrRead"),
                "unsupported overlay");
        if(!control && !substitute)require(t==snap(late,"hdrRead"),"conversion input");
        auto& input=late.at("inputs").at("hdrAfter");
        require(input.at("reference").at("draws").size()==1,"HDR incomplete");
        auto result=draw(3,input,t,programs,gpu,control || substitute);
        if(substitute)matched(f,"hdr",result,repeat);
        return result;
    }
};
}
int main(int argc,char** argv) try {
    require(argc==2 || argc==3,"usage: picture DATASET [12-FRAME-LAYERS-DIR]");
    Set set;
    require(set.Open(argv[1]).empty(),"open");
    const unsigned intervals=argc==3 ? 12 : 6;
    const unsigned width=set.about.at("frames_a_burst");
    require(width>=2 && set.about.at("bursts").get<unsigned>()*width==intervals &&
            set.about.at("whole_frames").size()==intervals,"wrong interval count");
    unsigned matches=0;
    Reference run{set};
    if(argc==3)run.layers=argv[2];
    for(unsigned f=0;f+1<intervals;f++){
        if((f+1)%width==0)continue;
        auto& id=set.about.at("whole_frames").at(f+1).at("late").at("snapshots").at("hdrAfter").at(0).at("piece");
        auto a=run.picture(f,false);
        require(a==run.bytes(id) && a.size()==Area,"original reference");
        require(a==run.picture(f,false),"repeat");
        if(argc==3 && std::getenv("TLG_M5_MATCHED")){
            const auto carry=run.picture(f,false,true);
            require(carry.size()==Area && run.picture(f,false,true,true)==carry,"changed matched output");
            unsigned delta=0;
            for(unsigned k=0;k<Area;k+=4)delta+=std::memcmp(a.data()+k,carry.data()+k,4)!=0;
            std::cout<<"Matched HDR reference "<<f<<" raw "<<delta<<std::endl;
        }
        auto bad=run.picture(f,true);
        unsigned different=0;
        for(unsigned i=0;i<Area;i+=4)different+=std::memcmp(a.data()+i,bad.data()+i,4)!=0;
        require(different>0,"blind final-image control");
        ++matches;
        std::cout<<"picture "<<f<<" shown in "<<f+1<<" exact twice, control changed "<<different<<" pixels"<<std::endl;
    }
    require(!run.content.d.validation,"validation errors");
    std::cout<<"PASS "<<matches<<" recorded reference pairs from S21 exit to HDR"<<std::endl;
} catch(const std::exception& e){ std::cerr<<"FAIL "<<e.what()<<std::endl;return 1; }
