// SPDX-License-Identifier: GPL-2.0-or-later
// S16. First validate the recording with its own draws. Then use
// scene-planned ranges, state and bindings over the same private targets.
// GPU payloads and the sampler and shader catalogues are fixture inputs.
#include <iostream>
#include <set>
#include "scene_replay/dispatch.h"
#include "forward_scene.h"
#include "scene_replay/connected.h"
#include "geometry_live/forward_gpu.h"

namespace {
using namespace dataset;
using geometry::Published;
using headless::Vk;
using render::gpu::HostBuffer;
constexpr u32 W=320,H=180,N=W*H;
constexpr std::array<u32,7> formats{122,64,122,37,37,83,130};
constexpr auto stages=vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment;
void require(bool ok, const std::string& reason) {
    if (!ok) throw std::runtime_error(reason);
}

struct Targets {
    std::array<vk::Image,7> images;
    std::array<vk::RenderingAttachmentInfo,7> attachments;
    std::array<vk::BufferImageCopy,8> regions;
    HostBuffer upload, result;
    static constexpr u64 Size=29*N;
    void Init(headless::Device& d) {
        require(upload.Make(d.vma,Size,HostBuffer::For::Writing) && result.Make(d.vma,Size,HostBuffer::For::Reading),"target allocation");
        using A=vk::ImageAspectFlagBits;
        using U=vk::ImageUsageFlagBits;
        for (u32 i=0;i<7;++i) {
            const auto format=static_cast<vk::Format>(formats[i]);
            const auto aspects=i==6 ? A::eDepth|A::eStencil : vk::ImageAspectFlags{A::eColor};
            const vk::ImageSubresourceRange range{aspects,0,1,0,1};
            images[i]=d.MakeImage({.imageType=vk::ImageType::e2D,.format=format,.extent={W,H,1},.mipLevels=1,.arrayLayers=1,
                .samples=vk::SampleCountFlagBits::e1,.usage=U::eTransferDst|U::eTransferSrc|(i==6?U::eDepthStencilAttachment:U::eColorAttachment)});
            const auto view=Vk(d.device.createImageView({.image=images[i],.viewType=vk::ImageViewType::e2D,.format=format,.subresourceRange=range}));
            attachments[i]=vk::RenderingAttachmentInfo{.imageView=view,.imageLayout=vk::ImageLayout::eGeneral,
                .loadOp=vk::AttachmentLoadOp::eLoad,.storeOp=vk::AttachmentStoreOp::eStore};
            d.Run([&](vk::CommandBuffer cb){headless::Device::ToGeneral(cb,images[i],range);});
        }
        for (u32 i=0;i<8;++i) regions[i]=vk::BufferImageCopy{.bufferOffset=i*4*N,.imageSubresource={i==7?A::eStencil:i==6?A::eDepth:A::eColor,0,0,1},.imageExtent={W,H,1}};
    }
    void Begin(vk::CommandBuffer cb) {
        headless::Device::Everything(cb);
        for (u32 i=0;i<8;++i) cb.copyBufferToImage(upload.Handle(),images[std::min(i,6u)],vk::ImageLayout::eGeneral,regions[i]);
        headless::Device::Everything(cb);
        cb.beginRendering({.renderArea={{0,0},{W,H}},.layerCount=1,.colorAttachmentCount=6,.pColorAttachments=attachments.data(),
            .pDepthAttachment=&attachments[6],.pStencilAttachment=&attachments[6]});
    }
    void End(vk::CommandBuffer cb) {
        cb.endRendering();
        headless::Device::Everything(cb);
        for (u32 i=0;i<8;++i) cb.copyImageToBuffer(images[std::min(i,6u)],vk::ImageLayout::eGeneral,result.Handle(),regions[i]);
        headless::Device::Everything(cb);
    }
};
struct Program {
    vk::DescriptorSetLayout set;
    vk::PipelineLayout layout;
    vk::Pipeline pipeline;
};
struct Draw {
    Program program;
    vk::DescriptorSet set;
    vk::Buffer indices;
    u32 count,first,cull;
    bool dynamic{};
    std::vector<vk::Buffer> vertices;
    std::vector<vk::DeviceSize> offsets;
};
struct Replay {
    Set set;
    forward_scene::Plans plans;
    forward_scene::LeadingEvidence late;
    std::set<std::pair<u64,u64>> changed,unconfirmed;
    Content content;
    Again io{set,content,0,false};
    Targets targets;
    json library;
    std::map<std::pair<std::string,std::string>,std::vector<std::string>> modules;
    std::map<std::tuple<u32,u32,bool,std::vector<std::pair<u32,u32>>>,Program> programs;
    vk::DescriptorPool pool;
    bool request64{},leading{},planned{}; // planned selects the extra leading scene test
    geometry::live::Gpu backend;
    void Init(const char* path) {
        if(auto why=set.Open(path);!why.empty()) throw std::runtime_error(why);
        const auto text=[&](const char* name){return json::parse(set.Bytes(Set::Of(set.about.at(name).at("piece"))));};
        for(const auto& f:set.about.at("whole_frames")) if(f.contains("s16")) {
            require(f.at("s16").contains(leading?"leading_inputs":"inputs"),"no forward inputs in this recording");
        }
        library=text("library");
        if(planned) {
            for(const auto& p:library) {
                if(p.at("colors").size()!=6 || !p.contains("ps") ||
                   p.at("ps").at("hash")!="0000000033cc8957") continue;
                for(const auto& b:p.at("ps").at("buffers")) if(b.at(0)==2) {
                    const auto address=b.at(3).get<u64>();
                    require(b.at(4)==12288 && address && (!late.programAddress || address==late.programAddress),
                            "ambiguous program constant");
                    late.programAddress=address;
                }
            }
            require(late.programAddress!=0,"missing program constant");
        }
        if(!leading || planned) plans=forward_scene::Make(set,leading,planned?&late:nullptr);
        for(const auto& dispatch:set.whole) if(dispatch.program=="00000000775d0654") {
            const auto& frame=set.about.at("whole_frames").at(dispatch.whole.at("frame").get<u32>());
            const auto& b=dispatch.bindings.at(2);
            require(!b.written && b.bytes==192 && b.piece.valid() &&
                    lighting.emplace(frame.at("n").get<u64>(),set.Bytes(b.piece)).second,"missing or duplicate lighting input");
        }
        for (const auto& m:text("programs")) modules[{m.at(0),m.at(1)}].push_back(m.at(2));
        auto& d=content.d;
        d.Open(headless::Pick::Gpu,true,headless::Programs::Materials);
        auto p=d.gpu.getProperties2<vk::PhysicalDeviceProperties2,vk::PhysicalDeviceSubgroupSizeControlProperties>().get<vk::PhysicalDeviceSubgroupSizeControlProperties>();
        request64=p.minSubgroupSize<=64 && p.maxSubgroupSize>=64 && (p.requiredSubgroupSizeStages & stages)==stages;
        require(!backend.Make(d.device,request64),"forward GPU");
        require(request64 || (p.minSubgroupSize==64 && p.maxSubgroupSize==64),"requires wave64");
        targets.Init(d);
        using T=vk::DescriptorType;
        const std::array sizes{vk::DescriptorPoolSize{T::eStorageBuffer,1024},vk::DescriptorPoolSize{T::eSampledImage,1024},vk::DescriptorPoolSize{T::eSampler,1024}};
        pool=Vk(d.device.createDescriptorPool({.maxSets=64,.poolSizeCount=3,.pPoolSizes=sizes.data()}));
    }
    void CheckState(const json& state) {
        require(state.at("scissor")==json::array({0,0,W,H}) && state.at("viewport")==json::array({0,H,W,-int(H),0,1}) &&
                state.at("depth")==json::array({true,true,!leading,false,3,false}) && state.at("bias").at(0)==false &&
                state.at("discard")==false && state.at("clip_disabled")==false && state.at("stencil")==json::array({true,true,false}) &&
                state.at("front")==json::array({0,0,0,7}) && state.at("back")==state.at("front") && state.at("restart")==false &&
                state.at("color_enabled")==true && state.at("front_face")==1 && state.at("viewports")==1 && state.at("transform")==json::array({160,90,160,-90}),"unsupported state "+state.dump());
    }
    Program Native(u32 index) {
        if(!backend.Has(index)) {
            geometry::live::ProgramCode code;
            code.sorted_colour=!leading;
            code.leading_colour=leading;
            code.packed_vertices=leading && !library.at(index).at("attributes").empty();
            code.colour_formats.assign(formats.begin(),formats.begin()+6);
            code.depth_format=formats.back();
            code.depth_clamp=true;
            for(u32 i=0;i<2;++i) {
                const auto& desc=library.at(index).at(i?"ps":"vs");
                const auto& mod=modules.at({i?"pixel":"vertex",desc.at("hash")}).at(desc.at("module"));
                auto bytes=set.Bytes(Set::Of(mod));
                auto& words=i?code.pixel:code.vertex;
                require(bytes.size() && bytes.size()%4==0,"program bytes");
                words.resize(bytes.size()/4);
                std::memcpy(words.data(),bytes.data(),bytes.size());
                code.buffers[i]=desc.at("buffers").size();
                code.images[i]=desc.at("images").size();
                code.samplers[i]=desc.at("samplers").size();
            }
            require(!backend.AddProgram(index,code),"native S16 pipeline");
        }
        auto h=backend.Pipeline(index);
        return {h.set,h.layout,h.pipeline};
    }
    Program Pipeline(u32 index,u32 cull,bool wrong_blend,const json& streams) {
        std::vector<std::pair<u32,u32>> layout;
        for(const auto& v:streams) {
            require(leading && v.size()==7 && v.at(0)==true && v.at(6)==0 && v.at(4).get<u32>()>0,
                    "unsupported vertex stream");
            layout.emplace_back(v.at(4).get<u32>(),v.at(5).get<u32>());
        }
        auto [it,fresh]=programs.try_emplace({index,cull,wrong_blend,layout});
        if (!fresh) return it->second;
        const auto& p=library.at(index);
        require(p.at("attributes").size()==layout.size() && p.at("colors").size()==6 && p.at("depth_format")==130 &&
                p.at("topology")==4 && p.at("samples")==1 && p.at("polygon")==0 && !p.at("logic_op").get<bool>(),"unsupported pipeline");
        require(p.at("depth_clamp")==true && p.at("depth_clip")==true && p.at("negative_one_to_one")==false &&
                p.at("provoking_first")==true && p.at("indirect")==false && p.at("has_depth")==true && p.at("has_stencil")==true,
                "unexpected depth or primitive settings");
        auto dev=content.d.device;
        std::vector<vk::DescriptorSetLayoutBinding> bindings;
        std::array<vk::PipelineShaderStageCreateInfo,2> shaders;
        const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo wide{.requiredSubgroupSize=64};
        for(u32 i=0;i<2;++i) {
            const auto& desc=p.at(i?"vs":"ps");
            const auto flag=i?vk::ShaderStageFlagBits::eVertex:vk::ShaderStageFlagBits::eFragment;
            const auto& mod=modules.at({i?"vertex":"pixel",desc.at("hash")}).at(desc.at("module"));
            auto bytes=set.Bytes(Set::Of(mod));
            require(bytes.size() && bytes.size()%4==0 && desc.at("first_binding")==bindings.size(),"shader or binding base");
            auto shader=Vk(dev.createShaderModule({.codeSize=bytes.size(),.pCode=reinterpret_cast<const u32*>(bytes.data())}));
            shaders[i]=vk::PipelineShaderStageCreateInfo{.pNext=request64?&wide:nullptr,.stage=flag,.module=shader,.pName="main"};
            const auto add=[&](const char* name,vk::DescriptorType type){
                for (std::size_t n=0;n<desc.at(name).size();++n) bindings.emplace_back(vk::DescriptorSetLayoutBinding{static_cast<u32>(bindings.size()),type,1,flag});
            };
            add("buffers",vk::DescriptorType::eStorageBuffer);
            add("images",vk::DescriptorType::eSampledImage);
            add("samplers",vk::DescriptorType::eSampler);
        }
        auto& out=it->second;
        out.set=Vk(dev.createDescriptorSetLayout({.bindingCount=static_cast<u32>(bindings.size()),.pBindings=bindings.data()}));
        const vk::PushConstantRange push{.stageFlags=stages,.size=128};
        out.layout=Vk(dev.createPipelineLayout({.setLayoutCount=1,.pSetLayouts=&out.set,.pushConstantRangeCount=1,.pPushConstantRanges=&push}));
        std::array<vk::PipelineColorBlendAttachmentState,6> blend{};
        std::array<vk::Format,6> colours{};
        for(u32 i=0;i<6;++i) {
            const auto& b=p.at("colors").at(i);
            const bool alpha=!leading && i==0;
            require(b==json::array({formats[i],15,alpha,alpha?6:0,alpha?7:0,0,alpha?1:0,0,0}),"unexpected attachment or blend");
            colours[i]=static_cast<vk::Format>(formats[i]);
            blend[i]=vk::PipelineColorBlendAttachmentState{.blendEnable=b.at(2).get<bool>(),.srcColorBlendFactor=b.at(3),
                .dstColorBlendFactor=b.at(4),.colorBlendOp=b.at(5),.srcAlphaBlendFactor=b.at(6),.dstAlphaBlendFactor=b.at(7),
                .alphaBlendOp=b.at(8),.colorWriteMask=vk::ColorComponentFlags{b.at(1).get<u32>()}};
        }
        if (wrong_blend) blend[0].dstColorBlendFactor=vk::BlendFactor::eZero;
        const vk::PipelineColorBlendStateCreateInfo colour{.attachmentCount=6,.pAttachments=blend.data()};
        const vk::PipelineRenderingCreateInfo info{.colorAttachmentCount=6,.pColorAttachmentFormats=colours.data(),
            .depthAttachmentFormat=vk::Format::eD32SfloatS8Uint,.stencilAttachmentFormat=vk::Format::eD32SfloatS8Uint};
        std::vector<vk::VertexInputBindingDescription> vb;
        std::vector<vk::VertexInputAttributeDescription> va;
        for(u32 i=0;i<layout.size();++i) {
            const auto [stride,format]=layout.at(i);
            vb.push_back({i,stride,vk::VertexInputRate::eVertex});
            va.push_back({i,i,static_cast<vk::Format>(format),0});
        }
        const vk::PipelineVertexInputStateCreateInfo vertex{
            .vertexBindingDescriptionCount=u32(vb.size()),.pVertexBindingDescriptions=vb.data(),
            .vertexAttributeDescriptionCount=u32(va.size()),.pVertexAttributeDescriptions=va.data()};
        const vk::PipelineInputAssemblyStateCreateInfo assembly{.topology=vk::PrimitiveTopology::eTriangleList};
        const vk::Viewport viewport{0,H,W,-float(H),0,1};
        const vk::Rect2D rect{{0,0},{W,H}};
        const vk::PipelineViewportDepthClipControlCreateInfoEXT control{.negativeOneToOne=p.at("negative_one_to_one").get<bool>()};
        const vk::PipelineViewportStateCreateInfo vp{.pNext=&control,.viewportCount=1,.pViewports=&viewport,.scissorCount=1,.pScissors=&rect};
        const vk::PipelineRasterizationDepthClipStateCreateInfoEXT clip{.depthClipEnable=p.at("depth_clip").get<bool>()};
        const vk::PipelineRasterizationProvokingVertexStateCreateInfoEXT provoking{.pNext=&clip,.provokingVertexMode=p.at("provoking_first").get<bool>()?vk::ProvokingVertexModeEXT::eFirstVertex:vk::ProvokingVertexModeEXT::eLastVertex};
        const vk::PipelineRasterizationStateCreateInfo raster{.pNext=&provoking,.depthClampEnable=p.at("depth_clamp").get<bool>(),
            .cullMode=vk::CullModeFlags{cull},.frontFace=vk::FrontFace::eClockwise,.lineWidth=1};
        const vk::PipelineMultisampleStateCreateInfo ms{.rasterizationSamples=vk::SampleCountFlagBits::e1};
        const vk::StencilOpState keep{.compareOp=vk::CompareOp::eAlways,.compareMask=255,.writeMask=255};
        const vk::PipelineDepthStencilStateCreateInfo depth{.depthTestEnable=true,.depthWriteEnable=!leading,.depthCompareOp=vk::CompareOp::eLessOrEqual,
            .stencilTestEnable=true,.front=keep,.back=keep};
        out.pipeline=Vk(dev.createGraphicsPipeline({}, {.pNext=&info,.stageCount=2,.pStages=shaders.data(),.pVertexInputState=&vertex,.pInputAssemblyState=&assembly,
            .pViewportState=&vp,.pRasterizationState=&raster,.pMultisampleState=&ms,.pDepthStencilState=&depth,.pColorBlendState=&colour,.layout=out.layout}));
        for(auto& s:shaders) dev.destroyShaderModule(s.module);
        return out;
    }
    enum class Mode { Reference, Scene, PoisonInverses, BadBlend, ZeroFlat };
    std::map<u64,Published> lighting;
    std::map<replay::Name,std::unique_ptr<HostBuffer>> blocks,vertices;

