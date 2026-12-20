// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// Included by finish.h. Old recordings have the shader and white level,
// but not its post-filter source or display reference. They can test the
// command on a private AA result only. Never count that as a picture match.
namespace final_test {
inline render::gpu::BarrierBatch HdrGraph(const Target& display,u64 frame) {
    using namespace render;
    ResourceTable table({1,frame+1,1});
    const auto key=[](u32 slot){return Key{1,slot,1,Kind::Resource};};
    for(u32 i=0;i<4;i++){
        const bool output=i==3,image=i==0 || output;
        auto lease=std::make_shared<Backing>(Backing{i+1,0,image?Bytes:i==1?16u:256u,1});
        table.Set({key(i),1,1,lease,output?Readiness::Pending:Readiness::Ready,
            output?1u:0u,image,Provenance::Fixture,output?Owner::Scratch:Owner::Borrowed,
            image?W:0,image?H:0,output?64u:image?122u:0u,1,1});
    }
    std::array<PassDecl,2> passes{frame_passes::DeclareHdr(key(0),key(1),key(2),key(3)),
        PassDecl{"private HDR readback",{{key(3),Stage::Copy}}}};
    auto plan=PlanFrame(passes,table);
    need(ok(plan),"HDR scheduling");
    const auto& steps=std::get<FramePlan>(plan).steps;
    need(steps.size()==2 && steps[0].pass==0 && steps[1].pass==1 && !steps[1].before.empty(),"HDR dependency");
    gpu::BarrierBatch barriers;
    for(auto& barrier:steps[1].before)barriers.Add(barrier,[&](Key k){
        need(k==key(3),"unexpected HDR barrier");
        return gpu::Home{.image=display.image,.aspect=colour};
    });
    auto pending=*table.Find(key(0));
    pending.ready=Readiness::Pending;
    table.Set(pending);
    need(!ok(PlanFrame(passes,table)),"HDR accepted missing post-filter result");
    return barriers;
}

void Test::Hdr(const json& late){
    if(publishedWhite.empty()) {
        std::map<u64,u64> order;
        for(const auto& f:set.passes)if(f.line.at("pass")=="gbuffer")
            need(order.emplace(Set::Order(f.line,"memory_pass"),f.Number()).second,"duplicate camera moment");
        m4_test::SweepReader mem(set);
        for(const auto& [at,runs]:set.memory) {
            mem.add(runs);
            if(!order.contains(at))continue;
            const auto rd=mem.read<u64>(set.about.at("image_base").get<u64>()+0x0689eed8-0x01000000);
            need(mem.read<u8>(rd+0x18a51) && !mem.read<u64>(rd+0x8930) && mem.read<u32>(rd+0x3c8) &&
                 mem.read<u32>(mem.read<u64>(rd+0x18a70)+0x180)==16,"unsupported HDR camera");
            need(publishedWhite.emplace(order.at(at),mem.read<float>(rd+0x18a60)).second,"duplicate HDR publication");
        }
    }
    const u64 n=late.at("n");
    const auto plan=frame_passes::PlanHdr({{W,H,122},{W,H,64},1,2,publishedWhite.at(n),false});
    need(bool(plan),"HDR facts");
    const bool captured=set.about.value("effects_capture",false);
    // PS_ConvertHDR, PointClampSampler slot 0. No AA/upscale handover.
    const json point=json::array({0,0,0,2,2,2,0.0,false,1.0,0.0,15.99609375,false,0,0});
    vk::ImageView source=outputs[2].view;
    std::vector<u8> expected;
    unsigned id=~0u;
    for(unsigned i=0;i<library.size();++i) {
        auto& spec=library.at(i);
        if(!spec.contains("ps") || !spec.at("ps").is_object() ||
           spec.at("ps").at("hash")!="00000000d1884a19" || spec.at("vs").at("hash")!="000000001568d230")continue;
        need(id==~0u,"ambiguous HDR program");
        id=i;
    }
    need(id!=~0u,"HDR program missing");
    const auto& ps=library.at(id).at("ps");
    need(ps.at("buffers").size()==1 && ps.at("images").size()==1 && ps.at("samplers").size()==1 &&
         ps.at("images").at(0).at(2)==0 && ps.at("samplers").at(0).at(2)==0 &&
         library.at(id).at("vs").at("buffers").size()==1,"HDR descriptor layout");
    if(captured){
        const auto& steps=late.at("steps");
        need(steps.size()>=6,"missing HDR samples");
        unsigned j=steps.size()-6;
        for(auto name:{"before26","hdrScene","ui28","hdrRead","hdrBefore","hdrAfter"})
            need(steps.at(j++)==name,"HDR handover order");
        const auto snapshot=[&](const char* name,unsigned format)->const json&{
            const auto& samples=late.at("snapshots").at(name);
            const auto& image=samples.at(0);
            need(samples.size()==1 && image.at("view")==late.at("targets").at(name) &&
                 image.at("format")==format && image.at("size")==json::array({W,H,1,1}) &&
                 set.Bytes(Set::Of(image.at("piece"))).size()==Bytes,"HDR image missing or unsupported");
            return image;
        };
        auto& post=snapshot("hdrScene",122);
        auto& read=snapshot("hdrRead",122);
        // The display image is the console's A2R10G10B10 (58). The game draws it through an A2B10G10R10 view (64) with the
        // swap in the shader's outputs (native_vkb_objects.cpp, format 101), so the pipeline and the private target stay 64
        // and the raw words are compared. The first reference capture (m4ref1) showed 58 here; 64 was an assumption.
        auto& before=snapshot("hdrBefore",58);
        auto& after=snapshot("hdrAfter",58);
        need(post.at("view")==read.at("view") && post.at("piece")==read.at("piece") &&
             before.at("view")==after.at("view") && after.at("piece")!=before.at("piece"),"HDR source changed or output unobserved");
        const auto& a=late.at("inputs").at("hdrAfter");
        const auto& ref=a.at("reference");
        need(!a.contains("error") && a.at("view")==late.at("view") && a.at("n")==n && ref.at("unread")==0 &&
             ref.at("draws").size()==1,"HDR draw pairing");
        const auto& d=ref.at("draws").at(0);
        const auto& state=ref.at("states").at(d.at("state").get<unsigned>());
        const auto& pixel=d.at("ps");
        need(d.at("program")==id && d.at("submitted")==true && d.at("kind")==1 && d.at("a").at(0)==3 &&
             d.at("first_vertex")==0 && d.at("instances")==1 && d.at("depth")==0 &&
             d.at("targets")==json::array({after.at("view")}) && state.at("viewport")==json::array({0,H,W,-int(H),0,1}) &&
             state.at("scissor")==json::array({0,0,W,H}) && state.at("color_enabled")==true &&
             pixel.at("images").at(0).at(1)==read.at("view"),"HDR draw differs");
        auto data=set.Bytes(Set::Of(pixel.at("buffers").at(0).at(4)));
        need(data.size()==16 && !std::memcmp(data.data(),plan->constants.data(),16),"HDR white level changed");
        const auto& samplers=ref.at("samplers");
        need(std::ranges::any_of(samplers,[&](const auto& pair){
            return pair.at(0)==pixel.at("samplers").at(0) && pair.at(1)==point;
        }),"different HDR sampler");
        auto x=a.at("device").at("textures").at(0);
        need(x.at("view")==read.at("view") && x.at("piece")==read.at("piece"),"HDR bound resource differs");
        x["before"]=x.at("piece");x["written"]=false;x["as"]=ps.at("images").at(0).at(5);
        source=io.Bind(x).view;
        expected=set.Bytes(Set::Of(after.at("piece")));
    }
    need(bool(source),"missing HDR source");
    const auto barriers=HdrGraph(display,n);
    const auto p=Program(id,plan->draw);
    auto dev=c.d.device;
    need(dev.resetDescriptorPool(pool)==vk::Result::eSuccess,"HDR descriptors");
    const auto ds=Vk(dev.allocateDescriptorSets({.descriptorPool=pool,.descriptorSetCount=1,.pSetLayouts=&p.desc})).at(0);
    const auto clip=c.Blank(256);
    const vk::DescriptorBufferInfo white{constants.Handle(),0,16},blank{clip.buffer,clip.offset,clip.bytes};
    const vk::DescriptorImageInfo image{{},source,general},sampler{io.SamplerOf(point)};
    using D=vk::DescriptorType;
    const auto put=[&](unsigned binding,D type,const vk::DescriptorBufferInfo* buffer,const vk::DescriptorImageInfo* view){
        const vk::WriteDescriptorSet w{.dstSet=ds,.dstBinding=binding,.descriptorCount=1,.descriptorType=type,.pImageInfo=view,.pBufferInfo=buffer};
        dev.updateDescriptorSets(w,{});
    };
    put(0,D::eStorageBuffer,&white,nullptr);put(1,D::eSampledImage,nullptr,&image);
    put(2,D::eSampler,nullptr,&sampler);put(3,D::eStorageBuffer,&blank,nullptr);
    auto renderOne=[&](float value){
        const std::array block{value,0.f,0.f,0.f};
        std::memcpy(constants.As<u8>(),block.data(),16);
        c.d.Run([&](vk::CommandBuffer cb){
            const vk::RenderingAttachmentInfo target{.imageView=display.view,.imageLayout=general,
                .loadOp=vk::AttachmentLoadOp::eClear,.storeOp=vk::AttachmentStoreOp::eStore};
            c.d.Everything(cb);
            cb.beginRendering({.renderArea={{0,0},{W,H}},.layerCount=1,.colorAttachmentCount=1,.pColorAttachments=&target});
            const std::array<float,32> push{W/2.f,H/2.f,W/2.f,-H/2.f};
            cb.bindPipeline(vk::PipelineBindPoint::eGraphics,p.pipe);
            cb.bindDescriptorSets(vk::PipelineBindPoint::eGraphics,p.layout,0,ds,{});
            cb.pushConstants(p.layout,stages,0,sizeof(push),push.data());
            cb.draw(3,1,0,0);
            cb.endRendering();
            barriers.Record(cb);
            const vk::BufferImageCopy copy{.imageSubresource={colour,0,0,1},.imageExtent={W,H,1}};
            cb.copyImageToBuffer(display.image,general,result.Handle(),copy);
            c.d.Everything(cb);
        });
        return std::vector<u8>(result.As<u8>(),result.As<u8>()+Bytes);
    };
    const auto correct=renderOne(plan->constants[0]);
    need(correct!=renderOne(plan->constants[0]*0.5f),"HDR white control invisible");
    need(correct==renderOne(plan->constants[0]),"HDR repeat differs");
    ++hdrTrials;
    if(captured){
        need(correct==expected,"HDR conversion differs from game");
        ++hdrMatched;
    }
}
} // namespace final_test
