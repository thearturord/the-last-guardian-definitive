// SPDX-License-Identifier: GPL-2.0-or-later
// S21 between the temporal picture and the post chain. The scene planner
// supplies the packets and ties. Shader/texture selection, reduction and
// sampled depth remain imported. Use only the recorded cave configuration.
#include "m4/display_stage/gpu.h"
#include "m4/finish.h"
#include <iostream>
#include "scene_replay/connected.h"

namespace {
using namespace display_gpu;
using dataset::Set;
using headless::Vk;
using Buffer=render::gpu::HostBuffer;
using Bytes=std::vector<u8>;
constexpr auto General=vk::ImageLayout::eGeneral;
constexpr auto Colour=vk::ImageAspectFlagBits::eColor;
constexpr auto Depth=vk::ImageAspectFlagBits::eDepth;
constexpr auto Stencil=vk::ImageAspectFlagBits::eStencil;
void check(bool good,const std::string& msg) { if(!good)throw std::runtime_error(msg); }

struct Plane {
    u32 w{},h{},fmt{};
    vk::Image image;
    vk::ImageView view;
    vk::ImageSubresourceRange range;
    void init(headless::Device& d,u32 width,u32 height,u32 format) {
        w=width; h=height; fmt=format;
        using U=vk::ImageUsageFlagBits;
        auto aspect=fmt==130 ? Depth|Stencil : vk::ImageAspectFlags{Colour};
        range={aspect,0,1,0,1};
        image=d.MakeImage({.imageType=vk::ImageType::e2D,.format=vk::Format(fmt),.extent={w,h,1},
            .mipLevels=1,.arrayLayers=1,.samples=vk::SampleCountFlagBits::e1,
            .usage=U::eTransferDst|U::eTransferSrc|U::eSampled|(fmt==130?U::eDepthStencilAttachment:U::eColorAttachment)});
        view=Vk(d.device.createImageView({.image=image,.viewType=vk::ImageViewType::e2D,
            .format=vk::Format(fmt),.subresourceRange=range}));
        d.Run([&](vk::CommandBuffer cb){d.ToGeneral(cb,image,range);});
    }
    vk::BufferImageCopy copy() const {
        return {.imageSubresource={fmt==130?Depth:Colour,0,0,1},.imageExtent={w,h,1}};
    }
    void seed(headless::Device& d,const Bytes& data) const {
        size_t n=w*h*4;
        if(fmt==130)n+=w*h;
        check(data.size()==n,"input size");
        Buffer b;
        check(b.Make(d.vma,n,Buffer::For::Writing),"image upload");
        std::memcpy(b.As<u8>(),data.data(),n);
        d.Run([&](vk::CommandBuffer cb){
            d.Everything(cb);
            cb.copyBufferToImage(b.Handle(),image,General,copy());
            if(fmt==130){
                auto stencil=copy();
                stencil.bufferOffset=w*h*4;
                stencil.imageSubresource.aspectMask=Stencil;
                cb.copyBufferToImage(b.Handle(),image,General,stencil);
            }
            d.Everything(cb);
        });
    }
};
enum class Pass { Strip, Fog, Box, Decal };
struct Command {
    Pipeline pipeline;
    vk::DescriptorSet set;
    u32 vertices{},instances{},first{};
    vk::Buffer index{};
    void issue(vk::CommandBuffer cb) const {
        cb.bindPipeline(vk::PipelineBindPoint::eGraphics,pipeline.pipe);
        cb.bindDescriptorSets(vk::PipelineBindPoint::eGraphics,pipeline.layout,0,set,{});
        cb.pushConstants(pipeline.layout,Stages,0,sizeof(push),push.data());
        if(index){
            cb.bindIndexBuffer(index,0,vk::IndexType::eUint16);
            cb.drawIndexed(vertices,instances,first,0,0);
        }else cb.draw(vertices,instances,0,0);
    }
    std::array<float,32> push{};
};
struct Replay {
    const Set& data;
    dataset::Content c;
    headless::Device& d=c.d;
    std::map<std::pair<std::string,std::string>,std::vector<std::string>> modules;
    json library;
    bool request{};
    std::map<std::string,Pipeline> pipes;
    Plane scene,low,z,zlow,carried,aux,mask;
    std::array<Plane,3> extra;
    vk::DescriptorPool pool;
    Buffer final,small;
    explicit Replay(const Set& set):data(set) {
        d.Open(headless::Pick::Gpu,true,headless::Programs::Materials,true);
        const auto p=d.gpu.getProperties2<vk::PhysicalDeviceProperties2,vk::PhysicalDeviceSubgroupSizeControlProperties>()
            .get<vk::PhysicalDeviceSubgroupSizeControlProperties>();
        request=p.minSubgroupSize<=64 && p.maxSubgroupSize>=64 && (p.requiredSubgroupSizeStages & Stages)==Stages;
        check(request || (p.minSubgroupSize==64 && p.maxSubgroupSize==64),"wave size");
        library=json::parse(bytes(data.about.at("library").at("piece")));
        for(auto& x:json::parse(bytes(data.about.at("programs").at("piece"))))
            modules[{x[0],x[1]}].push_back(x[2]);
        mask.init(d,W,H,37);
        extra[0].init(d,W,H,64);extra[1].init(d,W,H,122);extra[2].init(d,W,H,37);
        carried.init(d,W,H,122); aux.init(d,W,H,122);
        scene.init(d,W,H,122); low.init(d,W/2,H/2,97);
        z.init(d,W,H,130); zlow.init(d,W/2,H/2,130);
        using T=vk::DescriptorType;
        const std::array counts{vk::DescriptorPoolSize{T::eStorageBuffer,8192},
            vk::DescriptorPoolSize{T::eSampledImage,8192},vk::DescriptorPoolSize{T::eSampler,8192}};
        pool=Vk(d.device.createDescriptorPool({.maxSets=512,.poolSizeCount=3,.pPoolSizes=counts.data()}));
        check(final.Make(d.vma,W*H*4,Buffer::For::Reading) &&
              small.Make(d.vma,W*H*2,Buffer::For::Reading),"readbacks");
    }
    ~Replay() {
        auto dev=d.device;
        dev.destroyDescriptorPool(pool);
        for(auto& [key,p]:pipes){
            dev.destroyPipeline(p.pipe);
            dev.destroyPipelineLayout(p.layout);
            dev.destroyDescriptorSetLayout(p.desc);
        }
        for(auto& t:extra)dev.destroyImageView(t.view);
        for(const auto* plane:{&scene,&low,&z,&zlow,&carried,&aux,&mask})dev.destroyImageView(plane->view);
    }
    Bytes bytes(const json& piece) const {return data.Bytes(Set::Of(piece));}
    static u32 factor(std::string input) {
        const static std::map<std::string,u32> values{{"ZERO",0},{"ONE",1},{"SRC_ALPHA",6},{"ONE_MINUS_SRC_ALPHA",7}};
        return values.at(input);
    }
    Pipeline pipeline(unsigned id,const json& state,const Plane& target,const json* blend,Pass pass) {
        const bool fog=pass==Pass::Fog,box=pass==Pass::Box,decal=pass==Pass::Decal;
        const auto& spec=library.at(id);
        const auto& b=spec.at("colors").at(0);
        const auto& dep=state.at("depth");
        const u32 n=spec.at("colors").size();
        const auto attributes=box?json::array({json::array({0,0,0,0,0})}):json::array();
        check(spec.at("topology")== (decal?4:6) && spec.at("samples")==1 && spec.at("attributes")==attributes &&
              (decal ? n==1 || n==4 : n==(fog?2u:1u)) && spec.at("depth_format")== (fog?0:130) && b.at(0)==target.fmt &&
              b.at(2)==(pass==Pass::Strip) && b.at(5)==0 && b.at(8)==0 && spec.at("logic_op")==false,"unsupported pipeline");
        if(fog)check(spec.at("colors").at(1)==b && b.at(1)==15 && dep.at(1)==false &&
                     state.at("cull")==0,"unexpected fog pipeline");
        check(state.at("color_enabled")==true && state.at("discard")==false &&
              state.at("viewports")==1 && state.at("bias").at(0)==false &&
              dep.at(2)==false && dep.at(3)==false && dep.at(5)==false &&
              state.at("stencil").at(1)==box && state.at("stencil").at(2)==false,"unsupported tests");
        if(box)check(!dep.at(1).get<bool>() && state.at("front")==json::array({0,0,0,2}) &&
            state.at("back")==state.at("front") && state.at("compare_mask")==json::array({255,255}) &&
            state.at("reference")==json::array({8,8}) && state.at("write_mask")==json::array({0,0}),"mask stencil");
        if(decal)check(dep.at(1)==true && dep.at(4)==3 && b.at(1)==15,"decal depth");
        if(decal && n==4)for(unsigned j=0;j<3;j++)
            check(spec.at("colors").at(j+1)==json::array({extra[j].fmt,15,false,0,0,0,0,0,0}),"material attachment");
        const auto& v=state.at("viewport");
        check(v==json::array({0,target.h,target.w,-int(target.h),0,1}) &&
              state.at("scissor")==json::array({0,0,target.w,target.h}),"viewport");
        json values=json::array({b[3],b[4],b[6],b[7]});
        if(blend) {
            for(unsigned k=0;k<4;k++) check(values[k]==factor(blend->at(k)),"blend mismatch");
        }
        auto [it,inserted]=pipes.try_emplace(std::to_string(id)+"/"+state.dump());
        auto& out=it->second;
        if(!inserted)return out;
        auto dev=d.device;
        std::vector<vk::DescriptorSetLayoutBinding> bindings;
        std::array<vk::PipelineShaderStageCreateInfo,2> shaders;
        static const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo wide{.requiredSubgroupSize=64};
        for(unsigned j=0;j<2;j++) {
            auto& desc=spec.at(j?"vs":"ps");
            auto flag=j?vk::ShaderStageFlagBits::eVertex:vk::ShaderStageFlagBits::eFragment;
            auto& mod=modules.at({j?"vertex":"pixel",desc.at("hash")}).at(desc.at("module"));
            auto code=bytes(mod);
            check(!code.empty() && code.size()%4==0 && desc.at("first_binding")==bindings.size(),"missing shader");
            auto m=Vk(dev.createShaderModule({.codeSize=code.size(),.pCode=reinterpret_cast<const u32*>(code.data())}));
            shaders[j]={.pNext=request?&wide:nullptr,.stage=flag,.module=m,.pName="main"};
            auto bind=[&](const char* k,vk::DescriptorType t){
                for(size_t n=0;n<desc.at(k).size();n++)
                    bindings.push_back({u32(bindings.size()),t,1,flag});
            };
            bind("buffers",vk::DescriptorType::eStorageBuffer);
            bind("images",vk::DescriptorType::eSampledImage);
            bind("samplers",vk::DescriptorType::eSampler);
        }
        out.desc=Vk(dev.createDescriptorSetLayout({.bindingCount=u32(bindings.size()),.pBindings=bindings.data()}));
        const vk::PushConstantRange push{.stageFlags=Stages,.size=128};
        out.layout=Vk(dev.createPipelineLayout({.setLayoutCount=1,.pSetLayouts=&out.desc,.pushConstantRangeCount=1,.pPushConstantRanges=&push}));
        const auto fmt=vk::Format(target.fmt);
        const std::array formats{fmt,fog?fmt:vk::Format(64),fmt,vk::Format(37)};
        const auto depthFormat=fog?vk::Format::eUndefined:vk::Format(130);
        const vk::PipelineRenderingCreateInfo info{.colorAttachmentCount=n,.pColorAttachmentFormats=formats.data(),
            .depthAttachmentFormat=depthFormat,.stencilAttachmentFormat=depthFormat};
        const vk::PipelineColorBlendAttachmentState rgba{.blendEnable=b.at(2).get<bool>(),
            .srcColorBlendFactor=b.at(3),.dstColorBlendFactor=b.at(4),
            .srcAlphaBlendFactor=b.at(6),.dstAlphaBlendFactor=b.at(7),
            .colorWriteMask=vk::ColorComponentFlags(b.at(1).get<u32>())};
        const std::array channels{rgba,rgba,rgba,rgba};
        const vk::PipelineColorBlendStateCreateInfo colour{.attachmentCount=n,.pAttachments=channels.data()};
        const vk::VertexInputBindingDescription vb{0,16,vk::VertexInputRate::eVertex};
        const vk::VertexInputAttributeDescription va{0,0,vk::Format(109),0};
        const vk::PipelineVertexInputStateCreateInfo vertex{.vertexBindingDescriptionCount=u32(box),
            .pVertexBindingDescriptions=&vb,.vertexAttributeDescriptionCount=u32(box),.pVertexAttributeDescriptions=&va};
        const vk::PipelineInputAssemblyStateCreateInfo assembly{
            .topology=decal?vk::PrimitiveTopology::eTriangleList:vk::PrimitiveTopology::eTriangleStrip};
        const vk::Viewport viewport{0,float(target.h),float(target.w),-float(target.h),0,1};
        const vk::Rect2D rect{{0,0},{target.w,target.h}};
        const vk::PipelineViewportStateCreateInfo vp{.viewportCount=1,.pViewports=&viewport,.scissorCount=1,.pScissors=&rect};
        const vk::PipelineRasterizationStateCreateInfo raster{.depthClampEnable=spec.at("depth_clamp").get<bool>(),
            .cullMode=vk::CullModeFlags(state.at("cull").get<u32>()),.frontFace=vk::FrontFace(state.at("front_face").get<u32>()),.lineWidth=1};
        const vk::PipelineMultisampleStateCreateInfo ms{.rasterizationSamples=vk::SampleCountFlagBits::e1};
        const vk::StencilOpState face{.compareOp=vk::CompareOp::eEqual,.compareMask=255,.writeMask=0,.reference=8};
        const vk::PipelineDepthStencilStateCreateInfo depth{.depthTestEnable=dep.at(1).get<bool>(),.depthCompareOp=dep.at(4),
            .stencilTestEnable=box,.front=face,.back=face};
        out.pipe=Vk(dev.createGraphicsPipeline({}, {.pNext=&info,.stageCount=2,.pStages=shaders.data(),
            .pVertexInputState=&vertex,.pInputAssemblyState=&assembly,.pViewportState=&vp,.pRasterizationState=&raster,
            .pMultisampleState=&ms,.pDepthStencilState=&depth,.pColorBlendState=&colour,.layout=out.layout}));
        for(auto& s:shaders)dev.destroyShaderModule(s.module);
        return out;
    }
    const json& texture(const json& input,const json& item) const {
        auto& list=input.at("device").at("textures");
        auto match=[&](auto& t){return t.at("view")==item.at(1);};
        auto it=std::find_if(list.begin(),list.end(),match);
        check(it!=list.end() && std::count_if(list.begin(),list.end(),match)==1 &&
              it->contains("piece") && it->at("piece")!="","missing or duplicate texture");
        return *it;
    }

