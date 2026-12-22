// SPDX-License-Identifier: GPL-2.0-or-later
#include "lighting_live/graph.h"
#include "lighting_live/camera_depth.h"
#include "lighting_live/check.h"
#include "lighting/reader.h"
#include "geometry_live/own.h"
#include "geometry_live/capture.h"
#include "native/native_draw.h"
#include "native/native_guest.h"
#include "native/native_pass_loops.h"
#include "native/native_vkb.h"
#include "native/native_vkb_aa.h"
#include "native/native_vkb_stream.h"
#include "native/native_m5_inputs.h"
#include "native/native_vkb_graphics.h"
#include "native/native_vkb_lighting.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "native/vkb_core/vkb_device.h"
#include <nlohmann/json.hpp>
#include <mutex>
#include <cstdlib>

namespace Core::LightingOwn {
namespace S=Vkb::Stream;
namespace L=Vkb::DeferredInputs;
namespace {
constexpr auto ix=[](auto role){return static_cast<std::size_t>(role);};
constexpr u32 tileIds[]={0x9c667237,0xd3bcee20,0x63375a84};
constexpr auto colourFormat=vk::Format::eR8G8B8A8Unorm, depthFormat=vk::Format::eD32SfloatS8Uint;
using A=vk::ImageAspectFlagBits;
thread_local DepthCopy cameraCopy;
bool CopyOn() {
    static const bool on=[] {
        const auto* v=std::getenv("TLG_CAMERA_DEPTH");
        return v && v[0]=='1' && GraphOn();
    }();
    return on;
}
bool ClearsOn() {
    static const bool enabled=[] {
        const auto* v=std::getenv("TLG_CAMERA_CLEARS");
        return v && v[0]=='1' && !v[1] && CopyOn();
    }();
    return enabled;
}
struct ClearStats {
    DepthCount transfers;
    std::atomic<u64> direct{}, guest{}, refused{};
};
struct DevicePrograms {
    std::array<ClearStats,ix(ClearSlot::Count)> clears;
    DepthCount transfers;
    std::atomic<u64> copies{}, imported{}, matched{}, invalid{};
    std::mutex lock;
    bool conflict{};
    std::array<std::vector<u32>,6> code;
    std::shared_ptr<MaskGpu> mask;
    std::shared_ptr<Gpu> compute;
    gpu::PassTimer timer;
    std::once_flag init;
    std::atomic<u64> native{},legacy{},early{},late{},fail{},steps{},matches{},diff{},attempts{};
    std::array<std::atomic<u64>,2> samples{},ticks{};
};
DevicePrograms& device() {
    static auto* p=new DevicePrograms;
    return *p;
}
struct MaskJob {
    Mask plan;
    MaskBindings bindings;
    std::shared_ptr<const void> pins;
    std::shared_ptr<MaskGpu> gpu;
    gpu::HostBuffer camera,block;
    std::shared_ptr<Route> route;
    gpu::PassTimer::Ticket time;
    vk::Image target{},depth{},shadows[2]{};
    u64 colourHandle{};
    ~MaskJob(){if(time) device().timer.Give(time);}
};
thread_local std::shared_ptr<Route> route;
thread_local std::shared_ptr<MaskJob> original;
static void Note(const char* why) {
    auto k=++device().fail;
    if (k<10 || k%30==0) std::fprintf(stderr,"l4-mask refusal %llu %s\n",(unsigned long long)k,why);
}
template<class F> bool GuardRead(F&& f) {
    return NativeDraw::GuardedCall([](void* data){(*static_cast<F*>(data))();},&f);
}
Vkb::ContentFacts Observe(Vkb::ContentAsk ask) {
    Vkb::ContentFacts c{};
    Vkb::PeekContents({&ask,1},{&c,1});
    return c;
}
void Mark(vk::CommandBuffer cb,const std::shared_ptr<MaskJob>& j,bool begin,bool native) {
    auto& t=device().timer;
    if (begin) { j->time=t.Take(native?1:0); t.Start(cb,j->time); }
    else { t.Mark(cb,j->time,1); t.Finish(cb,j->time,2); j->time={}; }
}
bool Prepare(MaskJob& j,u64 rd,u64 view,u64 targets,u64 depth) {
    using NativeGuest::R;
    const auto source=Atlas();
    if (!source || !source->Ready(view)) return Note("unpublished upstream"),false;
    if (Vkb::Aa::Blocks() || !NativePassLoops::CanPublishMask()) return Note("other mode"),false;
    auto& cfg=device();
    auto& dev=Vkb::Device::Instance();
    auto& r=j.route=std::make_shared<Route>();
    r->camera=view;
    r->publication=source;
    auto& f=r->inputs;
    MaskFacts mf;
    f.stamp=mf.stamp={source->id,source->id,NativeDraw::NextSeq()};
    std::vector<u8> camera;
    u64 ds{};
    if (!GuardRead([&]{
        Lighting::ReadFacts(rd,view,targets,mf);
        Lighting::ReadFacts(rd,view,targets,f);
        camera=Lighting::ReadConstants(mf.camera);
        ds=depth?R<u64>(depth+0x10):0;
    })) return Note("camera read"),false;
    if (const auto* e=GeometryOwn::ExitFor(view)) f.lights=e->last.has_value();
    if (camera.size()!=688 || !ds || !f.width || !f.height || mf.count!=2)
        return Note("outside two-light camera"),false;
    auto mask=Plan(mf);
    if (!ok(mask)) return Note(std::get<Refusal>(mask).detail.c_str()),false;
    auto& m=j.plan=std::move(std::get<Mask>(mask));
    auto all=Plan(f,Reach::Tiles);
    if (!ok(all)) return Note(std::get<Refusal>(all).detail.c_str()),false;
    auto& d=std::get<Deferred>(all);
    {
        std::scoped_lock lock{cfg.lock};
        if (cfg.conflict) return Note("shader variant"),false;
        for (auto& x:cfg.code) if (x.empty()) return Note("pipeline warmup"),false;
        if (!cfg.mask) {
            auto g=std::make_shared<MaskGpu>();
            g->Make(dev.GetDevice());
            if (const auto* why=g->Load({cfg.code[0],cfg.code[1],cfg.code[2]},colourFormat,depthFormat))
                return Note(why),false;
            cfg.mask=g;
        }
        if (!cfg.compute) {
            auto g=std::make_shared<Gpu>();
            g->Make(dev.GetDevice(),dev.IsSubgroupSize64Supported());
            for (unsigned i=0;i<3;++i)
                if (auto* why=g->AddProgram(tileIds[i],cfg.code[i+3])) return Note(why),false;
            cfg.compute=g;
        }
        j.gpu=cfg.mask; r->gpu=cfg.compute;
    }
    Vkb::TrackContents();
    // Name only storage that already exists. The intervening writes stay
    // in the original stream. Recheck the device tickets at each boundary.
    Versions v;
    std::vector<Vkb::DeviceBorrow> refs;
    auto& b=j.bindings;
    auto bind=[&](u64 id,const ImageFact& fact,vk::ImageView& to,vk::Image& image,bool attach,bool z) {
        Vkb::ViewImage vi{};
        if (!Vkb::ViewImageFor(id,vi) || vi.texture_id!=fact.texture || vi.samples!=1 ||
            vi.width!=fact.width || vi.height!=fact.height || vi.range.baseArrayLayer ||
            vi.range.baseMipLevel || vi.range.layerCount!=1) return false;
        if (attach) {
            Vkb::Attachment a{};
            auto fmt=z?depthFormat:colourFormat;
            if (vi.format!=fmt || !Vkb::AttachmentFor(id,fmt,{},a) || (z&&!a.has_stencil)) return false;
            to=a.view; image=a.image;
        } else if (!Vkb::ViewForCompute(id,vk::ImageViewType::e2D,{},to,&image)) return false;
        Vkb::ContentAsk ask{.view=id};
        auto c=Observe(ask);
        if (!to || !image || c.id!=fact.texture || image!=vi.image ||
            c.handle!=reinterpret_cast<u64>(static_cast<VkImage>(image))) return false;
        refs.push_back({ask,c,to});
        return true;
    };
    vk::Image sampled;
    if (!bind(m.target.view,m.target,b.target,j.target,true,false)) return Note("mask target"),false;
    if (!bind(ds,m.depth,b.stencil,j.depth,true,true)) return Note("stencil target"),false;
    if (!bind(m.depth.view,m.depth,b.depth,sampled,false,true) || sampled!=j.depth) return Note("depth sample"),false;
    for (unsigned i=0;i<2;++i) {
        auto& s=m.spots[i].shadow;
        if (!bind(s.view,s,b.shadows.emplace_back(),sampled,false,true)) return Note("shadow"),false;
        j.shadows[i]=sampled;
        v.shadows[i].token=source->id;
    }
    for (unsigned i=0;i<Images;++i) {
        const auto& x=d.images[i];
        if (!x.view) continue;
        auto ticket=Observe({.view=x.view});
        if (!ticket.there || !ticket.handle || ticket.id!=x.texture) return Note(NameOf(Image(i))),false;
        if (i==ix(Image::SceneColour)) j.colourHandle=ticket.handle;
        v.images[i].token=source->id;
    }
    for (unsigned i=0;i<Buffers;++i) {
        const auto& x=d.buffers[i];
        if (i>=2 && i!=ix(Buffer::TileConstants)) {
            auto ticket=Observe({x.address,x.bytes});
            if (!ticket.there || !ticket.handle || ticket.id!=x.owner) return Note(NameOf(Buffer(i))),false;
        }
        v.buffers[i].token=source->id;
    }
    if (CopyOn()) {
        if (!DepthMatches(source->id,view,f)) return Note("unproven camera depth"),false;
        ++cfg.matched;
    }
    auto graph=Connect(m,d,v);
    if (!ok(graph)) return Note(std::get<Refusal>(graph).detail.c_str()),false;
    r->order=std::make_shared<Schedule>(std::move(std::get<Chain>(graph)));
    for (u32 i=0;i<=Chain::Shade;++i)
        if (!r->order->Begin(Chain::Step(i))) return Note("upstream edge"),false;
    if (!(j.pins=Vkb::PinDeviceObjects(refs))) return Note("stale mask inputs"),false;
    if (!GuardRead([&]{ b.sampler=Vkb::SamplerFor(m.sampler,true); })) return Note("comparison sampler"),false;
    const auto data=BlockOf(m);
    if (!j.camera.Make(dev.GetAllocator(),camera.size(),gpu::HostBuffer::For::Shaders) ||
        !j.block.Make(dev.GetAllocator(),data.size(),gpu::HostBuffer::For::Drawing))
        return Note("private mask constants"),false;
    std::memcpy(j.camera.As<u8>(),camera.data(),camera.size());
    std::memcpy(j.block.As<u8>(),data.data(),data.size());
    b.camera={j.camera.Handle(),0,camera.size()};
    b.block={j.block.Handle(),0,data.size()};
    std::string why;
    if (!j.gpu->Resolves(m,b,why)) return Note(why.c_str()),false;
    return true;
}
} // namespace
namespace {
struct Probe {
    std::shared_ptr<MaskJob> job;
    vk::Image colour{},depth{};
    VmaAllocation cm{},dm{};
    vk::ImageView cv{},dv{},sample{};
    gpu::HostBuffer read;
    u32 width{},height{};
    u64 n{}; ///< texels
    std::atomic<u64> done{};
    ~Probe() {
        auto& d=Vkb::Device::Instance();
        for (auto v:{cv,dv,sample}) if (v) d.GetDevice().destroyImageView(v);
        if (colour) vmaDestroyImage(d.GetAllocator(),static_cast<VkImage>(colour),cm);
        if (depth) vmaDestroyImage(d.GetAllocator(),static_cast<VkImage>(depth),dm);
    }
    bool Make() {
        auto& d=Vkb::Device::Instance();
        width=job->plan.width,height=job->plan.height,n=u64(width)*height;
        if (!read.Make(d.GetAllocator(),18*n,gpu::HostBuffer::For::Reading)) return false;
        for (bool z:{false,true}) {
            using U=vk::ImageUsageFlagBits;
            auto fmt=z?depthFormat:colourFormat;
            const vk::ImageCreateInfo ci{.imageType=vk::ImageType::e2D,.format=fmt,.extent={width,height,1},
                .mipLevels=1,.arrayLayers=1,.samples=vk::SampleCountFlagBits::e1,
                .usage=U::eTransferDst|U::eTransferSrc|U::eSampled|(z?U::eDepthStencilAttachment:U::eColorAttachment)};
            VkImage img{};
            VmaAllocationCreateInfo alloc{};
            alloc.usage=VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
            if (vmaCreateImage(d.GetAllocator(),reinterpret_cast<const VkImageCreateInfo*>(&ci),
                &alloc,&img,z?&dm:&cm,nullptr)!=VK_SUCCESS) return false;
            (z?depth:colour)=vk::Image{img};
            const auto view=[&](vk::ImageAspectFlags a,vk::ImageView& to){
                auto made=d.GetDevice().createImageView({.image=vk::Image{img},.viewType=vk::ImageViewType::e2D,
                    .format=fmt,.subresourceRange={a,0,1,0,1}});
                if (made.result!=vk::Result::eSuccess) return false;
                to=made.value; return true;
            };
            if (z ? !view(A::eDepth|A::eStencil,dv) || !view(A::eDepth,sample) : !view(A::eColor,cv)) return false;
        }
        return true;
    }
    void Draw(vk::CommandBuffer cb) {
        constexpr auto general=vk::ImageLayout::eGeneral;
        Schedule::Fence(cb);
        for (bool z:{false,true}) {
            const vk::ImageMemoryBarrier2 b{
                .srcStageMask=vk::PipelineStageFlagBits2::eAllCommands,
                .dstStageMask=vk::PipelineStageFlagBits2::eAllCommands,
                .dstAccessMask=vk::AccessFlagBits2::eMemoryWrite,
                .oldLayout=vk::ImageLayout::eUndefined,.newLayout=general,
                .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
                .image=z?depth:colour,.subresourceRange={z?A::eDepth|A::eStencil:vk::ImageAspectFlags{A::eColor},0,1,0,1}};
            cb.pipelineBarrier2({.imageMemoryBarrierCount=1,.pImageMemoryBarriers=&b});
        }
        for (auto a:{A::eDepth,A::eStencil}) {
            const vk::ImageSubresourceLayers layer{a,0,0,1};
            cb.copyImage(job->depth,general,depth,general,vk::ImageCopy{layer,{},layer,{},{width,height,1}});
        }
        Schedule::Fence(cb);
        auto b=job->bindings;
        b.target=cv; b.depth=sample; b.stencil=dv;
        job->gpu->Encode(cb,job->plan,b);
        Schedule::Fence(cb);
    }
    void Read(vk::CommandBuffer cb) {
        Schedule::Fence(cb);
        for (bool native:{false,true}) for (auto a:{A::eColor,A::eDepth,A::eStencil}) {
            auto image=a==A::eColor?(native?colour:job->target):(native?depth:job->depth);
            cb.copyImageToBuffer(image,vk::ImageLayout::eGeneral,read.Handle(),
                vk::BufferImageCopy{.bufferOffset=n*((native?9:0)+(a==A::eColor?0:a==A::eDepth?4:8)),
                    .imageSubresource={a,0,0,1},.imageExtent={width,height,1}});
        }
        Schedule::Fence(cb);
    }
};
thread_local std::vector<std::shared_ptr<Probe>> pending;
thread_local std::shared_ptr<Probe> probe;
} // namespace

bool GraphOn() {
    static const bool enabled=[] {
        auto p=std::getenv("TLG_LIGHT_GRAPH");
        return p && p[0]=='1' && Checking();
    }();
    return enabled;
}
bool DepthMatches(u64 publication,u64 camera,const Facts& f) {
    if (!CopyOn()) return true;
    const auto& from=f.images[ix(Image::DepthDrawn)];
    const auto& to=f.images[ix(Image::Depth)];
    if (!from.view || !to.view) return false;
    const auto src=Observe({.view=from.view});
    const auto dst=Observe({.view=to.view});
    return src.there && dst.there && src.id==from.texture && dst.id==to.texture &&
        cameraCopy.Fits(publication,camera,src.id,dst.id,src.handle,dst.handle,dst.stamp);
}
// These four original call sites precede publication of the solid camera.
// Every route must leave the same contents, including on a later fallback.
bool TryCameraClear(ClearSlot slot,u64 guestView,float depth) {
    if (!ClearsOn() || ix(slot)>=ix(ClearSlot::Count)) return false;
    auto& c=device().clears[ix(slot)];
    const int mode=GraphMode();
    if (mode==1 || mode==2) {
        if (guestView && depth==1.0f && Vkb::SkipEnginePs4() && !Vkb::Aa::Blocks() && !GeometryCapture::On()) {
            const Vkb::QueueScope lane{Vkb::GraphicsQueue};
            if (Vkb::ClearCamera(NativeGuest::R<u64>(guestView+0x10),slot==ClearSlot::Depth,c.transfers)) {
                ++c.direct;
                return true;
            }
        }
        ++c.refused;
    }
    ++c.guest;
    return false;
}
bool CameraSource(u64 camera,u64 texture,u64 image) {
    if (!CopyOn()) return false;
    auto frame=Atlas();
    return frame && frame->id==cameraCopy.publication && frame->camera.load()==camera &&
        cameraCopy.camera==camera && (frame->mask.load()&12)==4 && cameraCopy.source==texture &&
        cameraCopy.srcImage==image && cameraCopy.version;
}
bool TryCameraDepth(u64 view,u64 ctx,u64 dst,u64 src) {
    if (!CopyOn()) return false;
    auto& d=device();
    cameraCopy={};
    const auto frame=Atlas();
    // S6 consumes the solid camera. Neither shadow worker must be waited on.
    if (frame && view && frame->camera.load()==view && (frame->mask.load()&12)==4 &&
        !Vkb::Aa::Blocks() && !GeometryCapture::On()) {
        const int mode=GraphMode();
        if (mode!=0 && mode!=3) {
            DepthCopy prepared{frame->id,view};
            if (NativeDraw::CameraDepth(ctx,dst,src,prepared,d.transfers)) {
                cameraCopy=prepared;
                ++d.copies;
                return true;
            }
            ++d.invalid;
        }
    }
    ++d.imported;
    return false;
}
void MaskPairSeen(u32 vs,u32 ps,std::span<const u32> vertex,std::span<const u32> pixel) {
    if (vs==MaskPrograms[0] && !ps) Module(vs,vertex);
    if (vs==MaskPrograms[1] && ps==MaskPrograms[2]) {
        Module(vs,vertex);
        Module(ps,pixel);
    }
}
void Module(u32 hash,std::span<const u32> words) {
    if (!GraphOn()) return;
    for (unsigned i=0;i<6;++i) if (hash==(i<3?MaskPrograms[i]:tileIds[i-3])) {
        auto& c=device();
        std::scoped_lock lock{c.lock};
        auto& code=c.code[i];
        if (code.empty()) code.assign(words.begin(),words.end());
        else if (!std::ranges::equal(code,words)) c.conflict=true;
    }
}
bool BeginMask(u64 rd,u64 camera,u64 targets,u64 depth,u64 depthView) {
    auto& d=device();
    route.reset(); original.reset(); probe.reset();
    std::call_once(d.init,[&]{
        auto& dev=Vkb::Device::Instance();
        d.timer.Make(dev.GetDevice(),dev.GetAllocator(),dev.GetPhysicalDevice().getProperties().limits.timestampPeriod);
    });
    d.timer.Poll([&](u32 i,std::span<const u64> ns){
        if (i<2 && !ns.empty()) { ++d.samples[i]; d.ticks[i]+=ns[0]; }
    });
    const auto reached=S::CompletedValue();
    std::erase_if(pending,[&](auto& p){
        if (!p->done.load() || p->done.load()>reached) return false;
        const auto* v=p->read.template As<u8>();
        if (std::memcmp(v,v+9*p->n,9*p->n)) {
            ++d.diff;
            auto pos=std::mismatch(v,v+9*p->n,v+9*p->n).first-v;
            std::fprintf(stderr,"l4-mask mismatch byte=%zu\n",std::size_t(pos));
        } else ++d.matches;
        return true;
    });
    Vkb::Graphics::FlushBatch();
    const Vkb::QueueScope lane{Vkb::GraphicsQueue};
    const int mode=GraphMode();
    auto j=std::make_shared<MaskJob>();
    const auto release=S::GameReleaseSeq(Vkb::GraphicsQueue);
    const bool ready=mode!=0 && mode!=3 && !d.diff &&
        (mode!=1 || (d.attempts<32 && pending.size()<3)) && Prepare(*j,rd,camera,targets,depth) &&
        release==S::GameReleaseSeq(Vkb::GraphicsQueue);
    if (mode==3) ++d.early;
    if (mode==4 && ready) {
        ++d.late;
        route=j->route; // Validate S13 too, then refuse it at the seal.
    }
    if (!ready || mode!=2) {
        if (ready && mode==1) {
            probe=std::make_shared<Probe>();
            probe->job=j;
            if (!probe->Make()) { probe.reset(); Note("probe allocation"); }
            else {
                ++d.attempts;
                S::NoPrerecordNext();
                S::Defer(S::Work::Other,[p=probe](vk::CommandBuffer cb){
                    S::KeepForCommand(p); p->Draw(cb);
                });
            }
        }
        ++d.legacy;
        original=j;
        S::NoPrerecordNext();
        S::Defer(S::Work::Other,[j](vk::CommandBuffer cb){S::OwnMemoryOnly(); Mark(cb,j,true,false);});
        return false;
    }
    route=j->route;
    S::NoPrerecordNext();
    S::Defer(S::Work::Other,[j](vk::CommandBuffer cb){
        S::KeepForCommand(j);
        Mark(cb,j,true,true);
        // Its fences are its own. Buffers and images it uses, for the query lane.
        const S::Use uses[]={S::BufferUse(j->bindings.camera.buffer,j->bindings.camera.offset,j->bindings.camera.bytes,false),
            S::BufferUse(j->bindings.block.buffer,j->bindings.block.offset,j->bindings.block.bytes,false),
            S::ImageUse(j->shadows[0],false),S::ImageUse(j->shadows[1],false),S::ImageUse(j->depth,true),S::ImageUse(j->target,true)};
        S::SayUses(uses);
        Schedule::Fence(cb);
        j->route->order->Sync(cb,Chain::Shade);
        j->gpu->Encode(cb,j->plan,j->bindings);
        // This custom job uses Schedule fences. Export its actual bindings
        // separately so an older draw cannot get credit for the new mask.
        namespace CT = Vkb::CoordTrace;
        if (const auto id=CT::Current(); CT::Inputs::Watching(id)) {
            auto note=[&](auto use) { CT::Inputs::Note(CT::MaskUse,id,use); };
            for (const auto& b : {j->bindings.camera,j->bindings.block})
                note(S::BufferUse(b.buffer,b.offset,b.bytes,false));
            for (auto shadow : j->shadows) note(S::ImageUse(shadow,false));
            note(S::ImageUse(j->depth,false));
            note(S::ImageUse(j->depth,true)); // stencil, same physical image
            note(S::ImageUse(j->target,true));
            CT::Ev(CT::MaskTargets,id,S::ImageUse(j->target,true).handle,
                   S::ImageUse(j->depth,false).handle,j->colourHandle);
        }
        Schedule::Fence(cb);
        Mark(cb,j,false,true);
        ++device().native;
    });
    for (unsigned i=0;i<2;++i)
        NativePassLoops::PublishMask(rd,camera,NativeGuest::R<u64>(targets+0x20),depth,depthView,
                                     j->plan.spots[i].slot,j->plan.constants[i].data());
    return true;
}
void EndMask() {
    if (!original) return;
    Vkb::Graphics::FlushBatch();
    const Vkb::QueueScope lane{Vkb::GraphicsQueue};
    S::NoPrerecordNext();
    S::Defer(S::Work::Other,[j=original,p=probe](vk::CommandBuffer cb){
        if (!p) S::OwnMemoryOnly();
        Mark(cb,j,false,false);
        if (p) {
            S::KeepForCommand(p);
            p->Read(cb);
            S::WhenValue([p](u64 value){p->done=value;});
        }
    });
    if (probe) pending.push_back(std::move(probe));
    original.reset();
}
std::shared_ptr<Route> CurrentRoute(u64 camera) {
    return route && route->camera==camera && route->publication==Atlas() ? route : nullptr;
}
void GraphReport(nlohmann::json& out) {
    auto& d=device();
    if (ClearsOn()) {
        auto& rows=out["camera_clears"];
        for (auto& c:d.clears) {
            auto& t=c.transfers;
            rows.push_back({{"native",c.direct.load()},{"game",c.guest.load()},{"refused",c.refused.load()},
                            {"recorded",t.recorded.load()},{"submitted",t.submitted.load()},
                            {"last",t.last.load()},{"completed",S::CompletedValue()}});
        }
    }
    if (CopyOn()) {
        auto& t=d.transfers;
        out["camera_depth"]={{"native",d.copies.load()},{"game",d.imported.load()},
            {"matched",d.matched.load()},{"invalid",d.invalid.load()},{"recorded",t.recorded.load()},
            {"submitted",t.submitted.load()},{"last",t.last.load()},{"completed",S::CompletedValue()}};
    }
    out["mask"]={{"native",d.native.load()},{"game",d.legacy.load()},{"refused",d.fail.load()},
        {"early",d.early.load()},{"late",d.late.load()},{"checks",d.matches.load()},{"wrong",d.diff.load()},
        {"game_gpu",d.samples[0].load()},{"native_gpu",d.samples[1].load()},
        {"game_ns",d.ticks[0].load()},{"native_ns",d.ticks[1].load()}};
}
bool Route::Fits(const Facts& f,const Bindings& b) const {
    // Every output the lighting consumes must still be the same binding.
    if (inputs.images!=f.images || inputs.tile_constants!=f.tile_constants ||
        inputs.tile_programs!=f.tile_programs || inputs.programs!=f.programs) return false;
    for (auto x:{Buffer::TileLists,Buffer::TileLights,Buffer::TileProbes,Buffer::Arguments}) {
        const auto i=ix(x);
        const auto& a=actual.buffers[i];
        const auto& y=b.buffers[i];
        if (f.buffers[i]!=inputs.buffers[i] || a.buffer!=y.buffer || a.offset!=y.offset || a.bytes!=y.bytes)
            return false;
    }
    return true;
}
} // namespace Core::LightingOwn
