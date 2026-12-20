// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "frame_passes/declare.h"
#include "frame_passes/temporal.h"
#include "frame_passes/hdr.h"
#include "sweep.h"
#include "selectors.h"
#include "render_gpu/plan_barriers.h"
#include "scene_replay/dispatch.h"
#include <iostream>

namespace final_test {
using namespace dataset;
using render::gpu::HostBuffer;
using headless::Vk;
using frame_passes::Surface;
constexpr unsigned W=320,H=180,Bytes=4*W*H;
constexpr auto stages=vk::ShaderStageFlagBits::eVertex|vk::ShaderStageFlagBits::eFragment;
constexpr auto colour=vk::ImageAspectFlagBits::eColor;
constexpr auto general=vk::ImageLayout::eGeneral;
constexpr vk::ImageSubresourceRange all{colour,0,1,0,1};
void need(bool pass,const std::string& reason){if(!pass)throw std::runtime_error(reason);}
struct Pipeline {
    vk::Pipeline pipe;
    vk::PipelineLayout layout;
    vk::DescriptorSetLayout desc;
};
struct Target {vk::Image image;vk::ImageView view;};
// The camera frame and sampled images have already been uploaded by the
// fixture. The three private output images are separate allocations.
// Only the two external boundaries use a full replay barrier.
std::array<render::gpu::BarrierBatch,4> Schedule(const frame_passes::Finish& plan,
        const std::array<Target,3>& targets,u64 frame) {
    using namespace render;
    auto key=[](u32 slot){return Key{1,slot,1,Kind::Resource};};
    const frame_passes::AaKeys keys{{key(0),key(1),key(2),key(3),key(4),key(5)},key(6),key(7),key(8)};
    ResourceTable table({1,frame+1,1});
    for(u32 i=0;i<9;i++){
        const bool output=i>=3 && i<=5;
        const u32 width=i==1?160:i==2?64:W,height=i==1?560:i==2?16:H;
        const u32 format=i==1?16:i==2?9:i==4?37:122;
        const u32 size=i==6?32:i==7?144:i==8?256:width*height*(i==1?2:i==2?1:4);
        auto lease=std::make_shared<Backing>(Backing{i+1,0,size,1});
        table.Set({key(i),1,1,lease,output?Readiness::Pending:Readiness::Ready,
                   output?i-2:0,i<6,Provenance::Fixture,output?Owner::Scratch:Owner::Borrowed,
                   i<6?width:0,i<6?height:0,i<6?format:0,1,1});
    }
    const auto aa=frame_passes::Declare(plan,keys);
    std::vector<PassDecl> passes(aa.begin(),aa.end());
    passes.push_back({"private colour readback",{{key(3),Stage::Copy},{key(4),Stage::Copy},{key(5),Stage::Copy}}});
    const auto result=PlanFrame(passes,table);
    if(auto why=std::get_if<Refusal>(&result))throw std::runtime_error(why->detail);
    for(u32 i=0;i<3;i++){
        auto broken=passes;
        broken[i].uses.pop_back();
        need(!ok(PlanFrame(broken,table)),"missing post writer was accepted");
    }
    std::array<gpu::BarrierBatch,4> batches;
    const auto& steps=std::get<FramePlan>(result).steps;
    need(steps.size()==4,"wrong number of AA graph steps");
    for(unsigned i=0;i<4;i++){
        auto& step=steps.at(i);
        need(step.lane==Lane::Graphics && step.pass==i && (i==0 || !step.before.empty()),"missing AA dependency");
        for(auto& barrier:step.before)batches[i].Add(barrier,[&](Key k){
            return gpu::Home{.image=targets.at(k.index-3).image,.aspect=colour};
        });
    }
    return batches;
}
class Test {
    const Set& set;
    Content& c;
    Again& io;
    json library;
    std::map<std::pair<std::string,std::string>,std::vector<std::string>> modules;
    std::map<unsigned,Pipeline> pipelines;
    std::array<Target,3> outputs;
    Target display{};
    std::map<u64,float> publishedWhite;
    vk::DescriptorPool pool;
    HostBuffer result,constants;
    bool request{};
    Pipeline Program(unsigned id,const frame_passes::FullScreen& step,bool temporal=false) {
        const auto& p=library.at(id);
        const auto format=step.target==Surface::Display?64:step.target==Surface::Weights?37:122;
        const auto channel=json::array({format,15,false,0,0,0,0,0,0});
        const u32 n=temporal?2:1;
        need(p.at("colors")== (temporal?json::array({channel,channel}):json::array({channel})) &&
             p.at("topology")==6 && p.at("samples")==1 && p.at("depth_format")== (temporal?130:0) &&
             p.at("attributes").empty() && p.at("logic_op")==false,"unsupported AA pipeline");
        need(std::stoull(p.at("vs").at("hash").get<std::string>(),nullptr,16)==step.vertex &&
             std::stoull(p.at("ps").at("hash").get<std::string>(),nullptr,16)==step.fragment,"AA shader identity");
        if(pipelines.contains(id))return pipelines.at(id);
        auto dev=c.d.device;
        std::vector<vk::DescriptorSetLayoutBinding> bindings;
        std::array<vk::PipelineShaderStageCreateInfo,2> shaders;
        const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo wide{.requiredSubgroupSize=64};
        for(u32 i=0;i<2;++i){
            const auto& desc=p.at(i?"vs":"ps");
            auto flag=i?vk::ShaderStageFlagBits::eVertex:vk::ShaderStageFlagBits::eFragment;
            const auto& mod=modules.at({i?"vertex":"pixel",desc.at("hash")}).at(desc.at("module"));
            // spirv-dis of this exact module ends with stores to frag_color0[0]
            // and [1] only. Do not apply that fact to another compiled variant.
            if(!i && step.target==Surface::Edges) need(mod=="130e40b546f8e7981bce304d1c2a4ead","unreviewed edge shader");
            auto bytes=set.Bytes(Set::Of(mod));
            need(!bytes.empty() && bytes.size()%4==0 && desc.at("first_binding")==bindings.size(),"shader module");
            auto shader=Vk(dev.createShaderModule({.codeSize=bytes.size(),.pCode=reinterpret_cast<const u32*>(bytes.data())}));
            shaders[i]=vk::PipelineShaderStageCreateInfo{.pNext=request?&wide:nullptr,.stage=flag,.module=shader,.pName="main"};
            const auto add=[&](const char* name,vk::DescriptorType type){
                for(size_t n=0;n<desc.at(name).size();++n)bindings.emplace_back(vk::DescriptorSetLayoutBinding{u32(bindings.size()),type,1,flag});
            };
            add("buffers",vk::DescriptorType::eStorageBuffer);
            add("images",vk::DescriptorType::eSampledImage);
            add("samplers",vk::DescriptorType::eSampler);
        }
        auto& out=pipelines[id];
        out.desc=Vk(dev.createDescriptorSetLayout({.bindingCount=u32(bindings.size()),.pBindings=bindings.data()}));
        const vk::PushConstantRange push{.stageFlags=stages,.size=128};
        out.layout=Vk(dev.createPipelineLayout({.setLayoutCount=1,.pSetLayouts=&out.desc,.pushConstantRangeCount=1,.pPushConstantRanges=&push}));
        const auto fmt=vk::Format(format);
        const std::array formats{fmt,fmt};
        const vk::PipelineRenderingCreateInfo info{.colorAttachmentCount=n,.pColorAttachmentFormats=formats.data()};
        const vk::PipelineColorBlendAttachmentState rgba{.colorWriteMask=vk::ColorComponentFlags(step.target==Surface::Edges?3:15)};
        const std::array channels{rgba,rgba};
        const vk::PipelineColorBlendStateCreateInfo blend{.attachmentCount=n,.pAttachments=channels.data()};
        const vk::PipelineVertexInputStateCreateInfo vertex{};
        const vk::PipelineInputAssemblyStateCreateInfo assembly{.topology=vk::PrimitiveTopology::eTriangleList};
        const vk::Viewport viewport{0,H,W,-float(H),0,1};
        const vk::Rect2D rect{{0,0},{W,H}};
        const vk::PipelineViewportStateCreateInfo vp{.viewportCount=1,.pViewports=&viewport,.scissorCount=1,.pScissors=&rect};
        const vk::PipelineRasterizationStateCreateInfo raster{.depthClampEnable=true,.frontFace=vk::FrontFace::eClockwise,.lineWidth=1};
        const vk::PipelineMultisampleStateCreateInfo ms{.rasterizationSamples=vk::SampleCountFlagBits::e1};
        out.pipe=Vk(dev.createGraphicsPipeline({}, {.pNext=&info,.stageCount=2,.pStages=shaders.data(),.pVertexInputState=&vertex,.pInputAssemblyState=&assembly,
            .pViewportState=&vp,.pRasterizationState=&raster,.pMultisampleState=&ms,.pColorBlendState=&blend,.layout=out.layout}));
        for(auto& shader:shaders)dev.destroyShaderModule(shader.module);
        return out;
    }
public:
    Test(const Set& s,Content& content,Again& replay):set(s),c(content),io(replay) {
        library=json::parse(set.Bytes(Set::Of(set.about.at("library").at("piece"))));
        auto programs=json::parse(set.Bytes(Set::Of(set.about.at("programs").at("piece"))));
        for(auto& m:programs)modules[{m.at(0),m.at(1)}].push_back(m.at(2));
        auto& d=c.d;
        auto p=d.gpu.getProperties2<vk::PhysicalDeviceProperties2,vk::PhysicalDeviceSubgroupSizeControlProperties>().get<vk::PhysicalDeviceSubgroupSizeControlProperties>();
        request=p.minSubgroupSize<=64 && p.maxSubgroupSize>=64 && (p.requiredSubgroupSizeStages & stages)==stages;
        need(request || (p.minSubgroupSize==64 && p.maxSubgroupSize==64),"AA needs wave64");
        using T=vk::DescriptorType;
        const std::array sizes{vk::DescriptorPoolSize{T::eStorageBuffer,16},vk::DescriptorPoolSize{T::eSampledImage,12},vk::DescriptorPoolSize{T::eSampler,4}};
        pool=Vk(d.device.createDescriptorPool({.maxSets=3,.poolSizeCount=3,.pPoolSizes=sizes.data()}));
        need(result.Make(d.vma,3*Bytes,HostBuffer::For::Reading) && constants.Make(d.vma,32,HostBuffer::For::Shaders),"AA allocation");
        for(unsigned i=0;i<3;i++){
            const auto fmt=vk::Format(i==1?37:122);
            using U=vk::ImageUsageFlagBits;
            auto& o=outputs[i];
            o.image=d.MakeImage({.imageType=vk::ImageType::e2D,.format=fmt,.extent={W,H,1},.mipLevels=1,.arrayLayers=1,
                .samples=vk::SampleCountFlagBits::e1,.usage=U::eColorAttachment|U::eSampled|U::eTransferSrc});
            o.view=Vk(d.device.createImageView({.image=o.image,.viewType=vk::ImageViewType::e2D,.format=fmt,.subresourceRange=all}));
        }
        if(set.about.value("effects_capture",false) || std::getenv("M4_HDR_TRIAL")) {
            display.image=d.MakeImage({.imageType=vk::ImageType::e2D,.format=vk::Format(64),.extent={W,H,1},.mipLevels=1,.arrayLayers=1,
                .samples=vk::SampleCountFlagBits::e1,.usage=vk::ImageUsageFlagBits::eColorAttachment|vk::ImageUsageFlagBits::eTransferSrc});
            display.view=Vk(d.device.createImageView({.image=display.image,.viewType=vk::ImageViewType::e2D,.format=vk::Format(64),.subresourceRange=all}));
        }
        d.Run([&](vk::CommandBuffer cb){
            for(auto& o:outputs)d.ToGeneral(cb,o.image,all);
            if(display.image)d.ToGeneral(cb,display.image,all);
        });
    }
    ~Test(){
        auto d=c.d.device;
        d.destroyDescriptorPool(pool);
        for(auto& [id,p]:pipelines){d.destroyPipeline(p.pipe);d.destroyPipelineLayout(p.layout);d.destroyDescriptorSetLayout(p.desc);}
        for(auto& o:outputs)d.destroyImageView(o.view);
        if(display.view)d.destroyImageView(display.view);
    }
    unsigned rawEdgeDifferences{},historyLinks{};
    std::vector<u8> history;
    std::optional<u64> last;
    // A second, isolated replay can carry a different published scene.
    // Always validate the unmodified recording in the first replay.
    std::vector<u8> Temporal(const json& late,const std::vector<u8>* published=nullptr);
    unsigned hdrTrials{},hdrMatched{};
    std::map<std::string,u64> colourChanges;
    void Hdr(const json& late);
    void Frame(const json& late);
};
void Test::Frame(const json& late){
    const auto& shot=late.at("snapshots");
    const auto& inputsByStep=late.at("inputs");
    unsigned next=0;
    if(late.at("steps").at(0)=="before18a")
        for(auto step:{"before18a","after18a","before18b","after18b"})
            need(late.at("steps").at(next++)==step,"missing fog or late-decal boundary");
    for(const auto name:{"before19","after19","before20","after20","before23","before24","after24","before26","ui28"}){
        if(std::string_view(name)=="before23"){
            const auto view=late.at("targets").at("after20");
            auto previous=set.Bytes(Set::Of(shot.at("after20").at(0).at("piece")));
            auto delta=[&](const char* step){
                const auto& pictures=shot.at(step);
                const auto& sample=pictures.at(0);
                need(pictures.size()==1 && sample.at("view")==view && late.at("targets").at(step)==view &&
                     sample.at("format")==122 && sample.at("size")==json::array({W,H,1,1}),
                     "different late colour target");
                auto bytes=set.Bytes(Set::Of(sample.at("piece")));
                need(previous.size()==Bytes && bytes.size()==Bytes,"short late colour");
                auto& n=colourChanges[step];
                for(unsigned pos=0;pos<Bytes;pos+=4)n+=std::memcmp(previous.data()+pos,bytes.data()+pos,4)!=0;
                previous=std::move(bytes);
            };
            if(set.about.value("effects_capture",false)){
                for(auto step:{"items21","fullscreen21","transparent21","after21"}){
                    need(late.at("steps").at(next++)==step,"missing or unordered S21 snapshots");
                    delta(step);
                }
            }
            delta(name); // older recordings bracket all of S21 and S22
        }
        if(late.at("steps").at(next)=="after25" && std::string_view(name)=="before26")++next;
        if(late.at("steps").at(next)=="hdrScene" && std::string_view(name)=="ui28")++next;
        need(late.at("steps").at(next++)==name,"out of order or missing late boundary");
        const auto& sample=shot.at(name).at(0);
        need(sample.at("view")==late.at("targets").at(name) && sample.at("format")==122 &&
             sample.at("size")==json::array({W,H,1,1}) && set.Bytes(Set::Of(sample.at("piece"))).size()==Bytes,"incomplete late snapshot");
    }
    const auto same=[&](auto x,auto y){return shot.at(x).at(0).at("piece")==shot.at(y).at(0).at("piece");};
    need(same("before19","after19") && same("after19","before20") && same("before26","ui28"),
         "new colour work in a previously empty interval");
    for(auto name:{"after19","after20","after24"}){
        const auto& line=inputsByStep.at(name);
        need(!line.contains("error") && line.at("reference").at("unread")==0 &&
             line.at("n")==late.at("n") && line.at("view")==late.at("view"),"incomplete late input");
    }
    Temporal(late);
    const auto& a=inputsByStep.at("after24");
    const auto& ref=a.at("reference");
    need(!late.contains("error") && ref.at("unread")==0 && ref.at("draws").size()==3,"SMAA missing");
    need(a.at("view")==late.at("view") && a.at("n")==late.at("n"),"AA frame mismatch");
    std::map<Surface,json> inputs;
    for(auto x:a.at("device").at("textures")){
        auto role=x.at("view")==late.at("targets").at("before24")?Surface::Scene:
            x.at("format")==16?Surface::Area:x.at("format")==9?Surface::Search:
            x.at("format")==37?Surface::Weights:Surface::Edges;
        need(inputs.emplace(role,x).second,"ambiguous AA image");
    }
    inputs[Surface::Colour]=shot.at("after24").at(0);
    const auto shape=[&](Surface r){
        const auto& x=inputs.at(r);
        return frame_passes::Image{x.at("size").at(0),x.at("size").at(1),x.at("format")};
    };
    need(inputs.at(Surface::Scene).at("piece")==shot.at("before24").at(0).at("piece"),"late AA source");
    frame_passes::FinishInputs info{shape(Surface::Scene),shape(Surface::Area),shape(Surface::Search),
        shape(Surface::Colour),shape(Surface::Edges),shape(Surface::Weights)};
    // Snapshots only give view identity for the final target.
    // The live selector also checks underlying storage before it accepts.
    for(const auto& [role,x]:inputs)info.storage.at(unsigned(role))=x.at("view");
    for(unsigned i=0;i<3;++i){
        auto id=ref.at("draws").at(i).at("program").get<unsigned>();
        const auto& spec=library.at(id);
        info.vertex[i]=std::stoull(spec.at("vs").at("hash").get<std::string>(),nullptr,16);
        info.fragment[i]=std::stoull(spec.at("ps").at("hash").get<std::string>(),nullptr,16);
    }
    const auto plan=m4_test::selectFinish(late.at("modes").at("before24"),info);
    need(plan.has_value(),"unsupported AA");
    const auto batches=Schedule(*plan,outputs,late.at("n"));
    const auto clip=c.Blank(256);
    std::memcpy(constants.As<u8>(),plan->constants.data(),32);
    auto dev=c.d.device;
    need(dev.resetDescriptorPool(pool)==vk::Result::eSuccess,"descriptor pool");
    std::array<Pipeline,3> commands;
    std::array<vk::DescriptorSet,3> sets;
    std::array<std::vector<u8>,3> expected;
    for(unsigned i=0;i<3;i++){
        const auto& step=plan->draws[i];
        const auto& draw=ref.at("draws").at(i);
        const auto& state=ref.at("states").at(draw.at("state").get<unsigned>());
        need(draw.at("submitted")==true && draw.at("kind")==1 && draw.at("a").at(0)==3 &&
             draw.at("first_vertex")==0 && draw.at("instances")==1 && draw.at("depth")==0 &&
             draw.at("targets").size()==1 && state.at("cull")==0 && state.at("viewport")==json::array({0,H,W,-int(H),0,1}) &&
             state.at("scissor")==json::array({0,0,W,H}) && state.at("depth").at(0)==false &&
             state.at("stencil").at(0)==false && state.at("color_enabled")==true,"AA draw differs");
        if(i==2)need(draw.at("targets").at(0)==inputs.at(step.target).at("view"),"AA final target");
        expected[i]=set.Bytes(Set::Of(inputs.at(step.target).at("piece")));
        need(expected[i].size()==Bytes,"AA target bytes");
        const auto id=draw.at("program").get<unsigned>();
        const auto p=commands[i]=Program(id,step);
        auto ds=sets[i]=Vk(dev.allocateDescriptorSets({.descriptorPool=pool,.descriptorSetCount=1,.pSetLayouts=&p.desc})).at(0);
        u32 binding=0;
        auto put=[&](vk::DescriptorType t,const vk::DescriptorBufferInfo* b,const vk::DescriptorImageInfo* x){
            const vk::WriteDescriptorSet w{.dstSet=ds,.dstBinding=binding++,.descriptorCount=1,.descriptorType=t,.pImageInfo=x,.pBufferInfo=b};
            dev.updateDescriptorSets(w,{});
        };
        for(auto name:{"ps","vs"}){
            auto& stage=draw.at(name);
            const auto& spec=library.at(id).at(name);
            for(auto key:{"buffers","images","samplers"})need(stage.at(key).size()==spec.at(key).size(),"binding count");
            for(auto& b:stage.at("buffers")){
                render::gpu::BufferBinding value;
                if(b.at(0)=="none")value=clip;
                else if(b.at(0)=="constants"){
                    auto raw=set.Bytes(Set::Of(b.at(4)));
                    need(raw.size()==32 && !std::memcmp(raw.data(),plan->constants.data(),32),"AA metric block");
                    value={constants.Handle(),0,32};
                }else{
                    need(i==1 && b.at(0)=="flat" && b.at(3)==144,"unexpected AA block");
                    value=c.Buffer(set,Set::Of(b.at(4)));
                    need(value.bytes==144,"AA user block truncated");
                }
                vk::DescriptorBufferInfo data{value.buffer,value.offset,value.bytes};
                put(vk::DescriptorType::eStorageBuffer,&data,nullptr);
            }
            unsigned k=0;
            if(name[0]=='p')need(stage.at("images").size()==step.count,"AA reads");
            else need(stage.at("images").empty(),"unexpected vertex textures");
            for(auto& v:stage.at("images")){
                const auto role=step.read[k];
                auto x=inputs.at(role);
                need(x.at("view")==v.at(1),"wrong AA input");
                vk::ImageView view;
                if(role==Surface::Weights || role==Surface::Edges)view=outputs.at(role==Surface::Weights?1:0).view;
                else{
                    x["as"]=spec.at("images").at(k).at(5);
                    x["written"]=false;
                    x["before"]=x.at("piece");
                    view=io.Bind(x).view;
                }
                need(bool(view),"missing AA image");
                const vk::DescriptorImageInfo data{{},view,general};
                put(vk::DescriptorType::eSampledImage,nullptr,&data);
                ++k;
            }
            for(auto& s:stage.at("samplers")){
                const auto& samplers=ref.at("samplers");
                auto it=std::find_if(samplers.begin(),samplers.end(),[&](auto& b){return b.at(0)==s;});
                need(it!=samplers.end() && it->at(1).at(0)==int(step.linear),"AA sampler");
                vk::DescriptorImageInfo data{io.SamplerOf(it->at(1))};
                put(vk::DescriptorType::eSampler,nullptr,&data);
            }
        }
    }
    // Leave the unmodified output resident for the separate conversion trial.
    for(int skip:{-2,0,1,2,-1}){
        c.d.Run([&](vk::CommandBuffer cb){
            c.d.Everything(cb);
            for(unsigned i=0;i<3;i++){
                const auto& out=outputs[i];
                const auto& p=commands[i];
                vk::RenderingAttachmentInfo target{.imageView=out.view,.imageLayout=general,
                    .loadOp=vk::AttachmentLoadOp::eClear,.storeOp=vk::AttachmentStoreOp::eStore};
                // Make the unwritten channel maximally different. Both
                // downstream images still have to be exact.
                if(!i && skip==-2)target.clearValue.color.float32[2]=1.f;
                batches[i].Record(cb);
                cb.beginRendering({.renderArea={{0,0},{W,H}},.layerCount=1,.colorAttachmentCount=1,.pColorAttachments=&target});
                if(int(i)!=skip) {
                    const std::array<float,32> push{W/2.f,H/2.f,W/2.f,-H/2.f};
                    cb.bindPipeline(vk::PipelineBindPoint::eGraphics,p.pipe);
                    cb.bindDescriptorSets(vk::PipelineBindPoint::eGraphics,p.layout,0,sets[i],{});
                    cb.pushConstants(p.layout,stages,0,sizeof(push),push.data());
                    cb.draw(3,1,0,0);
                }
                cb.endRendering();
            }
            batches[3].Record(cb);
            for(unsigned i=0;i<3;i++){
                const auto& out=outputs[i];
                const vk::BufferImageCopy copy{.bufferOffset=i*Bytes,.imageSubresource={colour,0,0,1},.imageExtent={W,H,1}};
                cb.copyImageToBuffer(out.image,general,result.Handle(),copy);
            }
            c.d.Everything(cb);
        });
        bool failed=false;
        for(unsigned i=0;i<3;i++){
            const bool exact=!std::memcmp(expected[i].data(),result.As<u8>()+Bytes*i,Bytes);
            if(!i && skip!=0) {
                for(unsigned pos=0;pos<W*H;pos++) {
                    u32 value;std::memcpy(&value,&expected[i][pos*4],4);
                    const auto actual=result.As<u32>()[pos];
                    if(skip==-1)rawEdgeDifferences+=actual!=value;
                    need(((actual^value)&0x003fffff)==0,"wrong R/G edge");
                    if(skip==-2)need((actual>>22)==0x1e0,"blue control not applied");
                }
            }else if((skip<0 || int(i)<skip) && !exact) {
                unsigned changed=0,ours=0,theirs=0;
                for(unsigned pos=0;pos<W*H;pos++){
                    u32 value;std::memcpy(&value,&expected[i][pos*4],4);
                    const auto actual=result.As<u32>()[W*H*i+pos];
                    if(actual!=value && !changed++)std::cerr<<"AA step "<<i<<" first "<<pos<<" actual "<<actual<<" wanted "<<value;
                    ours+=actual!=0;theirs+=value!=0;
                }
                std::cerr<<" wrong "<<changed<<" nonzero "<<ours<<" vs "<<theirs<<std::endl;
                failed=true;
            }
            else if(skip>=0 && (int(i)==skip || i==2)) need(!exact,"AA omission invisible");
        }
        need(!failed,"AA difference");
    }
    if(set.about.value("effects_capture",false) || std::getenv("M4_HDR_TRIAL"))Hdr(late);
}
// S20 in the cave has depth and stencil attached with both tests and
// writes disabled. Exercise just the two colour outputs on private images.
std::vector<u8> Test::Temporal(const json& late,const std::vector<u8>* published){
    const auto& a=late.at("inputs").at("after20");
    const auto& ref=a.at("reference");
    need(late.at("modes").at("after20")==1 && ref.at("draws").size()==1,"temporal shape");
    const auto& draw=ref.at("draws").at(0);
    const auto& state=ref.at("states").at(draw.at("state").get<unsigned>());
    const auto& pixel=draw.at("ps");
    need(draw.at("submitted")==true && draw.at("kind")==1 && draw.at("a").at(0)==3 &&
         draw.at("first_vertex")==0 && draw.at("instances")==1 && draw.at("targets").size()==2 &&
         draw.at("targets").at(0)==late.at("targets").at("after20") && state.at("cull")==0 &&
         state.at("depth").at(1)==false && state.at("depth").at(2)==false &&
         state.at("stencil").at(1)==false && state.at("stencil").at(2)==false &&
         state.at("viewport")==json::array({0,H,W,-int(H),0,1}) && state.at("scissor")==json::array({0,0,W,H}),
         "temporal state");
    const unsigned id=draw.at("program");
    const auto& desc=library.at(id).at("ps");
    need(desc.at("images").size()==10 && pixel.at("images").size()==10 &&
         pixel.at("buffers").size()==2 && pixel.at("samplers").size()==2 &&
         draw.at("vs").at("buffers").size()==1 && draw.at("vs").at("buffers").at(0).at(0)=="none" &&
         desc.at("first_binding")==0 && library.at(id).at("vs").at("first_binding")==14,"temporal bindings");
    const auto p=Program(id,{0x1568d230,0x979e25c9,Surface::Colour,{},0,false},true);
    auto dev=c.d.device;
    need(dev.resetDescriptorPool(pool)==vk::Result::eSuccess,"temporal descriptors");
    const auto ds=Vk(dev.allocateDescriptorSets({.descriptorPool=pool,.descriptorSetCount=1,.pSetLayouts=&p.desc})).at(0);
    u32 binding=0;
    auto put=[&](vk::DescriptorType t,const vk::DescriptorBufferInfo* b,const vk::DescriptorImageInfo* x){
        const vk::WriteDescriptorSet w{.dstSet=ds,.dstBinding=binding++,.descriptorCount=1,.descriptorType=t,.pImageInfo=x,.pBufferInfo=b};
        dev.updateDescriptorSets(w,{});
    };
    auto bind=[&](render::gpu::BufferBinding b){
        vk::DescriptorBufferInfo data{b.buffer,b.offset,b.bytes};
        put(vk::DescriptorType::eStorageBuffer,&data,nullptr);
    };
    for(unsigned i=0;i<2;i++) {
        const auto& b=pixel.at("buffers").at(i);
        need(b.at(0)=="constants" && b.at(3)==(i?608:688),"temporal constants");
        bind(c.Buffer(set,Set::Of(b.at(4))));
    }
    const u64 n=late.at("n");
    std::map<u64,json> images;
    for(auto& x:a.at("device").at("textures"))images.emplace(x.at("view"),x);
    using T=frame_passes::Temporal;
    std::array<T::Image,10> inputs{};
    constexpr std::array<unsigned,10> slots{2,1,0,9,8,7,6,3,4,5};
    constexpr std::array<unsigned,10> formats{122,130,64,76,97,97,130,122,122,37};
    for(unsigned i=0;i<slots.size();++i){
        auto x=images.at(pixel.at("images").at(i).at(1));
        const auto slot=slots[i];
        const auto& src=desc.at("images").at(i);
        need(src.at(2)==slot && src.at(6)==false && x.at("format")==formats[slot],"temporal resource role");
        x["as"]=src.at(5);x["written"]=false;x["before"]=x.at("piece");
        const auto& part=x.at("parts").at(0);
        inputs[slot]={x.at("texture").get<u64>(),part.at(4).get<unsigned>(),part.at(5).get<unsigned>(),formats[slot]};
        if(slot==0)need(x.at("piece")==late.at("snapshots").at("before20").at(0).at("piece"),"lit source changed");
        const std::vector<u8>* previous=nullptr;
        if(slot==0 && published) {
            need(published->size()==Bytes,"incomplete published colour");
            previous=published;
        }
        if(slot==7 && last) {
            need(n==*last+1 && history.size()==Bytes &&
                 (published || set.Bytes(Set::Of(x.at("piece")))==history),"wrong temporal history");
            previous=&history;
            ++historyLinks;
        }
        auto img=io.Bind(x,previous);
        need(bool(img.view),"temporal binding");
        const vk::DescriptorImageInfo data{{},img.view,general};
        put(vk::DescriptorType::eSampledImage,nullptr,&data);
    }
    for(auto& s:pixel.at("samplers")){
        const auto& samplers=ref.at("samplers");
        auto it=std::find_if(samplers.begin(),samplers.end(),[&](auto& b){return b.at(0)==s;});
        need(it!=samplers.end(),"temporal sampler");
        const vk::DescriptorImageInfo data{io.SamplerOf(it->at(1))};
        put(vk::DescriptorType::eSampler,nullptr,&data);
    }
    // Separate Vulkan outputs are allocated here. The captures supply
    // input allocations and target views, not the output allocation IDs.
    const T::Image colourOut{~u64{0},W,H,122}, historyOut{~u64{1},W,H,122};
    need(T::Roles(colourOut,historyOut,inputs),"temporal plan refused inputs");
    need(!T::Roles(colourOut,inputs[7],inputs) && !T::Roles(inputs[0],historyOut,inputs),
         "temporal output alias accepted");
    bind(c.Blank(256));
    c.d.Run([&](vk::CommandBuffer cb){
        std::array<vk::RenderingAttachmentInfo,2> targets;
        for(unsigned i=0;i<2;i++)targets[i]=vk::RenderingAttachmentInfo{.imageView=outputs[i*2].view,.imageLayout=general,
            .loadOp=vk::AttachmentLoadOp::eClear,.storeOp=vk::AttachmentStoreOp::eStore};
        // A missing second write also produces black on a zeroed allocation.
        targets[1].clearValue.color=vk::ClearColorValue{std::array{1.f,1.f,1.f,1.f}};
        c.d.Everything(cb);
        cb.beginRendering({.renderArea={{0,0},{W,H}},.layerCount=1,.colorAttachmentCount=2,.pColorAttachments=targets.data()});
        const std::array<float,32> push{W/2.f,H/2.f,W/2.f,-H/2.f};
        cb.bindPipeline(vk::PipelineBindPoint::eGraphics,p.pipe);
        cb.bindDescriptorSets(vk::PipelineBindPoint::eGraphics,p.layout,0,ds,{});
        cb.pushConstants(p.layout,stages,0,sizeof(push),push.data());
        cb.draw(3,1,0,0);
        cb.endRendering();
        c.d.Everything(cb);
        for(unsigned i=0;i<2;i++){
            const vk::BufferImageCopy copy{.bufferOffset=i*Bytes,.imageSubresource={colour,0,0,1},.imageExtent={W,H,1}};
            cb.copyImageToBuffer(outputs[2*i].image,general,result.Handle(),copy);
        }
        c.d.Everything(cb);
    });
    const auto expected=set.Bytes(Set::Of(late.at("snapshots").at("after20").at(0).at("piece")));
    need(expected.size()==Bytes && (published || !std::memcmp(expected.data(),result.As<u8>(),Bytes)),"temporal output differs");
    history.assign(result.As<u8>()+Bytes,result.As<u8>()+2*Bytes);
    last=n;
    return {result.As<u8>(),result.As<u8>()+Bytes};
}
} // namespace final_test
#include "hdr_test.h"