    static json bufferPiece(const json& input,const json& address,const json& size) {
        auto& all=input.at("device").at("buffers");
        auto match=[&](const json& x){return x.at(0)==address && x.at(1)==size;};
        auto m=std::find_if(all.begin(),all.end(),match);
        check(m!=all.end() && m->at(2)!="" && std::count_if(all.begin(),all.end(),match)==1,
              "missing or ambiguous buffer");
        return m->at(2);
    }
    Command bind(dataset::Again& gpu,const json& input,const json& raw,const Plane& target,
                 const json* packet,const json* blend,u64 connectedView,bool native,Pass pass=Pass::Strip,u64 fogImage=0){
        const bool fog=pass==Pass::Fog,box=pass==Pass::Box,decal=pass==Pass::Decal;
        auto& ref=input.at("reference");
        auto& state=ref.at("states").at(raw.at("state").get<u32>());
        const auto id=raw.at("program").get<u32>();
        auto& spec=library.at(id);
        Command out{};
        out.pipeline=pipeline(id,state,target,native?blend:nullptr,pass);
        out.set=Vk(d.device.allocateDescriptorSets({.descriptorPool=pool,.descriptorSetCount=1,
            .pSetLayouts=&out.pipeline.desc})).at(0);
        out.vertices=raw.at("a").at(0);
        out.instances=raw.at("instances");
        check(raw.at("kind")== (decal?0:1) && raw.at("first_vertex")==0 && raw.at("vertex").size()==u32(box) &&
              raw.at("submitted")==true && out.instances,"unsupported draw");
        if(packet){
            check(packet->at(0)==out.vertices && packet->at(1)==out.instances &&
                (out.vertices==4 || out.vertices==7),"wrong strip size or count");
            if(native){out.vertices=packet->at(0);out.instances=packet->at(1);}
        }else if(decal){
            const auto& idx=raw.at("index");
            out.first=raw.at("a").at(1);
            check(idx.at(3)==0 && idx.at(6)==57 && idx.at(1)==idx.at(4) && idx.at(2)==idx.at(5) &&
                  raw.at("a").at(2)==0 && out.vertices && out.instances==1 &&
                  (u64(out.vertices)+out.first)*2<=idx.at(2).get<u64>(),"wrong index range");
            auto buf=c.Buffer(data,Set::Of(bufferPiece(input,idx.at(1),idx.at(2))));
            check(buf.buffer && !buf.offset && buf.bytes==idx.at(2),"missing index data");
            out.index=buf.buffer;
        }else check(out.vertices==(box?4u:3u) && out.instances==1,"fullscreen shape");
        const auto& transform=state.at("transform");
        for(unsigned k=0;k<4;k++)out.push[k]=transform.at(k);
        u32 slot=0;
        using T=vk::DescriptorType;
        auto put=[&](T type,const vk::DescriptorBufferInfo* b,const vk::DescriptorImageInfo* i){
            const vk::WriteDescriptorSet w{.dstSet=out.set,.dstBinding=slot++,.descriptorCount=1,
                .descriptorType=type,.pImageInfo=i,.pBufferInfo=b};
            d.device.updateDescriptorSets(w,{});
        };
        bool connected=false,base=false,secondary=false;
        for(auto part:{"ps","vs"}){
            auto& desc=raw.at(part);
            auto& schema=spec.at(part);
            for(auto k:{"buffers","images","samplers"})
                check(desc.at(k).size()==schema.at(k).size(),"binding count");
            for(auto& buf:desc.at("buffers")){
                dataset::Content::BufferBinding value{};
                const auto type=buf.at(0).get<std::string>();
                if(type=="none")value=c.Blank(256);
                else {
                    json piece;
                    if(type=="view"){
                        piece=bufferPiece(input,buf.at(2),buf.at(3));
                    } else {
                        check(type=="constants" || type=="flat" || type=="program","unknown block");
                        piece=buf.at(4);
                    }
                    if(type=="constants" && packet && buf.at(3)==496) {
                        auto b=bytes(piece);
                        check(b.size()==496,"wrong constant length");
                        u32 first{};
                        std::memcpy(&first,b.data()+0x1a0,4);
                        check(first==packet->at(2),"particle base");
                        base=true;
                    }
                    value=c.Buffer(data,Set::Of(piece));
                    check(value.bytes==buf.at(3),"buffer range mismatch");
                }
                check(bool(value.buffer),"empty buffer");
                const vk::DescriptorBufferInfo bi{value.buffer,value.offset,value.bytes};
                put(T::eStorageBuffer,&bi,nullptr);
            }
            unsigned k=0;
            for(auto& tex:desc.at("images")){
                json x=texture(input,tex);
                vk::ImageView view;
                if(decal && x.at("view")==fogImage){
                    check(x.at("format")==122 && !secondary && x.at("channels")==json::array({0,0,0,0}),"decal fog binding");
                    secondary=true;
                    view=aux.view;
                }else if(!box && x.at("view")==connectedView){
                    const auto& src=fog?carried:decal?mask:low;
                    check(!packet && !connected && x.at("format")==src.fmt &&
                          x.at("size")==json::array({src.w,src.h,1,1}) &&
                          x.at("channels")==json::array({0,0,0,0}),"unexpected scene binding");
                    connected=true;view=src.view;
                }else{
                    x["before"]=x.at("piece");x["written"]=false;
                    x["as"]=schema.at("images").at(k).at(5);
                    view=gpu.Bind(x).view;
                }
                ++k;
                check(bool(view),"missing sampled image");
                const vk::DescriptorImageInfo ii{{},view,General};
                put(T::eSampledImage,nullptr,&ii);
            }
            unsigned samplerSlot=0;
            for(auto& name:desc.at("samplers")){
                const auto& role=schema.at("samplers").at(samplerSlot++);
                auto& samplers=ref.at("samplers");
                auto m=std::find_if(samplers.begin(),samplers.end(),[&](const json& s){return s[0]==name;});
                check(m!=samplers.end(),"missing sampler");
                auto params=m->at(1);
                if(params.is_null()){
                    // Light11, vkCmdPushDescriptorSetKHR 3692496: binding
                    // 12 uses sampler 3291 (vkCreateSampler 199911). This
                    // constant is built from the shader, not a game object.
                    check(fog && std::string_view(part)=="ps" && slot==12 && role.at(6)==true &&
                          modules.at({"pixel",schema.at("hash")}).at(schema.at("module"))==
                              "343f1583454efcb2f8b20ab81bac5564","unidentified constant sampler");
                    params=json::array({0,0,0,2,2,2,0.f,false,1.f,0.f,0.f,false,0,0});
                }
                check(params.size()==14,"missing sampler parameters");
                auto samp=gpu.SamplerOf(params);
                check(bool(samp),"null sampler");
                const vk::DescriptorImageInfo si{samp};
                put(T::eSampler,nullptr,&si);
            }
        }
        check(box || (packet?base:connected && (!decal || secondary)),"unconnected material or composition");
        return out;
    }

