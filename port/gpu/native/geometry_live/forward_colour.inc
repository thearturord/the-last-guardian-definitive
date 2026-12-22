// SPDX-License-Identifier: GPL-2.0-or-later
// Included by own.cpp in Core::GeometryOwn. Check mode never replaces a
// draw. Mode 1 can replace only the same proven camera publication family.
static int SortedMode() {
    static const int enabled=[]{
        const char* mode=std::getenv("TLG_FORWARD_COLOUR");
        if(!mode || !ForwardMode()) return 0;
        return !std::strcmp(mode,"check") ? 1 : !std::strcmp(mode,"1") ? 2 : 0;
    }();
    return enabled;
}
static int LeadingMode() {
    static const int enabled=[]{
        const char* mode=std::getenv("TLG_FORWARD_LEADING");
        if(!mode || !SortedMode()) return 0;
        return !std::strcmp(mode,"check") ? 1 : !std::strcmp(mode,"1") ? 2 : 0;
    }();
    return enabled;
}
bool LeadingOn() {return LeadingMode()!=0;}
bool ForwardColourOn() {return SortedMode()!=0;}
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
            .negative_one_to_one=p.negative_one_to_one,.provoking_first=p.provoking_first,.sorted_colour=!p.leading,
            .leading_colour=p.leading,.packed_vertices=p.vertices};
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
    if(p.leading) {
        constexpr ProgramName supported[]{{0x625ce577,0x2116e64a},{0x843807aa,0x324f4b2c},
            {0x625ce577,0x7d2987bc},{0x625ce577,0xf4d41dd5},{0xfa3a1efa,0xfd5cd50e},
            {0x8e266383,0x33cc8957},{0x701651dd,0xad35adc8},{0x69e47a1d,0xdc052640}};
        if(std::ranges::find(supported,name)==std::end(supported) ||
           p.vertices!=(name.vertex==0x69e47a1d)) return;
        if(name.pixel==0x33cc8957 && (!p.pixel.literal ||
           std::ranges::count(p.pixel.buffers,std::pair{Program::Reads::Flat,0u})!=1)) return;
    } else if(!((name.vertex==0x758fcfb2 && name.pixel==0xb3dcc236) ||
        (name.vertex==0x625ce577 && (name.pixel==0x8e659e11 || name.pixel==0x0c61141f)))) return;
    auto& lib=SortedLibrary();
    std::lock_guard lock(lib.mutex);
    auto [it,added]=lib.source.try_emplace(name,std::move(p));
    if(!added) {
        const auto same=[](const Program::Stage& a,const Program::Stage& b) {
            return a.hash==b.hash && a.literal==b.literal && a.spirv==b.spirv && a.samplers==b.samplers && a.images==b.images &&
                   a.image_types==b.image_types && a.buffers==b.buffers;
        };
        if(!same(it->second.vertex,p.vertex) || !same(it->second.pixel,p.pixel)) lib.ambiguous.insert(name);
    } else std::fprintf(stderr,"S16 kept %08x/%08x\n",name.vertex,name.pixel);
}
namespace {
struct SortedProof {
    using Key=std::tuple<u64,u64,u32,u32,u32,ProgramName,std::array<u32,4>>;
    std::shared_ptr<const u8> generation;
    std::vector<Key> keys;
    u32 equal{},visible{},warm{};
    bool Ready() const { return equal>=12 && visible>=5; }
};
thread_local std::shared_ptr<SortedProof> sortedProof;
thread_local Clock::time_point colourStart;
/// The descriptor pools of finished jobs, to be used again (cheap bit 2): making one takes memory from the kernel, a job dies only when the GPU is through with it
struct PoolShelf {
    std::mutex m;
    std::vector<std::pair<u32,vk::DescriptorPool>> free;
    vk::DescriptorPool Take(u32 count) {
        const std::scoped_lock lock{m};
        const auto it=std::find_if(free.begin(),free.end(),[&](const auto& p){return p.first==count;});
        if(it==free.end()) return {};
        const auto pool=it->second;
        free.erase(it);
        return pool;
    }
    bool Keep(u32 count,vk::DescriptorPool pool,vk::Device dev) {
        const std::scoped_lock lock{m};
        if(free.size()>=8 || dev.resetDescriptorPool(pool)!=vk::Result::eSuccess) return false;
        free.emplace_back(count,pool);
        return true;
    }
};
PoolShelf& Pools() { static auto* s=new PoolShelf; return *s; }
struct ColourJob {
    std::shared_ptr<SortedProof> evidence;
    bool own{},leading{};
    u32 lateMaterials{};
    std::shared_ptr<std::vector<forward_scene::Section>> plan;
    std::map<u32,u64> flatOffsets;
    u64 context{};
    u32 visited{};
    bool invalid{};
    vk::Extent2D screen{};
    u64 pixels{}, size{}; ///< texels, and bytes of one version of all planes
    void Shape(u32 w,u32 h) { screen=vk::Extent2D{w,h}; pixels=u64(w)*h; size=29*pixels; }
    std::array<vk::Image,7> original{},copy{};
    std::array<vk::ImageView,7> view{};
    std::array<VmaAllocation,7> allocations{};
    std::vector<VStream::Use> uses;
    std::vector<SortedDraw> draws;
    std::shared_ptr<const void> pins;
    HostBuffer read,blocks;
    vk::DescriptorPool pool;
    u32 poolCount{};
    std::atomic<u64> done{};
    ~ColourJob() {
        auto& d=Vkb::Device::Instance();
        if(pool && !(render::cheap::On(4) && Pools().Keep(poolCount,pool,d.GetDevice()))) d.GetDevice().destroyDescriptorPool(pool);
        for(u32 i=0;i<7;++i) {
            // Real targets are borrowed. Only views of our private copies
            // belong to this job, including partially prepared jobs.
            if(copy[i] && view[i]) d.GetDevice().destroyImageView(view[i]);
            if(copy[i]) vmaDestroyImage(d.GetAllocator(),static_cast<VkImage>(copy[i]),allocations[i]);
        }
    }
    static vk::ImageSubresourceRange Range(u32 i) {
        return {AspectOf(i==6?DepthTarget:0),0,1,0,1};
    }
    bool Make(u32 count) {
        auto& d=Vkb::Device::Instance();
        if ((!own && !read.Make(d.GetAllocator(),3*size,HostBuffer::For::Reading)) ||
            !blocks.Make(d.GetAllocator(),count*16384,HostBuffer::For::Shaders)) return false;
        using T=vk::DescriptorType;
        const std::array sizes{vk::DescriptorPoolSize{T::eStorageBuffer,count*64},
            vk::DescriptorPoolSize{T::eSampledImage,count*64},vk::DescriptorPoolSize{T::eSampler,count*32}};
        poolCount=count;
        if(render::cheap::On(4)) pool=Pools().Take(count);
        if(pool) ++render::cheap::pools_kept;
        else {
            auto made=d.GetDevice().createDescriptorPool({.maxSets=count,.poolSizeCount=3,.pPoolSizes=sizes.data()});
            if(made.result!=vk::Result::eSuccess) return false;
            pool=made.value;
            ++render::cheap::pools_made;
        }
        if (own) return true;
        using U=vk::ImageUsageFlagBits;
        for(u32 i=0;i<7;++i) {
            const vk::ImageCreateInfo ci{.imageType=vk::ImageType::e2D,.format=vk::Format(SortedFormats[i]),
                .extent={screen.width,screen.height,1},.mipLevels=1,.arrayLayers=1,.samples=vk::SampleCountFlagBits::e1,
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
                    .imageSubresource={plane,0,0,1},.imageExtent={screen.width,screen.height,1}});
        }
    }
    void Encode(vk::CommandBuffer cb) {
        VStream::BreakPass(cb);
        if (!own) Before(cb);
        VStream::Hazard(cb,uses,VStream::Agent::Graphics);
        Draw(cb);
        if (!own) {
            Everything(cb);
            Read(cb,1);
            Everything(cb);
        } else {
            ++CS().recorded;
            VStream::WhenValue([](u64 v){CS().last=v;});
        }
    }
    void Before(vk::CommandBuffer cb) {
        VStream::Hazard(cb,uses,VStream::Agent::Transfer);
        std::array<vk::ImageMemoryBarrier2,7> barriers;
        for(u32 i=0;i<7;++i) barriers[i]=vk::ImageMemoryBarrier2{
            .srcStageMask=vk::PipelineStageFlagBits2::eAllCommands,.dstStageMask=vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask=vk::AccessFlagBits2::eMemoryWrite,.oldLayout=vk::ImageLayout::eUndefined,
            .newLayout=vk::ImageLayout::eGeneral,.srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,.image=copy[i],.subresourceRange=Range(i)};
        cb.pipelineBarrier2({.imageMemoryBarrierCount=7,.pImageMemoryBarriers=barriers.data()});
        Everything(cb);
        for(u32 i=0;i<7;++i) CopyImage(cb,original[i],Range(i),copy[i],i==6?DepthTarget:0,screen.width,screen.height);
        Read(cb,0);
        Everything(cb);
    }
    void Draw(vk::CommandBuffer cb,u32 index=~0u) {
        std::array<vk::RenderingAttachmentInfo,7> targets;
        for(u32 i=0;i<7;++i) targets[i]=vk::RenderingAttachmentInfo{.imageView=view[i],.imageLayout=vk::ImageLayout::eGeneral,
            .loadOp=vk::AttachmentLoadOp::eLoad,.storeOp=vk::AttachmentStoreOp::eStore};
        const vk::Rect2D area{{0,0},screen};
        cb.beginRendering({.renderArea=area,.layerCount=1,.colorAttachmentCount=6,.pColorAttachments=targets.data(),
            .pDepthAttachment=&targets[6],.pStencilAttachment=&targets[6]});
        if(index==~0u) EncodeSorted(cb,draws,screen);
        else EncodeSorted(cb,std::span<const SortedDraw>(draws).subspan(index,1),screen,true);
        cb.endRendering();
        Vkb::Graphics::ForgetDrawState();
    }
};
thread_local std::shared_ptr<ColourJob> colourCompare,leadingJob;
thread_local std::shared_ptr<SortedProof> leadingProof;
thread_local u32 leadingRefused{};
thread_local std::vector<std::shared_ptr<ColourJob>> pendingColour;
thread_local u32 colourChecked{},colourWrong{},colourVisible{},colourRefused{};
void PollColour() {
    const auto reached=VStream::CompletedValue();
    std::erase_if(pendingColour,[&](const auto& job) {
        const auto v=job->done.load();
        if(!v || v>reached) return false;
        const auto* start=job->read.template As<u8>();
        const auto* ours=start+job->size;
        const auto* game=ours+job->size;
        const bool changed=std::memcmp(start,game,job->size)!=0;
        const bool wrong=std::memcmp(ours,game,job->size)!=0;
        if(job->leading) {
            ++LS().checks;
            if(wrong) ++LS().wrong;
            else {
                ++job->evidence->equal;
                if(changed) {++LS().visible; ++job->evidence->visible;}
            }
            if(wrong) {
                std::fprintf(stderr,"S16 first-list comparison failed draws=%zu late=%u",job->draws.size(),job->lateMaterials);
                for(u32 i=0;i<8;++i) {
                    const u32 stride=i==7?1:4;
                    const auto base=i*4*job->pixels;
                    u32 diff=0;
                    for(u64 j=0;j<job->pixels;++j) {
                        auto off=base+j*stride;
                        diff+=std::memcmp(ours+off,game+off,stride)!=0;
                    }
                    std::fprintf(stderr," p%u=%u",i,diff);
                }
                std::fprintf(stderr,"\n");
            }
            return true;
        }
        ++colourChecked;
        colourWrong+=wrong;
        colourVisible+=changed;
        ++CS().checks;
        if(wrong) ++CS().wrong;
        else {
            ++job->evidence->equal;
            if(changed) { ++job->evidence->visible; ++CS().visible; }
        }
        std::fprintf(stderr,"S16 compared=%u wrong=%u visible=%u draws=%zu",colourChecked,colourWrong,colourVisible,job->draws.size());
        if(wrong) {
            for(u32 i=0;i<8;++i) {
                u32 diff=0;
                for(u64 j=0;j<job->pixels;++j) {
                    const auto off=i*4*job->pixels+j*(i==7?1:4);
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
static bool TrySorted(u64 rd,u64 camera,u64 env,bool leading=false) {
    using NativeGuest::R;
    PollColour();
    auto& stats=leading?static_cast<SortedStats&>(LS()):CS();
    auto& proof=leading?leadingProof:sortedProof;
    auto& refused=leading?leadingRefused:colourRefused;
    auto plan=std::exchange(leading?leadingPlan:colourPlan,{});
    const int setting=leading?LeadingMode():SortedMode();
    const int mode=LightingOwn::GraphMode();
    // G-buffer parts bit 8 holds only this colour list on the original
    // path for an A/B window. The upstream graph stays in the same mode.
    if (!LightingOwn::GraphOn() || mode==0 || mode==1 || Vkb::Aa::On() ||
        stats.wrong || FS().wrong || FS().failed || (S().parts.load()&(leading?16:8))) return false;
    if(mode==3) { ++stats.early; return false; }
    if (pendingColour.size()>=2 ||
        (setting==1 && stats.checks.load()+pendingColour.size()>=24)) return false;
    const auto refuse=[&](const char* why,u64 slot=0) {
        ++stats.refused;
        ++refused;
        if(refused<12 || refused%60==0)
            std::fprintf(stderr,"S16 %s refused %s %llx\n",leading?"leading":"sorted",why,static_cast<unsigned long long>(slot));
        return false;
    };
    if (!plan || plan->empty() || plan->size()>64 || !env || !camera || camera!=colourCamera) {
        if(leading) proof.reset();
        return refuse("scene");
    }
    // firstfps1 changed membership while loading. Only the complete
    // cave list has evidence for the flat-constant reservation protocol.
    if(leading && (plan->size()!=15 ||
       std::ranges::count_if(*plan,[](const auto& part){return part.variant.program.pixel==0x33cc8957;})!=2)) {
        proof.reset();
        return refuse("loading or unsupported membership");
    }
    std::vector<SortedProof::Key> signature;
    for(const auto& part:*plan)
        signature.emplace_back(part.object,part.material,part.first,part.count,part.cull,part.variant.program,part.variant.key);
    // Membership may persist through a tie permutation. Confirm checks
    // the actual order against this frame again on every call.
    const auto run=[](const auto& k) {return std::tuple{std::get<1>(k),std::get<4>(k),std::get<5>(k)};};
    // The leading list has equal-distance ties across different programs.
    // Normalize only this membership key. The actual packets stay ordered
    // and ConfirmLeading plus LeadingDraw veto every positional mismatch.
    if(leading) std::sort(signature.begin(),signature.end());
    else for(auto at=signature.begin();at!=signature.end();) {
        auto end=std::find_if(at,signature.end(),[&](const auto& k){return run(k)!=run(*at);});
        std::sort(at,end);
        at=end;
    }
    if(!colourGeneration) return refuse("generation");
    if(!proof || proof->generation!=colourGeneration || proof->keys!=signature) {
        if(leading) ++LS().signatures;
        proof=std::make_shared<SortedProof>(SortedProof{colourGeneration,std::move(signature)});
    }
    // A settled membership is only eligibility for private comparison.
    // Never use it to bypass the pixel gate or the individual draw veto.
    if(leading && proof->warm<30) { ++proof->warm; return false; }
    const bool own=mode==2 && setting==2 && proof->Ready() && pendingColour.empty();
    if(mode==2 && setting==2 && proof->Ready() && !own) return false;
    std::array<u64,7> ids{};
    forward_scene::Section shared;
    u64 context=0;
    bool complete=false;
    if (!Guarded([&]{
        if (R<u64>(rd+0x8930) || !(leading?forward_scene::ConfirmLeading(camera,*plan):forward_scene::Confirm(camera,*plan))) return;
        const u64 ctx=R<u64>(rd+0x2d8);
        if (!ctx || R<u32>(ctx+0x4484)!=6) return;
        for(u32 i=0;i<7;++i) {
            const u64 obj=R<u64>(ctx+(i==6?0x44d0:0x4488+8*i));
            if(!obj || !(ids[i]=R<u64>(obj+0x10))) return;
        }
        context=ctx;
        forward_scene::Globals(rd,camera,env,shared);
        if(leading) forward_scene::LeadingGlobals(rd,camera,env,shared);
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
        if(p.leading!=leading) return refuse("wrong list");
        auto h=lib.Pipeline(name,p);
        if(!h) return refuse("pipeline");
        selected.emplace(name,std::pair{&p,*h});
    }
    lock.unlock();
    auto j=std::make_shared<ColourJob>();
    j->own=own;
    j->leading=leading;
    j->context=context;
    j->evidence=proof;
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
        if(!Vkb::ViewImageFor(ids[i],image)) return refuse("target",i);
        if(!i) j->Shape(image.width,image.height);
        if(!image.width || !image.height || image.width!=j->screen.width || image.height!=j->screen.height ||
            image.range.baseMipLevel || image.range.baseArrayLayer || image.samples!=1 ||
            image.format!=format || image.has_stencil!=(i==6) ||
            !Vkb::AttachmentFor(ids[i],format,{},a) || !a.image || a.image!=image.image ||
            !outputs.insert(a.image).second ||
            observe({.view=ids[i]},a.view).handle!=reinterpret_cast<u64>(static_cast<VkImage>(a.image)))
            return refuse("target",i);
        j->original[i]=a.image;
        if(own) j->view[i]=a.view;
        j->uses.push_back(VStream::ImageUse(a.image,own));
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
        if(p.vertices) {
            vk::DescriptorBufferInfo vertex;
            if(!part.streams.contains(0) || !resolve(part.streams.at(0),false,vertex))
                return refuse("vertex stream");
            j->draws.back().vertex=vertex.buffer;
            j->draws.back().vertex_offset=vertex.offset;
        }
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
                    const bool flat=kind==Program::Reads::Flat;
                    const bool literal=kind==Program::Reads::Literal;
                    const u64 bytes=block?block->size():flat?816:literal?12288:256;
                    cursor=(cursor+align-1)/align*align;
                    if(!bytes || cursor+bytes>j->blocks.Bytes()) return refuse("constant size",slot);
                    auto* dest=j->blocks.As<u8>()+cursor;
                    if(block) std::memcpy(dest,block->data(),bytes);
                    else if(literal) {
                        if(!stage->literal || !Guarded([&]{std::memcpy(dest,reinterpret_cast<const void*>(stage->literal),bytes);}))
                            return refuse("program data");
                    } else if(flat) {
                        if(!part.blocks.contains(12) || part.blocks.at(12).size()!=112 ||
                           !part.textures.contains(28)) return refuse("flat fields");
                        j->flatOffsets.emplace(j->draws.size()-1,cursor);
                    } else std::memset(dest,0,bytes);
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
    if(leading) {
        if(mode==4) { ++stats.late; return false; }
        j->plan=std::move(plan);
        leadingJob=j;
        return true;
    }
    if(!NativeZPassGen::SortedForwardState(rd,camera,env,j->draws.size(),own)) return refuse("CPU handoff");
    if(mode==4) { ++CS().late; return false; }
    Vkb::Graphics::FlushBatch();
    if(own) StartGameTime(OurSorted);
    VStream::NoPrerecordNext();
    Defer([j](vk::CommandBuffer cb){VStream::KeepForCommand(j);j->Encode(cb);});
    if(own) {
        ++CS().issued;
        StopGameTime();
        return true;
    }
    colourCompare=j;
    return false;
}
bool BeginForwardColour(u64 rd,u64 camera,u64 env) {
    colourStart=Clock::now();
    if(TrySorted(rd,camera,env)) {
        CS().nativeCpu.Add(Since(colourStart));
        return true;
    }
    ++CS().game;
    Vkb::Graphics::FlushBatch();
    StartGameTime(GameSorted);
    return false;
}
void EndForwardColour() {
    StopGameTime();
    CS().gameCpu.Add(Since(colourStart));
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

// S16 leading. The CPU loop still performs its renames and all reference,
// counter and exit effects. A scheduled draw consumes exactly one published
// section. A failed veto leaves this draw and the rest of the loop alone.
static bool LeadingDraw(u64 ctx,u64 count,u64 first,u64 base,u64 ret) {
    using namespace Core::NativeGuest;
    auto j=leadingJob;
    if(!j || j->invalid) return false;
    const u32 i=j->visited++;
    const auto fail=[&](const char* reason) {
        j->invalid=true;
        const auto n=++LS().fallback;
        if(n<=8 || n%60==0) std::fprintf(stderr,"S16 leading fallback %s draw=%u site=%llx\n",
            reason,i,static_cast<unsigned long long>(ret-NativeDraw::ImageBase()+0x1000000));
        return false;
    };
    if(ctx!=j->context || ret!=Global(0x01c7819d) || i>=j->draws.size()) return fail("scope");
    const auto& d=j->plan->at(i);
    if(u32(count)!=d.count || u32(first)!=d.first || u32(base) ||
       R<u64>(ctx+0x4698)!=d.vs || R<u64>(ctx+0x4690)!=d.ps) return fail("draw veto");
    const auto flat=j->flatOffsets.find(i);
    bool valid=false;
    const auto reservation=[](u64 buffer) {
        return u64(R<u32>(buffer+0x60)) | (u64(R<u32>(buffer+0x64)&0xfff)<<32);
    };
    if(!Guarded([&]{
        // A late slot 2 value is evidence only. Always keep the camera publication.
        if(!j->own && d.blocks.contains(2) && !d.blocks.at(2).empty()) {
            const auto buffer=R<u64>(ctx+0x310);
            const auto& published=d.blocks.at(2);
            if(buffer && R<u32>(buffer+0x180)==published.size() && reservation(buffer)) {
                ++LS().materials;
                if(std::memcmp(reinterpret_cast<const void*>(reservation(buffer)),published.data(),published.size()))
                    ++LS().lateMaterials, ++j->lateMaterials;
            }
        }
        if(flat!=j->flatOffsets.end()) {
            const auto set=R<u64>(ctx+0x360);
            if(!set || set!=R<u64>(ctx+0x2e0)) return;
            const auto address=reservation(set);
            const auto resolve=[](u64 t)->u64 {
                const auto data=t && !R<u32>(t+0x20)?R<u64>(t+0x38):0;
                return data?R<u64>(data+0x48):0;
            };
            const bool assigned=R<u32>(d.material+0x198)>4;
            u64 v=assigned?resolve(R<u64>(R<u64>(d.material+0x190)+32)):0;
            if(!v) v=resolve(R<u64>(R<u64>(R<u64>(Global(App))+0x38)+(assigned?0x38:0x30)));
            if(!v || R<u64>(v+0x10)!=d.textures.at(28)) return;
            geometry::Published data;
            if(!forward_scene::FlatFields(data,R<std::array<u32,8>>(v+0x58),address,R<u32>(set+0x180)) ||
               std::memcmp(data.data()+200*4,reinterpret_cast<const void*>(set+0x60),12) ||
               std::memcmp(d.blocks.at(12).data(),reinterpret_cast<const void*>(address),112)) return;
            std::memcpy(j->blocks.As<u8>()+flat->second,data.data(),data.size());
            ++LS().reservations;
        }
        valid=true;
    }) || !valid) return fail("reservation");
    // All reservations have distinct host ranges. Each command sees only
    // the set for this draw. Do not move any draw across a split upload.
    Vkb::Graphics::FlushBatch();
    VStream::NoPrerecordNext();
    Defer([j,i](vk::CommandBuffer cb) {
        VStream::KeepForCommand(j);
        VStream::BreakPass(cb);
        if(i==0 && render::cheap::On(512)) { // (every draw brought its own: the same image 15 times over)
            const auto key=[](const VStream::Use& u) { return std::tuple(u.handle,u.begin,u.end,u.write,u.image); };
            std::sort(j->uses.begin(),j->uses.end(),[&](const auto& a,const auto& b){return key(a)<key(b);});
            j->uses.erase(std::unique(j->uses.begin(),j->uses.end(),[&](const auto& a,const auto& b){return key(a)==key(b);}),j->uses.end());
        }
        VStream::Hazard(cb,j->uses,VStream::Agent::Graphics);
        if(!j->own) Everything(cb);
        j->Draw(cb,i);
        if(j->own) {
            ++LS().draws;
            if(i+1==j->draws.size()) {
                ++LS().recorded;
                VStream::WhenValue([](u64 v){LS().last=v;});
            }
        }
    });
    if(!j->own) return false;
    NativeDraw::TargetSideEffects(6,reinterpret_cast<const u64*>(ctx+0x4488),R<u64>(ctx+0x44d0),R<u32>(ctx+0x47ac));
    NativeDraw::DrawContextEffects(ctx,0,count,first,base,true);
    return true;
}
void BeginLeading(u64 rd,u64 camera,u64 env) {
    colourStart=Clock::now();
    if(TrySorted(rd,camera,env,true)) {
        auto j=leadingJob;
        if(!j->own) {
            Vkb::Graphics::FlushBatch();
            VStream::NoPrerecordNext();
            Defer([j](vk::CommandBuffer cb){
                VStream::KeepForCommand(j);
                VStream::BreakPass(cb);
                j->Before(cb);
            });
        }
        NativeDraw::leadingDraw=LeadingDraw;
    }
    Vkb::Graphics::FlushBatch();
    StartGameTime(leadingJob && leadingJob->own ? OurLeading : GameLeading);
}
void EndLeading() {
    NativeDraw::leadingDraw=nullptr;
    auto j=std::exchange(leadingJob,{});
    const bool complete=j && !j->invalid && j->visited==j->draws.size();
    if(complete && j->own) {
        StopGameTime();
        ++LS().issued;
        LS().nativeCpu.Add(Since(colourStart));
        return;
    }
    if(j && !complete && !j->invalid) ++LS().fallback;
    if(!j || !j->own) {
        ++LS().game;
        LS().gameCpu.Add(Since(colourStart));
    }
    StopGameTime();
    if(!complete) return;
    Vkb::Graphics::FlushBatch();
    VStream::NoPrerecordNext();
    Defer([j](vk::CommandBuffer cb){
        VStream::KeepForCommand(j);
        VStream::BreakPass(cb);
        Everything(cb);
        j->Read(cb,1);
        j->Read(cb,2);
        Everything(cb);
        VStream::WhenValue([j](u64 v){j->done=v;});
    });
    pendingColour.push_back(std::move(j));
}