    render::gpu::BufferBinding Upload(const Published& bytes, bool vertex=false) {
        require(!bytes.empty(),"empty scene constants");
        auto& b=(vertex?vertices:blocks)[replay::NameOf(bytes)];
        if(!b) {
            b=std::make_unique<HostBuffer>();
            require(b->Make(content.d.vma,bytes.size(),vertex?HostBuffer::For::Drawing:HostBuffer::For::Shaders),"constant allocation");
            std::memcpy(b->As<u8>(),bytes.data(),bytes.size());
        }
        return {b->Handle(),0,bytes.size()};
    }

    // One pair may have been compiled several times. Accept identical
    // descriptions only. Never choose by the position of a recorded draw.
    u32 Choose(const forward_scene::Section& p) const {
        std::optional<u32> choice;
        for(u32 i=0;i<library.size();++i) {
            const auto& q=library.at(i);
            if(q.at("colors").size()!=6 || !q.contains("ps")) continue;
            const auto hash=[&](const char* stage){return std::stoull(q.at(stage).at("hash").get<std::string>(),nullptr,16);};
            if(hash("vs")!=p.vertex || hash("ps")!=p.pixel) continue;
            require(!choice || q==library.at(*choice),"ambiguous program pair");
            choice=i;
        }
        require(choice.has_value(),"unknown forward shader pair "+std::to_string(p.vertex)+"/"+std::to_string(p.pixel));
        return *choice;
    }