    // The second output of the fog triangle feeds the late decal materials.
    // Carry both actual images from S16 through S18. Keep the unmodified
    // recording test and the intervention separate.
    Bytes matchedFog,matchedAux,lit,prior;
    unsigned matchedInput{},matchedPrimary{},matchedSecondary{};
    void apply(const json& f,dataset::Again& gpu) {
        const auto& late=f.at("late");
        const auto& input=late.at("inputs").at("after18a");
        const auto& ref=input.at("reference");
        const auto& draws=ref.at("draws");
        check(ref.at("unread")==0 && draws.size()==1,"missing fog draw");
        const auto& cmd=draws.at(0);
        const auto& images=cmd.at("ps").at("images");
        const auto& snaps=late.at("snapshots");
        const auto& before=f.at("s16").at("snapshots").at("after760").at(0);
        auto piece=[&](const char* key){return snaps.at(key).at(0).at("piece");};
        check(images.size()==8 && cmd.at("targets").size()==2 &&
              cmd.at("targets").at(0)==late.at("targets").at("after18a") &&
              cmd.at("targets").at(0)!=cmd.at("targets").at(1) &&
              before.at("piece")==piece("before18a") && piece("after18a")==piece("before18b") &&
              piece("after18b")==piece("before19"),"unlinked fog images");
        const auto& src=texture(input,images.at(2));
        check(src.at("piece")==before.at("piece"),"fog source differs from forward output");
        check(d.device.resetDescriptorPool(pool)==vk::Result::eSuccess,"fog descriptor pool");
        auto fog=bind(gpu,input,cmd,scene,nullptr,nullptr,src.at("view"),false,Pass::Fog);
        auto original=bytes(before.at("piece"));
        const auto goal=bytes(piece("after18a"));
        auto draw=[&](const Bytes& colour,float poison){
            carried.seed(d,colour);
            d.Run([&](vk::CommandBuffer cb){
                d.Everything(cb);
                std::array<vk::RenderingAttachmentInfo,2> targets{};
                for(unsigned j=0;j<2;j++){
                    targets[j]={.imageView=j?aux.view:scene.view,.imageLayout=General,
                        .loadOp=vk::AttachmentLoadOp::eClear,.storeOp=vk::AttachmentStoreOp::eStore};
                    targets[j].clearValue.color=vk::ClearColorValue{std::array{poison,poison,poison,1.f}};
                }
                cb.beginRendering({.renderArea={{0,0},{W,H}},.layerCount=1,.colorAttachmentCount=2,
                                   .pColorAttachments=targets.data()});
                auto& p=fog.pipeline;
                cb.bindPipeline(vk::PipelineBindPoint::eGraphics,p.pipe);
                cb.bindDescriptorSets(vk::PipelineBindPoint::eGraphics,p.layout,0,fog.set,{});
                cb.pushConstants(p.layout,Stages,0,sizeof(fog.push),fog.push.data());
                cb.draw(3,1,0,0);
                cb.endRendering();
                d.Everything(cb);
                cb.copyImageToBuffer(scene.image,General,final.Handle(),scene.copy());
                d.Everything(cb);
            });
            return Bytes(final.As<u8>(),final.As<u8>()+W*H*4);
        };
        auto first=draw(original,0);
        auto delta=changed(first,goal,4);
        check(delta==0,"fog output differs in "+std::to_string(delta)+" pixels");
        check(draw(original,1)==goal,"unstable fog output or partial write");
        const auto control=changed(goal,draw(Bytes(original.size()),0),4);
        check(control>0,"fog input control was inert");
        if(connected::Directory()){
            const auto n=f.at("n").get<u64>();
            auto a=connected::Read(n,"second-reference",1,original.size());
            auto b=connected::Read(n,"second-native",1,original.size());
            check(a==b,"unequal S16 outputs");
            matchedInput=changed(a,original,4);
            matchedFog=draw(a,0);
            matchedAux=read(aux);
            check(draw(b,1)==matchedFog && read(aux)==matchedAux,"unstable carried fog");
            matchedPrimary=changed(matchedFog,goal,4);
        }
        // Restore both fog outputs after the fault run. The auxiliary
        // target is also sampled by every subsequent material here.
        check(draw(original,0)==goal,"fog restoration");
        const auto decals=changed(goal,bytes(piece("after18b")),4);
        std::cout<<"fog "<<late.at("n")<<" exact, erased source changed "<<control
                 <<" pixels, decal changes "<<decals<<std::endl;
    }

