// SPDX-License-Identifier: GPL-2.0-or-later
// Included by own.cpp in Core::GeometryOwn. Only private S16 comparisons.
// The original draw list and its context remain the game's throughout.
bool ForwardColourOn() {
    static const bool enabled=[]{
        const char* mode=std::getenv("TLG_FORWARD_COLOUR");
        return mode && std::strcmp(mode,"check")==0 && ForwardMode()!=0;
    }();
    return enabled;
}
namespace {
constexpr std::array<u32,7> SortedFormats{122,64,122,37,37,83,130};
struct SortedPrograms {
    std::mutex mutex;
    std::map<ProgramName,Program> source;
    std::set<ProgramName> ambiguous;
    std::map<ProgramName,Gpu::Handles> pipelines;
    Gpu gpu;
    bool opened{};
    std::optional<Gpu::Handles> Pipeline(ProgramName name,const Program& p) {
        if(auto it=pipelines.find(name);it!=pipelines.end()) return it->second;
        auto& d=Vkb::Device::Instance();
        if (!opened) {
            if (gpu.Make(d.GetDevice(),d.IsSubgroupSize64Supported())) return {};
            opened=true;
        }
        ProgramCode code{.vertex=p.vertex.spirv,.pixel=p.pixel.spirv,.colour_formats=p.colour_formats,
            .depth_format=p.depth_format,.depth_clamp=p.depth_clamp,.depth_clip=p.depth_clip,
            .negative_one_to_one=p.negative_one_to_one,.provoking_first=p.provoking_first,.sorted_colour=true};
        for(u32 i=0;i<2;++i) {
            auto& stage=i?p.pixel:p.vertex;
            code.buffers[i]=stage.buffers.size();
            code.images[i]=stage.images.size();
            code.samplers[i]=stage.samplers.size();
        }
        const u32 id=pipelines.size()+1;
        if (gpu.AddProgram(id,code)) return {};
        return pipelines.emplace(name,gpu.Pipeline(id)).first->second;
    }
};
SortedPrograms& SortedLibrary() { static auto* s=new SortedPrograms;return *s; }
}
void KeepForward(Program&& p) {
    if(p.instanced || !p.depth_clamp || !p.depth_clip || p.negative_one_to_one || !p.provoking_first ||
       p.depth_format!=SortedFormats.back() || p.colour_formats.size()!=6 ||
       !std::equal(p.colour_formats.begin(),p.colour_formats.end(),SortedFormats.begin()) ||
       p.pixel.spirv.empty() || p.vertex.spirv.empty()) return;
    const ProgramName name{u32(p.vertex.hash),u32(p.pixel.hash)};
    if(!((name.vertex==0x758fcfb2 && name.pixel==0xb3dcc236) ||
        (name.vertex==0x625ce577 && (name.pixel==0x8e659e11 || name.pixel==0x0c61141f)))) return;
    auto& lib=SortedLibrary();
    std::lock_guard lock(lib.mutex);
    auto [it,added]=lib.source.try_emplace(name,std::move(p));
    if(!added) {
        const auto same=[](const Program::Stage& a,const Program::Stage& b) {
            return a.hash==b.hash && a.spirv==b.spirv && a.samplers==b.samplers && a.images==b.images &&
                   a.image_types==b.image_types && a.buffers==b.buffers;
        };
        if(!same(it->second.vertex,p.vertex) || !same(it->second.pixel,p.pixel)) lib.ambiguous.insert(name);
    } else std::fprintf(stderr,"S16 kept %08x/%08x\n",name.vertex,name.pixel);
}
namespace {
struct ColourJob {
    static constexpr u64 pixels=320*180, size=29*pixels;
    std::array<vk::Image,7> original{},copy{};
    std::array<vk::ImageView,7> view{};
    std::array<VmaAllocation,7> allocations{};
    std::vector<VStream::Use> uses;
    std::vector<SortedDraw> draws;
    std::shared_ptr<const void> pins;
    HostBuffer read,blocks;
    vk::DescriptorPool pool;
    std::atomic<u64> done{};
    ~ColourJob() {
        auto& d=Vkb::Device::Instance();
        if(pool) d.GetDevice().destroyDescriptorPool(pool);
        for(u32 i=0;i<7;++i) {
            if(view[i]) d.GetDevice().destroyImageView(view[i]);
            if(copy[i]) vmaDestroyImage(d.GetAllocator(),static_cast<VkImage>(copy[i]),allocations[i]);
        }
    }
    static vk::ImageSubresourceRange Range(u32 i) {
        return {AspectOf(i==6?DepthTarget:0),0,1,0,1};
    }
    bool Make(u32 count) {
        auto& d=Vkb::Device::Instance();
        if (!read.Make(d.GetAllocator(),3*size,HostBuffer::For::Reading) ||
            !blocks.Make(d.GetAllocator(),count*16384,HostBuffer::For::Shaders)) return false;
        using T=vk::DescriptorType;
        const std::array sizes{vk::DescriptorPoolSize{T::eStorageBuffer,count*64},
            vk::DescriptorPoolSize{T::eSampledImage,count*64},vk::DescriptorPoolSize{T::eSampler,count*32}};
        auto made=d.GetDevice().createDescriptorPool({.maxSets=count,.poolSizeCount=3,.pPoolSizes=sizes.data()});
        if(made.result!=vk::Result::eSuccess) return false;
        pool=made.value;
        using U=vk::ImageUsageFlagBits;
        for(u32 i=0;i<7;++i) {
            const vk::ImageCreateInfo ci{.imageType=vk::ImageType::e2D,.format=vk::Format(SortedFormats[i]),
                .extent={320,180,1},.mipLevels=1,.arrayLayers=1,.samples=vk::SampleCountFlagBits::e1,
                .usage=U::eTransferDst|U::eTransferSrc|(i==6?U::eDepthStencilAttachment:U::eColorAttachment)};
            VkImage image{};
            VmaAllocationCreateInfo alloc{};
            alloc.usage=VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
            if(vmaCreateImage(d.GetAllocator(),reinterpret_cast<const VkImageCreateInfo*>(&ci),&alloc,&image,&allocations[i],nullptr)!=VK_SUCCESS) return false;
            copy[i]=image;
            auto madeView=d.GetDevice().createImageView({.image=copy[i],.viewType=vk::ImageViewType::e2D,
                .format=ci.format,.subresourceRange=Range(i)});
            if(madeView.result!=vk::Result::eSuccess) return false;
            view[i]=madeView.value;
        }
        return true;
    }
    void Read(vk::CommandBuffer cb,u32 version) {
        for(u32 i=0;i<8;++i) {
            using A=vk::ImageAspectFlagBits;
            auto plane=i<6?A::eColor:i==6?A::eDepth:A::eStencil;
            const auto& images=version==1?copy:original;
            cb.copyImageToBuffer(images[std::min(i,6u)],vk::ImageLayout::eGeneral,read.Handle(),
                vk::BufferImageCopy{.bufferOffset=version*size+i*4*pixels,
                    .imageSubresource={plane,0,0,1},.imageExtent={320,180,1}});
        }
    }
    void Encode(vk::CommandBuffer cb) {
        VStream::BreakPass(cb);
        VStream::Hazard(cb,uses,VStream::Agent::Transfer);
        std::array<vk::ImageMemoryBarrier2,7> barriers;
        for(u32 i=0;i<7;++i) barriers[i]=vk::ImageMemoryBarrier2{
            .srcStageMask=vk::PipelineStageFlagBits2::eAllCommands,.dstStageMask=vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask=vk::AccessFlagBits2::eMemoryWrite,.oldLayout=vk::ImageLayout::eUndefined,
            .newLayout=vk::ImageLayout::eGeneral,.srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,.image=copy[i],.subresourceRange=Range(i)};
        cb.pipelineBarrier2({.imageMemoryBarrierCount=7,.pImageMemoryBarriers=barriers.data()});
        Everything(cb);
        for(u32 i=0;i<7;++i) CopyImage(cb,original[i],Range(i),copy[i],i==6?DepthTarget:0,320,180);
        Read(cb,0);
        Everything(cb);
        VStream::Hazard(cb,uses,VStream::Agent::Graphics);
        std::array<vk::RenderingAttachmentInfo,7> targets;
        for(u32 i=0;i<7;++i) targets[i]=vk::RenderingAttachmentInfo{.imageView=view[i],.imageLayout=vk::ImageLayout::eGeneral,
            .loadOp=vk::AttachmentLoadOp::eLoad,.storeOp=vk::AttachmentStoreOp::eStore};
        const vk::Rect2D area{{0,0},{320,180}};
        cb.beginRendering({.renderArea=area,.layerCount=1,.colorAttachmentCount=6,.pColorAttachments=targets.data(),
            .pDepthAttachment=&targets[6],.pStencilAttachment=&targets[6]});
        EncodeSorted(cb,draws);
        cb.endRendering();
        Vkb::Graphics::ForgetDrawState();
        Everything(cb);
        Read(cb,1);
        Everything(cb);
    }
};
thread_local std::shared_ptr<ColourJob> colourCompare;
thread_local std::vector<std::shared_ptr<ColourJob>> pendingColour;
thread_local u32 colourChecked{},colourWrong{},colourVisible{},colourRefused{};
void PollColour() {
    const auto reached=VStream::CompletedValue();
    std::erase_if(pendingColour,[&](const auto& job) {
        const auto v=job->done.load();
        if(!v || v>reached) return false;
        const auto* start=job->read.template As<u8>();
        const auto* ours=start+ColourJob::size;
        const auto* game=ours+ColourJob::size;
        const bool changed=std::memcmp(start,game,ColourJob::size)!=0;
        const bool wrong=std::memcmp(ours,game,ColourJob::size)!=0;
        ++colourChecked;
        colourWrong+=wrong;
        colourVisible+=changed;
        std::fprintf(stderr,"S16 compared=%u wrong=%u visible=%u draws=%zu",colourChecked,colourWrong,colourVisible,job->draws.size());
        if(wrong) {
            for(u32 i=0;i<8;++i) {
                u32 diff=0;
                for(u64 j=0;j<ColourJob::pixels;++j) {
                    const auto off=i*4*ColourJob::pixels+j*(i==7?1:4);
                    diff+=std::memcmp(ours+off,game+off,i==7?1:4)!=0;
                }
                std::fprintf(stderr," p%u=%u",i,diff);
            }
        }
        std::fprintf(stderr,"\n");
        return true;
    });
}
} // namespace
void BeginForwardColour(u64 rd,u64 camera,u64 env) {
    using NativeGuest::R;
    PollColour();
    auto plan=std::exchange(colourPlan,{});
    if (pendingColour.size()>=2 || colourChecked+pendingColour.size()>=24 ||
        !LightingOwn::GraphOn() || LightingOwn::GraphMode()!=2 || Vkb::Aa::On()) return;
    const auto refuse=[](const char* why,u64 slot=0) {
        ++colourRefused;
        if(colourRefused<12 || colourRefused%60==0)
            std::fprintf(stderr,"S16 refused %s %llx\n",why,static_cast<unsigned long long>(slot));
    };
    if (!plan || plan->empty() || plan->size()>64 || !env || !camera || camera!=colourCamera) return refuse("scene");
    std::array<u64,7> ids{};
    forward_scene::Section shared;
    bool complete=false;
    if (!Guarded([&]{
        if (R<u64>(rd+0x8930) || R<u32>(camera+0x768)!=plan->size()) return;
        const u64 ctx=R<u64>(rd+0x2d8);
        if (!ctx || R<u32>(ctx+0x4484)!=6) return;
        for(u32 i=0;i<7;++i) {
            const u64 obj=R<u64>(ctx+(i==6?0x44d0:0x4488+8*i));
            if(!obj || !(ids[i]=R<u64>(obj+0x10))) return;
        }
        forward_scene::Globals(rd,camera,env,shared);
        const auto light=R<u64>(rd+0x3240);
        if(!light || R<u32>(light+0x180)!=192) return;
        const auto addr=u64(R<u32>(light+0x60)) | (u64(R<u32>(light+0x64)&255)<<32);
        if(!addr) return;
        shared.blocks[6].resize(192);
        std::memcpy(shared.blocks[6].data(),reinterpret_cast<const void*>(addr),192);
        complete=true;
    }) || !complete) return refuse("publication");
    auto& lib=SortedLibrary();
    // The registry only grows. Keep the immutable entries, never hold
    // its mutex over device resource lookups or sampler construction.
    std::map<ProgramName,std::pair<const Program*,Gpu::Handles>> selected;
    std::unique_lock lock(lib.mutex);
    for(const auto& part:*plan) {
        ProgramName name{part.vertex,part.pixel};
        if(!lib.source.contains(name) || lib.ambiguous.contains(name))
            return refuse("program",u64(name.vertex)<<32|name.pixel);
        if(selected.contains(name)) continue;
        const auto& p=lib.source.at(name);
        auto h=lib.Pipeline(name,p);
        if(!h) return refuse("pipeline");
        selected.emplace(name,std::pair{&p,*h});
    }
    lock.unlock();
    auto j=std::make_shared<ColourJob>();
    std::vector<Vkb::DeviceBorrow> refs;
    auto observe=[&](Vkb::ContentAsk ask,vk::ImageView v={}) {
        Vkb::ContentFacts c{};
        Vkb::PeekContents({&ask,1},{&c,1});
        if(c.handle) refs.push_back({ask,c,v});
        return c;
    };
    std::set<vk::Image> outputs;
    for(u32 i=0;i<7;++i) {
        Vkb::ViewImage image;
        Vkb::Attachment a;
        const auto format=vk::Format(SortedFormats[i]);
        if(!Vkb::ViewImageFor(ids[i],image) || image.width!=320 || image.height!=180 ||
            image.range.baseMipLevel || image.range.baseArrayLayer || image.samples!=1 ||
            image.format!=format || image.has_stencil!=(i==6) ||
            !Vkb::AttachmentFor(ids[i],format,{},a) || !a.image || a.image!=image.image ||
            !outputs.insert(a.image).second ||
            observe({.view=ids[i]},a.view).handle!=reinterpret_cast<u64>(static_cast<VkImage>(a.image)))
            return refuse("target",i);
        j->original[i]=a.image;
        j->uses.push_back(VStream::ImageUse(a.image,false));
    }
    if(!j->Make(plan->size())) return refuse("allocation");
    u64 cursor=0;
    const auto align=S().alignment;
    auto& device=Vkb::Device::Instance();
    const auto dev=device.GetDevice();
    const auto resolve=[&](const shadow::live::BufferFact& b,bool index,vk::DescriptorBufferInfo& data) {
        Vkb::BufferWindow w;
        if(!b.address || !b.bytes || !Vkb::FindBuffer(b.address,b.bytes,w) || !w.buffer) return false;
        const auto c=observe({b.address,b.bytes});
        const u64 handle=reinterpret_cast<u64>(static_cast<VkBuffer>(w.buffer));
        // A host-import window is not a retained version. All 768 sampled
        // buffer ranges in m4s16inputs had device owners. Require one here.
        if(!c.there || c.handle!=handle || c.offset!=w.offset || w.offset%(index?2:align)) return false;
        j->uses.push_back(VStream::BufferUse(w.buffer,w.offset,b.bytes,false));
        data=vk::DescriptorBufferInfo{w.buffer,w.offset,b.bytes};
        return true;
    };
    const auto look=Vkb::Aa::LookFor(63);
    for(auto& part:*plan) {
        forward_scene::Attach(part,shared);
        part.blocks[6]=shared.blocks.at(6);
        const ProgramName name{part.vertex,part.pixel};
        const auto& p=*selected.at(name).first;
        const auto* pipeline=&selected.at(name).second;
        auto sets=dev.allocateDescriptorSets({.descriptorPool=j->pool,.descriptorSetCount=1,.pSetLayouts=&pipeline->set});
        if(sets.result!=vk::Result::eSuccess) return refuse("set");
        const auto set=sets.value.front();
        vk::DescriptorBufferInfo index;
        if(!part.count || (u64(part.first)+part.count)*2>part.index.bytes || !resolve(part.index,true,index))
            return refuse("index",part.index.address);
        j->draws.push_back({*pipeline,set,index.buffer,index.offset,part.count,part.first,part.cull});
        u32 binding=0;
        const auto put=[&](vk::DescriptorType type,const vk::DescriptorBufferInfo* b,const vk::DescriptorImageInfo* i) {
            dev.updateDescriptorSets(vk::WriteDescriptorSet{.dstSet=set,.dstBinding=binding++,
                .descriptorCount=1,.descriptorType=type,.pImageInfo=i,.pBufferInfo=b},{});
        };
        for(auto* stage:{&p.pixel,&p.vertex}) {
            for(auto [kind,slot]:stage->buffers) {
                vk::DescriptorBufferInfo info;
                if(kind==Program::Reads::Stream) {
                    auto& streams=stage==&p.vertex?part.streams:part.sharedBuffers;
                    if(!streams.contains(slot) || !resolve(streams.at(slot),false,info)) return refuse("stream",slot);
                } else {
                    if(kind==Program::Reads::Constants && !part.blocks.contains(slot)) return refuse("constant",slot);
                    const auto* block=kind==Program::Reads::Constants?&part.blocks.at(slot):nullptr;
                    const u64 bytes=block?block->size():256;
                    cursor=(cursor+align-1)/align*align;
                    if(!bytes || cursor+bytes>j->blocks.Bytes()) return refuse("constant size",slot);
                    if(block) std::memcpy(j->blocks.As<u8>()+cursor,block->data(),bytes);
                    info=vk::DescriptorBufferInfo{j->blocks.Handle(),cursor,bytes};
                    cursor+=bytes;
                }
                put(vk::DescriptorType::eStorageBuffer,&info,nullptr);
            }
            for(u32 i=0;i<stage->images.size();++i) {
                const auto slot=stage->images[i];
                if(!part.textures.contains(slot)) return refuse("texture",slot);
                const auto id=part.textures.at(slot);
                vk::ImageView v;
                vk::Image image;
                if(!id || !Vkb::ViewForCompute(id,vk::ImageViewType(stage->image_types[i]),{},v,&image) ||
                    !image || !v || outputs.contains(image) ||
                    observe({.view=id},v).handle!=reinterpret_cast<u64>(static_cast<VkImage>(image)))
                    return refuse("texture view",slot);
                j->uses.push_back(VStream::ImageUse(image,false));
                const vk::DescriptorImageInfo info{{},v,vk::ImageLayout::eGeneral};
                put(vk::DescriptorType::eSampledImage,nullptr,&info);
            }
            for(auto slot:stage->samplers) {
                vk::Sampler sampler;
                if(slot>=part.samplers.size() || !part.samplers[slot] ||
                   !Guarded([&]{sampler=Vkb::SamplerFor(part.samplers[slot],false,look.bias_q,look.aniso);}) ||
                   !sampler) return refuse("sampler",slot);
                const vk::DescriptorImageInfo info{sampler};
                put(vk::DescriptorType::eSampler,nullptr,&info);
            }
        }
    }
    if(!(j->pins=Vkb::PinDeviceObjects(refs))) return refuse("retirement");
    Vkb::Graphics::FlushBatch();
    VStream::NoPrerecordNext();
    Defer([j](vk::CommandBuffer cb){VStream::KeepForCommand(j);j->Encode(cb);});
    colourCompare=j;
}
void EndForwardColour() {
    if(!colourCompare) return;
    auto j=std::exchange(colourCompare,{});
    Vkb::Graphics::FlushBatch();
    VStream::NoPrerecordNext();
    Defer([j](vk::CommandBuffer cb){
        VStream::KeepForCommand(j);
        VStream::BreakPass(cb);
        std::vector<VStream::Use> uses;
        for(auto image:j->original) uses.push_back(VStream::ImageUse(image,false));
        VStream::Hazard(cb,uses,VStream::Agent::Transfer);
        Everything(cb);
        j->Read(cb,2);
        Everything(cb);
        VStream::WhenValue([j](u64 v){j->done=v;});
    });
    pendingColour.push_back(std::move(j));
}