    std::vector<Draw> Bind(const json& input,Mode mode) {
        const auto& ref=input.at("reference");
        const auto& device=input.at("device");
        const auto number=input.at("n").get<u64>();
        const bool scene=mode!=Mode::Reference;
        require(!leading || ((!scene || planned) && input.at("list")=="700"),"need leading references");
        const auto n=ref.at("draws").size();
        require(ref.at("unread")==0 && (leading ? n==15 && (!planned || plans.at(number).size()==n) : n==12 && plans.at(number).size()==n),"incomplete draw set");
        std::map<std::pair<u64,u64>,std::string> buffers;
        for(const auto& b:device.at("buffers")) {
            require(b.at(3)==true && b.at(2)!="" && buffers.emplace(
                std::pair{b.at(0).get<u64>(),b.at(1).get<u64>()},b.at(2).get<std::string>()).second,"missing or duplicate device buffer");
        }
        std::map<u64,json> images,samplers;
        for(const auto& x:device.at("textures"))
            require(x.at("piece")!="" && images.emplace(x.at("view").get<u64>(),x).second,"missing or duplicate texture");
        for(const auto& s:ref.at("samplers"))
            require(s.at(1).size()==14 && samplers.emplace(s.at(0).get<u64>(),s.at(1)).second,"missing or duplicate sampler");
        auto dev=content.d.device;
        Vk(dev.resetDescriptorPool(pool));
        std::vector<Draw> list;
        for(std::size_t k=0;k<n;++k) {
            const forward_scene::Section empty{};
            const auto& section=leading && !planned ? empty : plans.at(number).at(k);
            const auto& d=ref.at("draws").at(list.size());
            require(d.at("submitted")==true && d.at("kind")==0 && d.at("instances")==1 && d.at("first_vertex")==0 &&
                    d.at("index").at(6)==57 && (leading || d.at("vertex").empty()),"unknown draw");
            const auto& state=ref.at("states").at(d.at("state").get<u32>());
            const auto id=scene?Choose(section):d.at("program").get<u32>();
            const auto& prog=library.at(id);
            if(!leading || planned) require(section.vs==d.at("vs_object") && section.ps==d.at("ps_object") &&
                    prog==library.at(d.at("program").get<u32>()) && section.cull==state.at("cull") &&
                    section.first==d.at("a").at(1) && section.count==d.at("a").at(0),"plan and reference disagree "+std::to_string(k));
            Draw draw{};
            CheckState(state);
            draw.cull=scene?section.cull:state.at("cull").get<u32>();
            draw.dynamic=scene && mode!=Mode::BadBlend;
            json streams=json::array();
            if(scene && !prog.at("attributes").empty()) {
                require(planned && section.vertex==0x69e47a1d && section.pixel==0xdc052640,"unsupported vertex fetch");
                const auto& source=section.streams.at(0);
                for(const auto [offset,format]:{std::pair{0,106}, {12,38}, {20,38}, {24,103}})
                    streams.push_back({true,source.address,source.bytes,offset,32,format,0});
                require(streams==d.at("vertex"),"vertex stream differs from model");
            } else if(!scene) streams=d.at("vertex");
            draw.program=draw.dynamic?Native(id):Pipeline(id,draw.cull,mode==Mode::BadBlend,streams);
            draw.set=Vk(dev.allocateDescriptorSets({.descriptorPool=pool,.descriptorSetCount=1,.pSetLayouts=&draw.program.set})).front();
            const auto load=[&](const std::string& id,u64 length) {
                require(!id.empty() && length>0,"empty buffer");
                auto b=content.Buffer(set,Set::Of(id));
                require(b.bytes==length,"short buffer");
                return b;
            };
            const auto& idx=d.at("index");
            if(!leading || planned) require(idx.at(1)==section.index.address && idx.at(2)==section.index.bytes,"wrong index resource");
            const auto range=scene?std::pair{section.index.address,section.index.bytes}:
                std::pair{idx.at(1).get<u64>(),idx.at(2).get<u64>()};
            draw.indices=load(buffers.at(range),range.second).buffer;
            draw.count=scene?section.count:d.at("a").at(0).get<u32>();
            draw.first=scene?section.first:d.at("a").at(1).get<u32>();
            require(draw.count && (u64(draw.first)+draw.count)*2<=idx.at(2).get<u64>(),"draw outside indices");
            for(const auto& v:streams) {
                const auto bytes=v.at(2).get<u64>(),offset=v.at(3).get<u64>();
                require(offset<bytes,"vertex offset");
                auto data=set.Bytes(Set::Of(buffers.at({v.at(1),bytes})));
                require(data.size()==bytes,"vertex buffer truncated");
                draw.vertices.push_back(Upload(data,true).buffer);
                draw.offsets.push_back(offset);
            }
            u32 binding=0;
            const auto put=[&](vk::DescriptorType type,const vk::DescriptorBufferInfo* b,const vk::DescriptorImageInfo* i){
                dev.updateDescriptorSets(vk::WriteDescriptorSet{.dstSet=draw.set,.dstBinding=binding++,.descriptorCount=1,.descriptorType=type,.pImageInfo=i,.pBufferInfo=b},{});
            };
            for(const auto* name:{"ps","vs"}) {
                const auto& stage=d.at(name);
                const auto& schema=prog.at(name);
                for(const char* type:{"buffers","images","samplers"})
                    require(stage.at(type).size()==schema.at(type).size(),"binding count");
                u32 bufferSlot=0;
                for(const auto& b:stage.at("buffers")) {
                    const auto& declared=schema.at("buffers").at(bufferSlot++);
                    require(declared.at(6)==false,"buffer write");
                    render::gpu::BufferBinding value;
                    if(leading && declared==json::array({1,0,0,0,0,1,false})) {
                        require(b.at(0)=="flat" && b.at(3)==816,"unexpected flat buffer");
                        if(mode==Mode::ZeroFlat) value=content.Blank(b.at(3));
                        else if(!scene) value=load(b.at(4),b.at(3));
                        else {
                            // 33cc8957. PS slot 12 is renamed at upload. Its
                            // actual ring reservation is an external input,
                            // independent of the captured flat output.
                            require(name[0]=='p' && section.pixel==0x33cc8957 &&
                                schema.at("buffers").at(1).at(2)==12,"unexpected flat interface");
                            const u64 addr=stage.at("buffers").at(1).at(2);
                            const auto size=section.blocks.at(12).size();
                            require(addr && !(addr&15) && addr<(1ull<<48) && size==112,"set allocation");
                            Published data;
                            const auto& image=late.view28.at({number,section.material});
                            require(!forward_scene::FlatFields(data,image,addr+1,size) &&
                                    !forward_scene::FlatFields(data,image,addr,size-16) &&
                                    forward_scene::FlatFields(data,image,addr,size),"bad allocation accepted");
                            const auto oracle=set.Bytes(Set::Of(b.at(4)));
                            // 12..15 form dead table pointers. Do not retain
                            // host addresses in the private shader input.
                            require(oracle.size()==data.size() &&
                                !std::memcmp(data.data()+64*4,oracle.data()+64*4,32) &&
                                !std::memcmp(data.data()+200*4,oracle.data()+200*4,12),"wrong flat descriptor");
                            value=Upload(data);
                        }
                    } else if(leading && declared.at(0)==2) {
                        require(b.at(0)=="program" && b.at(3)==12288 && b.at(2)==declared.at(3) && b.at(3)==declared.at(4),"program constant");
                        if(scene) {
                            const auto& data=late.constants.at(number);
                            require(late.programAddress==b.at(2) && data==set.Bytes(Set::Of(b.at(4))),"program bytes differ");
                            value=Upload(data);
                        } else value=load(b.at(4),b.at(3));
                    } else if(declared.at(0)==1) {
                        // Only the recompiler's dummy ClipPlanes binding maps to NullBuffer.
                        require(b.at(0)=="none" && declared==json::array({1,0,0,0,0,6,false}),"unresolved binding");
                        value=content.Blank(256);
                    }
                    else if(!scene) {
                        if(b.at(0)=="view") value=load(buffers.at({b.at(2),b.at(3)}),b.at(3));
                        else value=load(b.at(4),b.at(3));
                    } else {
                        const u32 slot=declared.at(2);
                        if(declared.at(1)==1) {
                            const bool vertex=name[0]=='v';
                            const auto& src=(vertex?section.streams:section.sharedBuffers).at(slot);
                            require(b.at(0)=="view" && src.address==b.at(2) && src.bytes==b.at(3) &&
                                    (vertex || section.globals.at(slot)==b.at(1)),"buffer mismatch "+std::string(name)+" "+std::to_string(slot));
                            value=load(buffers.at({src.address,src.bytes}),src.bytes);
                        } else {
                            require(declared.at(1)==3 && b.at(0)=="constants","unexpected constant");
                            auto data=slot==6?lighting.at(number):section.blocks.at(slot);
                            const auto reference=set.Bytes(Set::Of(b.at(4)));
                            require(reference.size()==data.size(),"block length");
                            if(slot==0) {
                                using geometry::ViewBlock;
                                require(data.size()==sizeof(ViewBlock),"camera size");
                                // Match the G-buffer inverse control. No tolerances on images.
                                for(auto [lo,hi]:{std::pair{offsetof(ViewBlock,view_from_clip),offsetof(ViewBlock,eye)},
                                                 std::pair{offsetof(ViewBlock,previous_from_clip),sizeof(ViewBlock)}}) {
                                    if(mode==Mode::PoisonInverses) std::fill(data.begin()+lo,data.begin()+hi,0xff);
                                }
                                require(!std::memcmp(data.data(),reference.data(),offsetof(ViewBlock,view_from_clip)) &&
                                        !std::memcmp(data.data()+offsetof(ViewBlock,eye),reference.data()+offsetof(ViewBlock,eye),
                                            offsetof(ViewBlock,previous_from_clip)-offsetof(ViewBlock,eye)),"camera outside inverse matrices");
                            } else if(reference!=data) {
                                const auto key=std::pair{number,section.material};
                                require(planned && slot==2 && (section.pixel==0x324f4b2c || section.pixel==0xf4d41dd5),
                                        "unexpected constant change on draw "+std::to_string(k));
                                // The S16 draw follows both camera snapshots. Track
                                // identity and bytes, preserving the original plan.
                                const auto match=[&](const forward_scene::LateMaterial& sample) {
                                    return sample.constantBuffer==b.at(1) && sample.bytes==reference;
                                };
                                changed.insert(key);
                                const auto& pass=late.pass.at(key);
                                // The next stored frame after a gap is not a later observation
                                // of this interval. At every burst end keep unknown bytes OPEN.
                                const auto width=set.about.at("frames_a_burst").get<u64>();
                                require(width!=0,"empty camera burst");
                                const bool tail=(number+1)%width==0;
                                const auto next=late.publication.find({number+1,section.material});
                                if(!match(pass) && (tail || next==late.publication.end() || !match(next->second))) {
                                    require(pass.constantBuffer==b.at(1) && tail,
                                            "unexplained material buffer or contents at frame "+std::to_string(number)+
                                            " draw "+std::to_string(k)+" id "+std::to_string(section.material));
                                    unconfirmed.insert(key);
                                }
                            }
                            value=Upload(data);
                        }
                    }
                    const vk::DescriptorBufferInfo info{value.buffer,value.offset,value.bytes};
                    put(vk::DescriptorType::eStorageBuffer,&info,nullptr);
                }
                u32 slot=0;
                for(const auto& i:stage.at("images")) {
                    const auto& desc=schema.at("images").at(slot++);
                    require(desc.at(6)==false && desc.at(7)==1,"image write or array binding");
                    const auto view=scene?section.textures.at(desc.at(2)):i.at(1).get<u64>();
                    require(view && i.at(1)==view,"wrong sampled view");
                    auto x=images.at(view);
                    require(x.at("piece")!="" && !x.at("parts").empty(),"missing image");
                    x["as"]=desc.at(5);
                    x["written"]=false;
                    x["before"]=x.at("piece");
                    auto image=io.Bind(x);
                    require(bool(image.view),"missing image view");
                    const vk::DescriptorImageInfo info{{},image.view,vk::ImageLayout::eGeneral};
                    put(vk::DescriptorType::eSampledImage,nullptr,&info);
                }
                u32 samplerSlot=0;
                for(const auto& s:stage.at("samplers")) {
                    const auto& desc=schema.at("samplers").at(samplerSlot++);
                    const auto object=scene?section.samplers.at(desc.at(2)):s.get<u64>();
                    require(object && object==s,"wrong sampler");
                    const auto& sampler=samplers.at(object);
                    require(sampler.size()==14,"sampler data");
                    const vk::DescriptorImageInfo info{io.SamplerOf(sampler)};
                    put(vk::DescriptorType::eSampler,nullptr,&info);
                }
            }
            list.push_back(draw);
        }
        return list;
    }
    std::array<u32,8> Run(const json& s,const std::vector<Draw>& list,int omit=-1,const json* stale=nullptr,
                          const std::vector<u8>* incoming=nullptr) {
        std::vector<u8> expected;
        for(u32 i=0;i<7;++i) {
            const auto& a=(stale && i==0?*stale:s).at("snapshots").at(leading?"before700":"before760").at(i);
            const auto& b=s.at("snapshots").at(leading?"after700":"after760").at(i);
            const auto before=set.Bytes(Set::Of(a.at("piece"))),after=set.Bytes(Set::Of(b.at("piece")));
            require(a.at("format")==formats[i] && b.at("format")==formats[i] && before.size()==(i==6?5:4)*N &&
                    after.size()==before.size(),"target size or format");
            if (i==0 && incoming) {
                require(incoming->size()==before.size(),"bad incoming scene size");
                std::memcpy(targets.upload.As<u8>(),incoming->data(),incoming->size());
            } else std::memcpy(targets.upload.As<u8>()+4*i*N,before.data(),before.size());
            expected.insert(expected.end(),after.begin(),after.end());
        }
        content.d.Run([&](vk::CommandBuffer cb){
            targets.Begin(cb);
            if(!list.empty() && list.front().dynamic) {
                std::vector<geometry::live::SortedDraw> sorted;
                for(int i=0;i<int(list.size());++i) if(i!=omit) {
                    const auto& d=list.at(i);
                    sorted.push_back({{d.program.set,d.program.layout,d.program.pipeline},d.set,d.indices,0,d.count,d.first,d.cull});
                    if(!d.vertices.empty()) sorted.back().vertex=d.vertices.front();
                }
                geometry::live::EncodeSorted(cb,sorted,leading);
                targets.End(cb);
                return;
            }
            std::array<float,32> push{W/2.f,H/2.f,W/2.f,-H/2.f};
            for(int i=0;i<int(list.size());++i) if(i!=omit) {
                const auto& d=list.at(i);
                cb.bindPipeline(vk::PipelineBindPoint::eGraphics,d.program.pipeline);
                cb.bindDescriptorSets(vk::PipelineBindPoint::eGraphics,d.program.layout,0,d.set,{});
                cb.pushConstants(d.program.layout,stages,0,sizeof(push),push.data());
                if(!d.vertices.empty()) cb.bindVertexBuffers(0,d.vertices,d.offsets);
                cb.bindIndexBuffer(d.indices,0,vk::IndexType::eUint16);
                cb.drawIndexed(d.count,1,d.first,0,0);
            }
            targets.End(cb);
        });
        std::array<u32,8> delta{};
        for(u32 i=0;i<8;++i) for(u32 p=0;p<N;++p) {
            auto bytes=i==7?1u:4u;
            auto at=4*i*N+p*bytes;
            delta[i]+=std::memcmp(expected.data()+at,targets.result.As<u8>()+at,bytes)!=0;
        }
        return delta;
    }
    void Carry(const json& s,const json& input) {
        const auto n=s.at("n").get<u64>();
        auto a=connected::Read(n,leading?"scene-reference":"first-reference",1,N*4);
        auto b=connected::Read(n,leading?"scene-native":"first-native",1,N*4);
        require(a==b,"different scene inputs");
        auto draw=[&](const std::vector<Draw>& commands,const std::vector<u8>& in){
            const auto delta=Run(s,commands,-1,nullptr,&in);
            require(std::all_of(delta.begin()+1,delta.end(),[](auto v){return !v;}),
                    "scene carry changed other targets");
            const auto* start=targets.result.As<u8>();
            return std::pair{std::vector<u8>(start,start+N*4),delta[0]};
        };
        // Bind resets the descriptor pool. Finish each arm before binding the next.
        auto ref=draw(Bind(input,Mode::Reference),a);
        const auto plannedDraws=Bind(input,Mode::Scene);
        auto ours=draw(plannedDraws,b);
        require(ref==ours,"different forward colour with matched inputs");
        std::fill(b.begin(),b.end(),0);
        require(draw(plannedDraws,b).first!=ref.first,"inactive forward colour carry");
        connected::Write(n,leading?"first-reference":"second-reference",1,ref.first);
        connected::Write(n,leading?"first-native":"second-native",1,ours.first);
        std::cout<<"Matched S16 "<<(leading?"leading":"sorted")<<" "<<n
                 <<" raw colour pixels "<<ours.second<<std::endl;
    }
    void Check() {
        u32 count=0,exact=0,omitted=0,blend=0,stale=0,flatChanges=0;
        const json* prev=nullptr;
        std::set<u64> seen;
        for(auto& f:set.about.at("whole_frames")) if(f.contains("s16")) {
            const auto& s=f.at("s16");
            const auto& input=s.at(leading?"leading_inputs":"inputs");
            require(f.at("seen_to_the_end")==true && !s.contains("error") && !input.contains("error") &&
                    s.at("n")==f.at("n") && s.at("view")==f.at("s11").at("view") && input.at("n")==f.at("n") && input.at("view")==s.at("view") &&
                    seen.insert(f.at("n").get<u64>()).second,"unpaired frame");
            for(const auto& draw:input.at("reference").at("draws")) {
                const auto& before=s.at("snapshots").at(leading?"before700":"before760");
                for(u32 i=0;i<6;++i) require(draw.at("targets").at(i)==before.at(i).at("view"),"wrong colour target");
                require(draw.at("depth")==before.at(6).at("view"),"wrong depth target");
            }
            auto reference=Bind(input,Mode::Reference);
            auto oracle=Run(s,reference);
            if(oracle!=decltype(oracle){}) std::cerr<<"frame "<<f.at("n")<<" reference differences "<<json(oracle)<<std::endl;
            require(oracle==decltype(oracle){},"reference did not reproduce the original");
            if(leading) {
                if(planned) {
                    if(connected::Directory() && std::getenv("TLG_M5_FORWARD_CHAIN")) Carry(s,input);
                    reference=Bind(input,Mode::Scene);
                    const auto diff=Run(s,reference);
                    require(diff==oracle,"planned image differs "+json(diff).dump());
                }
                ++count;
                ++exact;
                for(int i=0;i<int(reference.size());++i) if(Run(s,reference,i)!=oracle) {++omitted;break;}
                if(prev && Run(s,reference,-1,prev)!=oracle) ++stale;
                if(planned && Run(s,Bind(input,Mode::ZeroFlat))!=oracle) ++flatChanges;
                prev=&s;
                continue;
            }
            if(connected::Directory() && std::getenv("TLG_M5_FORWARD_CHAIN")) Carry(s,input);
            auto list=Bind(input,Mode::Scene);
            auto delta=Run(s,list);
            std::cout<<"frame "<<f.at("n")<<" differences "<<json(delta)<<std::endl;
            ++count;
            if(delta==decltype(delta){}) {
                ++exact;
                for(int i=0;i<int(list.size());++i) if(Run(s,list,i)!=delta) {++omitted;break;}
                if(prev && Run(s,list,-1,prev)!=delta) ++stale;
                if(Run(s,Bind(input,Mode::BadBlend))!=delta) ++blend;
                require(Run(s,Bind(input,Mode::PoisonInverses))==delta,"camera inverse values affect S16");
            }
            prev=&s;
        }
        require(count==12 && exact==count,"incomplete or unequal pictures");
        if(leading) {
            std::cout<<"leading S16 reference "<<exact<<" frames, omitted "<<omitted<<", stale scene "<<stale<<std::endl;
            require(omitted==count && stale==count-1,"unseen controls");
            require(!content.d.validation,"Vulkan validation");
            if(planned) {
                std::cout<<"PASS S16 leading scene pixels only, zero-flat changes "<<flatChanges
                         <<", late materials "<<changed.size()<<", later bytes unconfirmed "<<unconfirmed.size()<<std::endl;
                for(auto [frame,material]:unconfirmed)
                    std::cout<<"OPEN later bytes for frame "<<frame<<" material "<<std::hex<<material<<std::dec<<std::endl;
            }
            else std::cout<<"PASS S16 leading reference only"<<std::endl;
            return;
        }
        require(omitted==count && blend==count && stale==count-1,"unseen controls");
        // Refuse gaps in the captured resources, even when skipping the
        // draw might happen to leave this particular picture unchanged.
        auto missing=prev->at("inputs");
        missing.at("device").at("textures").at(0)["piece"]="";
        bool caught=false;
        try { (void)Bind(missing,Mode::Scene); }
        catch(const std::runtime_error& e) { caught=std::string(e.what())=="missing or duplicate texture"; }
        require(caught,"missing texture was accepted");
        require(!content.d.validation,"Vulkan validation");
        std::cout<<"PASS S16 reference and private scene "<<exact<<" frames, omitted "<<omitted<<", wrong blend "<<blend<<", stale scene "<<stale<<std::endl;
    }
};
}
int main(int argc,char** argv) try {
    require(argc==2 || (argc==3 && (std::string_view(argv[2])=="--leading-reference" || std::string_view(argv[2])=="--leading-scene")),"expected dataset [--leading-reference|--leading-scene]");
    Replay replay;
    replay.leading=argc==3;
    replay.planned=replay.leading && std::string_view(argv[2])=="--leading-scene";
    replay.Init(argv[1]);
    replay.Check();
} catch(const std::exception& e) {
    std::cerr<<"FAIL forward draws: "<<e.what()<<std::endl;
    return 1;
}