    Bytes read(const Plane& src) {
        check(src.w==W && src.h==H && (src.fmt==122 || src.fmt==64 || src.fmt==37),"unexpected readback");
        d.Run([&](vk::CommandBuffer cb){
            d.Everything(cb);
            cb.copyImageToBuffer(src.image,General,final.Handle(),src.copy());
            d.Everything(cb);
        });
        return Bytes(final.As<u8>(),final.As<u8>()+W*H*4);
    }
    void decals(const json& f,const json& plan,dataset::Again& gpu) {
        const auto& late=f.at("late");
        const auto& input=late.at("inputs").at("after18b");
        const auto& ref=input.at("reference");
        const auto& cmds=ref.at("draws");
        const auto& snaps=late.at("snapshots");
        const auto& before=f.at("s16").at("snapshots").at("after760");
        check(ref.at("unread")==0 && (cmds.size()==4 || cmds.size()==5),"unsupported decal list");
        auto binding=[&](const json& cmd,unsigned slot)->const json& {
            auto& desc=library.at(cmd.at("program").get<u32>()).at("ps").at("images");
            for(size_t j=0;j<desc.size();j++)
                if(desc[j].at(2)==slot)return texture(input,cmd.at("ps").at("images").at(j));
            throw std::runtime_error("missing decal image role");
        };
        const auto& m=binding(cmds.at(2),32);
        const auto& a=binding(cmds.at(2),50);
        const auto& zread=texture(input,cmds.at(0).at("ps").at("images").at(0));
        check(zread.at("format")==130 && zread.at("parts").size()==2 &&
            zread.at("parts").at(1).at(0)==W*H*4,"missing previous stencil");
        const auto& temporal=late.at("inputs").at("after20").at("reference").at("draws").at(0);
        const auto& dsv=temporal.at("depth");
        const auto& pair=plan.at("roles").at("depth");
        const auto& previous=pair.at(pair.at(0).at(0)==dsv?0:1);
        check(previous.at(0)==dsv && previous.at(1)==zread.at("view"),"previous depth roles");
        check(read(aux)==bytes(a.at("piece")),"secondary fog colour");
        if(connected::Directory())matchedSecondary=changed(matchedAux,bytes(a.at("piece")),4);
        check(d.device.resetDescriptorPool(pool)==vk::Result::eSuccess,"decal descriptors");
        std::array<Buffer,2> vertices;
        std::vector<Command> draws;
        for(unsigned j=0;j<cmds.size();j++) {
            const auto& cmd=cmds.at(j);
            const auto& targets=cmd.at("targets");
            if(j<2){
                auto& v=cmd.at("vertex").at(0);
                check(v==json::array({true,v.at(1),64,0,16,109,0}) && cmd.at("depth")==dsv &&
                      targets.size()==1 && targets==cmds.at(0).at("targets") &&
                      library.at(cmd.at("program").get<u32>()).at("colors").at(0).at(1)==(1u<<j) &&
                      texture(input,cmd.at("ps").at("images").at(0))==zread,"late mask state");
                auto data=bytes(bufferPiece(input,v.at(1),v.at(2)));
                check(data.size()==64 && vertices[j].Make(d.vma,64,Buffer::For::Drawing),"mask vertices");
                std::memcpy(vertices[j].As<u8>(),data.data(),64);
                draws.push_back(bind(gpu,input,cmd,mask,nullptr,nullptr,0,false,Pass::Box));
            }else{
                check(binding(cmd,32)==m && binding(cmd,50)==a &&
                    binding(cmd,51).at("piece")==before.at(6).at("piece") &&
                    cmd.at("depth")==(j==4?previous.at(2):dsv) &&
                    targets.size()==(j==4?4:1) && targets.at(0)==late.at("targets").at("after18b"),
                    "decal role or depth mismatch");
                for(unsigned k=1;k<targets.size();k++)
                    check(targets.at(k)==before.at(k).at("view"),"decal attachment");
                draws.push_back(bind(gpu,input,cmd,scene,nullptr,nullptr,m.at("view"),false,Pass::Decal,a.at("view")));
            }
        }
        const auto pre=bytes(snaps.at("before18b").at(0).at("piece"));
        const auto goal=bytes(snaps.at("after18b").at(0).at("piece"));
        check(read(scene)==pre && pre!=goal,"no decal effect or wrong fog version");
        z.seed(d,bytes(zread.at("piece")));
        auto run=[&](bool omit){
            d.Run([&](vk::CommandBuffer cb){
                d.Everything(cb);
                for(unsigned j=0;j<draws.size() && j<4;j++) {
                    if(j>=2 && omit)continue;
                    const vk::RenderingAttachmentInfo target{.imageView=j<2?mask.view:scene.view,.imageLayout=General,
                        .loadOp=j?vk::AttachmentLoadOp::eLoad:vk::AttachmentLoadOp::eClear,
                        .storeOp=vk::AttachmentStoreOp::eStore,
                        .clearValue=vk::ClearValue{vk::ClearColorValue{std::array{1.f,1.f,1.f,1.f}}}};
                    const vk::RenderingAttachmentInfo zs{.imageView=z.view,.imageLayout=General,
                        .loadOp=vk::AttachmentLoadOp::eLoad,.storeOp=vk::AttachmentStoreOp::eStore};
                    cb.beginRendering({.renderArea={{0,0},{W,H}},.layerCount=1,.colorAttachmentCount=1,
                        .pColorAttachments=&target,.pDepthAttachment=&zs,.pStencilAttachment=&zs});
                    if(j<2)cb.bindVertexBuffers(0,vertices[j].Handle(),vk::DeviceSize(0));
                    draws[j].issue(cb);
                    cb.endRendering();d.Everything(cb);
                }
            });
            if(draws.size()==5 && !omit){
                // S18b changes from the read-only to the writable view of the same depth.
                for(unsigned k=0;k<3;k++)extra[k].seed(d,bytes(before.at(k+1).at("piece")));
                d.Run([&](vk::CommandBuffer cb){
                    std::array<vk::RenderingAttachmentInfo,4> targets{};
                    for(unsigned k=0;k<4;k++)targets[k]={.imageView=k?extra[k-1].view:scene.view,.imageLayout=General,
                        .loadOp=vk::AttachmentLoadOp::eLoad,.storeOp=vk::AttachmentStoreOp::eStore};
                    const vk::RenderingAttachmentInfo zs{.imageView=z.view,.imageLayout=General,
                        .loadOp=vk::AttachmentLoadOp::eLoad,.storeOp=vk::AttachmentStoreOp::eStore};
                    d.Everything(cb);
                    cb.beginRendering({.renderArea={{0,0},{W,H}},.layerCount=1,.colorAttachmentCount=4,
                        .pColorAttachments=targets.data(),.pDepthAttachment=&zs,.pStencilAttachment=&zs});
                    draws.back().issue(cb);
                    cb.endRendering();d.Everything(cb);
                });
            }
        };
        run(false);
        auto maskDelta=changed(read(mask),bytes(m.at("piece")),4);
        auto delta=changed(read(scene),goal,4);
        check(!maskDelta && !delta,"S18b mask "+std::to_string(maskDelta)+" colour "+std::to_string(delta));
        // Verify all material attachments against the views sampled by S20.
        const auto& t=late.at("inputs").at("after20");
        const auto& tp=library.at(temporal.at("program").get<u32>()).at("ps").at("images");
        for(unsigned k=0;k<3;k++){
            const unsigned slot=std::array{2u,8u,9u}[k];
            auto it=std::find_if(tp.begin(),tp.end(),[&](auto& p){return p.at(2)==slot;});
            check(it!=tp.end(),"missing temporal material");
            auto& tex=texture(t,temporal.at("ps").at("images").at(it-tp.begin()));
            const auto got=cmds.size()==5?read(extra[k]):bytes(before.at(k+1).at("piece"));
            check(got==bytes(tex.at("piece")),"late material mismatch "+std::to_string(k));
        }
        scene.seed(d,pre);z.seed(d,bytes(zread.at("piece")));
        run(true);
        check(read(scene)==pre && pre!=goal,"blind decal omission");
        run(false);
        check(read(scene)==goal && read(mask)==bytes(m.at("piece")),"decal repeat");
        if(connected::Directory()){
            auto draw=[&](){
                scene.seed(d,matchedFog);
                aux.seed(d,matchedAux);
                z.seed(d,bytes(zread.at("piece")));
                run(false);
                check(read(mask)==bytes(m.at("piece")),"carried mask");
                for(unsigned k=0;k<3 && cmds.size()==5;k++){
                    unsigned slot=std::array{2u,8u,9u}[k];
                    auto it=std::find_if(tp.begin(),tp.end(),[&](auto& p){return p.at(2)==slot;});
                    check(it!=tp.end(),"missing carried temporal input");
                    auto& tex=texture(t,temporal.at("ps").at("images").at(it-tp.begin()));
                    check(read(extra[k])==bytes(tex.at("piece")),"carried material differs");
                }
                return read(scene);
            };
            lit=draw();
            const auto& next=lit;
            check(draw()==next,"unstable carried late decals");
            const auto n=f.at("n").get<u64>();
            std::cout<<"Carry "<<n<<" raw "<<matchedInput<<" fog "<<matchedPrimary
                     <<" secondary "<<matchedSecondary<<" temporal input "<<changed(next,goal,4)<<std::endl;
        }
        std::cout<<"late mask and "<<cmds.size()-2<<" indexed draws exact, omission caught"<<std::endl;
    }

    // Reinitialise every writable attachment, including on the repeat.
    std::pair<Bytes,Bytes> render(const Bytes& initial,const std::vector<Command>& full,
                                 const std::vector<Command>& reduced,const Command& end,unsigned omit){
        scene.seed(d,initial);
        d.Run([&](vk::CommandBuffer cb){
            d.Everything(cb);
            cb.clearColorImage(low.image,General,vk::ClearColorValue{std::array<float,4>{0,0,0,1}},low.range);
            d.Everything(cb);
            auto layer=[&](const Plane& dst,const Plane& depth,std::span<const Command> draws){
                const vk::RenderingAttachmentInfo target{.imageView=dst.view,.imageLayout=General,
                    .loadOp=vk::AttachmentLoadOp::eLoad,.storeOp=vk::AttachmentStoreOp::eStore};
                const vk::RenderingAttachmentInfo zs{.imageView=depth.view,.imageLayout=General,
                    .loadOp=vk::AttachmentLoadOp::eLoad,.storeOp=vk::AttachmentStoreOp::eStore};
                cb.beginRendering({.renderArea={{0,0},{dst.w,dst.h}},.layerCount=1,.colorAttachmentCount=1,
                    .pColorAttachments=&target,.pDepthAttachment=&zs,.pStencilAttachment=&zs});
                for(auto& cmd:draws)cmd.issue(cb);
                cb.endRendering();d.Everything(cb);
            };
            if(omit!=1)layer(scene,z,full);
            if(omit!=2)layer(low,zlow,reduced);
            if(omit!=3)layer(scene,z,{&end,1});
            cb.copyImageToBuffer(low.image,General,small.Handle(),low.copy());
            cb.copyImageToBuffer(scene.image,General,final.Handle(),scene.copy());
            d.Everything(cb);
        });
        return {{final.As<u8>(),final.As<u8>()+W*H*4},{small.As<u8>(),small.As<u8>()+W*H*2}};
    }
    static u32 changed(const Bytes& a,const Bytes& b,u32 step){
        check(a.size()==b.size() && a.size()%step==0,"different extents");
        unsigned count=0;
        for(size_t k=0;k<a.size();k+=step)count+=std::memcmp(a.data()+k,b.data()+k,step)!=0;
        return count;
    }
    void frame(unsigned i,const json& plan,dataset::Again& gpu,const std::filesystem::path& output){
        auto& f=data.about.at("whole_frames").at(i);
        auto& late=f.at("late");
        auto& input=late.at("inputs").at("transparent21");
        auto& ref=input.at("reference");
        auto& draws=ref.at("draws");
        auto& full=plan.at("ties").at("full");
        auto& reduced=plan.at("ties").at("reduced");
        check(f.at("n")==i && input.at("n")==i && input.at("view")==late.at("view") &&
              plan.at("frame")==i && plan.at("camera")==input.at("view"),"mixed frames");
        check(!full.empty() && !reduced.empty() && draws.size()==full.size()+reduced.size()+2,
              "unaccounted draws "+std::to_string(draws.size())+" vs "+std::to_string(full.size()+reduced.size()+2));
        auto& reduce=draws.at(full.size());
        auto& composite=draws.back();
        check(reduce.at("submitted")==true && reduce.at("a").at(0)==3 &&
              reduce.at("instances")==1 && reduce.at("depth")!=0,"missing depth reduction");
        const auto& images=composite.at("ps").at("images");
        check(images.size()==3,"wrong composite bindings");
        const auto& roles=plan.at("roles");
        const auto& zpair=roles.at("depth");
        const auto& used=late.at("inputs").at("after20").at("reference").at("draws").at(0).at("depth");
        check(zpair.size()==2 && zpair[0][0]!=zpair[1][0] && zpair[0][1]!=zpair[1][1],"ambiguous depth roles");
        const auto prev=unsigned(zpair[0][0]!=used);
        check(zpair[prev][0]==used && zpair[1-prev][0]==f.at("s16").at("snapshots").at("after700").at(6).at("view")
              && reduce.at("depth")==roles.at("zlow_target")
              && reduce.at("ps").at("images").at(0).at(1)==zpair[prev][1],"wrong depth reduction");
        const json *lowColour=nullptr,*smallDepth=nullptr,*sourceDepth=nullptr;
        for(auto& image:images){
            const auto& t=texture(input,image);
            if(t.at("view")==zpair[prev][1])sourceDepth=&t;
            if(t.at("size").at(0)==W/2 && t.at("size").at(1)==H/2){
                if(t.at("format")==97)lowColour=&t;
                if(t.at("format")==130)smallDepth=&t;
            }
        }
        check(lowColour && smallDepth && sourceDepth && smallDepth->at("view")==roles.at("zlow_sample") &&
              lowColour->at("view")==roles.at("low_sample"),"missing composite inputs");
        check(zpair[1-prev][0]==composite.at("depth") &&
              smallDepth->at("parts").at(0).at(0)==0,"unpaired depth");
        // The two depth views can belong to different environments.
        // Match the attachment's own sampled view in the temporal inputs.
        auto& textures=late.at("inputs").at("after20").at("device").at("textures");
        auto it=std::find_if(textures.begin(),textures.end(),[&](const json& t){
            return t.at("view")==zpair[1-prev][1];
        });
        check(it!=textures.end() && it->at("format")==130 && it->at("parts").at(0).at(0)==0 &&
              it->at("size")==json::array({W,H,1,1}),"missing full depth");
        check(draws.at(full.size()+1).at("depth")==roles.at("zlow_attachment") &&
              ref.at("unread")==0,"missing depth or unread inputs");
        z.seed(d,bytes(it->at("piece")));
        zlow.seed(d,bytes(smallDepth->at("piece")));
        const u64 lowInput=lowColour->at("view");
        const auto& snaps=late.at("snapshots");
        auto snap=[&](const char* key){return bytes(snaps.at(key).at(0).at("piece"));};
        auto start=snap("after20"),goal=snap("transparent21"),lowGoal=bytes(lowColour->at("piece"));
        check(start==snap("items21") && start==snap("fullscreen21") && goal==snap("after21") &&
              goal==snap("before23") && goal!=start,"intervening draw or inert layer");
        const auto& dest=late.at("targets").at("transparent21");
        const auto& smallDest=draws.at(full.size()+1).at("targets").at(0);
        check(composite.at("targets").at(0)==dest && smallDest==roles.at("low_target") && smallDest!=dest,"target roles");
        auto build=[&](bool native){
            std::vector<Command> a,b;
            auto strips=[&](const json& list,bool isFull){
                auto& dests=isFull?a:b;
                for(auto& part:list){
                    auto& cmd=draws.at((isFull?0:full.size()+1)+dests.size());
                    check(cmd.at("targets").at(0)==(isFull?dest:smallDest) &&
                          cmd.at("depth")== (isFull?composite.at("depth"):roles.at("zlow_attachment")),"strip attachments");
                    dests.push_back(bind(gpu,input,cmd,isFull?scene:low,&part,&part.at(3),lowInput,native));
                }
            };
            strips(full,true);strips(reduced,false);
            auto end=bind(gpu,input,composite,scene,nullptr,&plan.at("composite"),lowInput,native);
            return std::tuple{a,b,end};
        };
        check(d.device.resetDescriptorPool(pool)==vk::Result::eSuccess,"descriptor pool");
        auto [first,second,triangle]=build(false);
        auto expected=render(start,first,second,triangle,0);
        auto a=changed(expected.first,goal,4),b=changed(expected.second,lowGoal,8);
        check(a==0 && b==0,"original S21 differs, scene "+std::to_string(a)+" reduced "+std::to_string(b));
        check(expected==render(start,first,second,triangle,0),"unstable reference");
        auto [ours,smaller,end]=build(true);
        auto candidate=render(start,ours,smaller,end,0);
        if(connected::Directory()){
            check(prior.size()==start.size(),"missing alternate temporal output");
            const auto a=render(prior,first,second,triangle,0);
            const auto b=render(prior,ours,smaller,end,0);
            check(a==b,"matched layer commands disagree");
            std::ofstream alt(output/("matched-"+std::to_string(i)),std::ios::binary);
            alt.write(reinterpret_cast<const char*>(a.first.data()),a.first.size());
            alt.close();
            check(bool(alt),"cannot save matched particle colour");
            std::cout<<"Matched layers "<<i<<" temporal "<<changed(prior,start,4)
                     <<" particles "<<changed(a.first,goal,4)<<std::endl;
        }
        check(candidate==expected,"native layer packets changed output");
        for(unsigned k=1;k<=3;k++){
            const auto bad=render(start,ours,smaller,end,k);
            if(bad!=candidate)++sensitive[k];
        }
        std::ofstream file(output/std::to_string(i),std::ios::binary);
        file.write(reinterpret_cast<const char*>(candidate.first.data()),candidate.first.size());
        file.close();
        check(bool(file),"cannot save colour");
        std::cout<<"interval "<<i<<" full "<<full.size()<<" reduced "<<reduced.size()
                 <<" exact, changed "<<changed(goal,start,4)<<" scene pixels"<<std::endl;
    }
    unsigned sensitive[4]{};
};
}
int main(int argc,char** argv) try {
    check(argc==4,"usage: layers DATASET PLANS OUT");
    Set set;
    check(set.Open(argv[1]).empty(),"open");
    std::ifstream plans(argv[2]);
    Replay replay(set);
    dataset::Again gpu(set,replay.c,64,replay.request);
    const auto count=set.about.at("whole_frames").size();
    const unsigned width=set.about.at("frames_a_burst"),bursts=set.about.at("bursts");
    if(connected::Directory())for(auto& x:set.about.at("whole_frames"))
        check(x.at("late").at("inputs").contains("after18a"),"no fog inputs for carry");
    check(count && width>=2 && count==width*bursts,"incomplete burst");
    final_test::Test temporal(set,replay.c,gpu);
    final_test::Test armA(set,replay.c,gpu),armB(set,replay.c,gpu);
    for(unsigned i=0;i<count;i++){
        // Temporal checks every byte against the very same after20 piece
        // used by both S21 branches and checks the prior history version.
        if(i%width==0){ temporal.last.reset(); temporal.history.clear(); }
        const auto& f=set.about.at("whole_frames").at(i);
        json plan;
        check(bool(plans>>plan),"missing particle plan");
        if(f.at("late").at("inputs").contains("after18a")){
            replay.apply(f,gpu);
            replay.decals(f,plan,gpu);
        }
        temporal.Temporal(f.at("late"));
        if(connected::Directory()){
            if(i%width==0)for(auto p:{&armA,&armB}){p->last.reset();p->history.clear();}
            replay.prior=armA.Temporal(f.at("late"),&replay.lit);
            check(replay.prior==armB.Temporal(f.at("late"),&replay.lit) && armA.history==armB.history,
                  "temporal replay not repeatable");
            check(armA.historyLinks==temporal.historyLinks && armB.historyLinks==temporal.historyLinks,
                  "short alternate history");
        }
        replay.frame(i,plan,gpu,argv[3]);
    }
    check(temporal.historyLinks+bursts==count,"lost history links");
    std::cout<<"Temporal "<<count<<" exact, history links "<<temporal.historyLinks<<std::endl;
    plans>>std::ws;
    check(plans.eof(),"unexpected plan");
    for(unsigned k=1;k<=3;k++){
        std::cout<<"control "<<k<<" sensitive "<<replay.sensitive[k]<<" / "<<count<<std::endl;
        check(replay.sensitive[k]>0,"blind omission");
    }
    check(!replay.d.validation,"Vulkan validation");
    std::cout<<"PASS S21 "<<count<<" pairs from temporal colour with imported depth and shader bindings"<<std::endl;
} catch(const std::exception& e){ std::cerr<<"FAIL "<<e.what()<<std::endl;return 1; }
