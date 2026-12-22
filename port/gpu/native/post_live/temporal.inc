// SPDX-License-Identifier: GPL-2.0-or-later
#include "native/post_live/temporal.h"
#include "native/frame_passes/fullscreen.h"
#include "native/frame_passes/private_issue.h"
#include "native/frame_passes/temporal.h"
#include "native/render_gpu/timer.h"
#include "native/vkb_core/vkb_device.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "native/native_vkb_objects.h"

namespace Core::TemporalOwn {
using Contract=frame_passes::Temporal;
namespace G=Vkb::Graphics;
namespace S=Vkb::Stream;
namespace O=S::Outcheck;
using FrameFullscreen::R;
int Mode(){
    static const int mode=[] {
        const auto* v=std::getenv("TLG_M4_TEMPORAL");
        return !v?0:!std::strcmp(v,"check")?1:!std::strcmp(v,"1")?2:!std::strcmp(v,"fault")?3:0;
    }();
    return mode;
}
inline void Picture(const O::PlaneView& p){
    const auto& m=*p.meta;
    const bool changed=p.before && std::memcmp(p.before,p.ref,std::size_t(p.width)*p.height*p.layers*p.texel);
    // RGB = 1 in VK_FORMAT_B10G11R11_UFLOAT_PACK32. Read via memcpy
    // because the mapped pointer need not be aligned as a u32.
    bool pattern=p.native && p.texel==4 && p.layers==1 && p.format==122;
    for(std::size_t i=0;pattern && i<std::size_t(p.width)*p.height;++i) {
        u32 value;
        std::memcpy(&value,p.native+i*4,4);
        pattern=value==((15u<<27)|(15u<<17)|(15u<<6));
    }
    std::fprintf(stderr,"m4-temporal plane=%lu seq=%lu mode=%lu exact=%u changed=%u size=%ux%u format=%u pattern=%u\n",
                 (unsigned long)p.view_id,(unsigned long)m.seq,(unsigned long)m.tag,unsigned(p.exact_equal),
                 unsigned(changed),p.width,p.height,p.format,unsigned(pattern));
}
inline const char* Issue(Step& step,bool effects,bool drop=false) {
    auto& d=step.draw;
    const auto ctx=step.ctx;
    const Vkb::QueueScope lane{Vkb::GraphicsQueue};
    const G::Site site{.ghidra=0x01c6723c,.family=static_cast<u8>(C8::Pass::Post)};
    NativeDraw::FlushPendingMaps();
    const auto stamp=R<u32>(ctx+0x47ac);
    return FramePasses::IssuePrivate<S::Work::Draw>(Vkb::GraphicsQueue,[&]{
        return G::DrawNativeEx(d,site);
    },[&]{
        if(!effects)return;
        const std::array<u64,7> out{d.rtv[0].object,d.rtv[1].object};
        NativeDraw::TargetSideEffects(2,out.data(),d.dsv.object,stamp);
        NativeDraw::DrawContextEffects(ctx,1,3,0,0,true);
    },drop);
}
inline Contract::Image ImageOf(u64 object) {
    Vkb::ViewImage image;
    if(!object || !Vkb::ViewImageFor(R<u64>(object+0x10),image) || image.samples!=1 || !image.image)
        return {};
    return {reinterpret_cast<u64>(static_cast<VkImage>(image.image)),image.width,image.height,u32(image.format)};
}
// Read inputs at publication, use the bound context as a veto. The
// original shader cache provides the content of this specific variant.
bool Begin(Step& step,u64 rd,u64 ctx,u64 env,u64 lights,u64 v9,u32 index,const u64 (&inputs)[14]){
    static thread_local u64 sequence;
    static render::gpu::PassTimer timer;
    static bool made;
    auto& d=step.draw;
    step.ctx=ctx;
    step.sequence=++sequence;
    const auto refuse=[&](const char* why){
        std::fprintf(stderr,"m4-temporal refused=%s seq=%lu\n",why,(unsigned long)sequence);
        return false;
    };
    if(S::Staging() || !Vkb::Device::Ready() || index>1)return refuse("unavailable");
    const char* blocked="state";
    u64 oldImage{},nextImage{};
    auto build=[&]{
        const Contract::Request req{{R<u64>(env+8),R<u64>(env+16)},lights,
                                    {R<u64>(v9+0x14d0),R<u64>(v9+0x14f8)},index};
        const auto plan=Contract::Plan(req);
        if(!plan || R<u64>(ctx+0x68) || R<u32>(ctx+0x4484)!=2 || R<u64>(ctx+0x130e0) ||
           R<u64>(ctx+0x4488)!=R<u64>(plan->colour+0x50) || R<u64>(ctx+0x4490)!=plan->history ||
           R<u64>(ctx+0x4698)!=R<u64>(rd+0x838) || R<u32>(v9+0x1580)!=index)return;
        // The helper called SetRasterizer writes +46e0 (depth/stencil).
        // Gather reads the rasterizer at +46c8, the earlier direct store.
        FrameFullscreen::DrawFacts::State fixed{.vs=R<u64>(rd+0x838),.blend=R<u64>(rd+0x3ca8),
            .raster=R<u64>(rd+0x3bf8),.depth=R<u64>(rd+0x3c18),.topology=5,.stencil=0,.targets=2};
        if(R<u64>(ctx+0x46c8)!=fixed.raster || R<u64>(ctx+0x46e0)!=fixed.depth){
            blocked="raster_depth";return;
        }
        FrameFullscreen::DrawFacts f{.ps=R<u64>(ctx+0x4690),.target=R<u64>(plan->colour+0x50),
            .dsv=R<u64>(R<u64>(rd+0x3a8)+0x48),.factors=0x02523930,.state=&fixed};
        if(!f.ps || !fixed.vs || !f.dsv || R<u64>(ctx+0x44d0)!=f.dsv)return;
        blocked="inputs";
        f.input_count=14;
        for(u32 i=0;i<14;++i) {
            if(R<u64>(ctx+0x980+8*i)!=inputs[i])return;
            f.inputs[i]=inputs[i];
        }
        blocked="resources";
        std::array<Contract::Image,10> read;
        for(u32 i=0;i<10;++i)read[i]=ImageOf(inputs[i]);
        const auto history=ImageOf(plan->history),target=ImageOf(f.target);
        if(!Contract::Roles(target,history,read))return;
        f.width=target.width,f.height=target.height;
        oldImage=read[7].storage;
        nextImage=history.storage;
        blocked="fixed";
        std::array<u64,24> key{};
        if(!FrameFullscreen::DescribeDraw(rd,ctx,f,d,0,{},plan->history))return;
        blocked="context";
        if(!NativeDraw::FixedStateOf(ctx,&key))return;
        if(key!=d.fixed_key) {
            blocked="fixed_key";
            for(unsigned i=0;i<key.size();++i)if(key[i]!=d.fixed_key[i]){
                std::fprintf(stderr,"S20 fixed word %u differs\n",i);
                break;
            }
            return;
        }
        blocked="depth_write";
        if(G::WritesDepthStencil(*d.fixed))return;
        blocked=nullptr;
    };
    if(!NativeDraw::GuardedCall([](void* p){(*static_cast<decltype(build)*>(p))();},&build))
        return refuse("read");
    if(blocked)return refuse(blocked);
    C8::DrawRecord record;
    if(!G::DescribeNative(d,record))return refuse("pipeline");
    // (ps_postprocess_postprocess_prepass2, 0000028e with the HDR output and 0000008e without: the same bindings)
    if(u32(record.vs)!=0x1568d230 || (u32(record.ps)!=0x979e25c9 && u32(record.ps)!=0x09643d1d)){
        std::fprintf(stderr,"S20 programs %08x %08x\n",u32(record.vs),u32(record.ps));
        return refuse("variant");
    }
    std::fprintf(stderr,"m4-temporal seq=%lu read=%lx write=%lx scene=%lu history=%lu\n",
                 (unsigned long)sequence,(unsigned long)oldImage,(unsigned long)nextImage,
                 (unsigned long)d.rtv[0].id,(unsigned long)d.rtv[1].id);
    const Vkb::QueueScope lane{Vkb::GraphicsQueue};
    const bool drop=Mode()==3 && sequence%17==3;
    if(Mode()>1){
        if(!made) {
            const auto& dev=Vkb::Device::Instance();
            if(timer.Make(dev.GetDevice(),dev.GetAllocator(),dev.GetPhysicalDevice().getProperties().limits.timestampPeriod))
                return refuse("timer");
            made=true;
        }
        timer.Poll([](u32 site,std::span<const u64> ns){
            if(!ns.empty())std::fprintf(stderr,"m4-temporal gpu=%u ns=%lu\n",site,(unsigned long)ns.front());
        });
        G::FlushBatch();
        auto ticket=drop?render::gpu::PassTimer::Ticket{}:timer.Take(u32(sequence));
        if(ticket)S::Defer(S::Work::Other,[ticket](vk::CommandBuffer cb){
            S::OwnMemoryOnly(); S::BreakPass(cb); timer.Start(cb,ticket);
        });
        const char* why=Issue(step,true,drop);
        if(ticket)S::Defer(S::Work::Other,[ticket](vk::CommandBuffer cb){
            S::OwnMemoryOnly(); S::BreakPass(cb); timer.Mark(cb,ticket,1); timer.Finish(cb,ticket,2);
        });
        if(!why) {
            std::fprintf(stderr,"m4-temporal issued=%lu\n",(unsigned long)sequence);
            return true;
        }
        if(!drop || std::strcmp(why,"exercise_discard"))return refuse(why);
        std::fprintf(stderr,"m4-temporal discard=%lu\n",(unsigned long)sequence);
    } else if(sequence%5)return false; // sample both history allocations
    G::FlushBatch();
    NativeDraw::FlushPendingMaps();
    step.omission=!drop && (sequence%15==5);
    const O::Target out[]={{.view_id=d.rtv[0].id},{.view_id=d.rtv[1].id,.label=1}};
    const O::Meta meta{.frame=DebugServer::PresentCount(),.view=0x1e0,.seq=sequence,
        .control=step.omission,.queue=Vkb::GraphicsQueue,.tolerant=Picture,
        .tag=drop?2ull:step.omission?1ull:0ull,.keep_reference=true};
    const char* why=nullptr;
    step.check=O::Begin(out,meta,why);
    if(!step.check)return refuse(why?why:"check");
    return false;
}
void Finish(Step& step) {
    if(!step.check)return;
    const Vkb::QueueScope lane{Vkb::GraphicsQueue};
    G::FlushBatch();
    O::Reference(step.check);
    const auto abort=[&](const char* why){
        O::Abort(step.check,why);
        std::fprintf(stderr,"m4-temporal aborted=%lu reason=%s\n",(unsigned long)step.sequence,why);
    };
    // This camera writes black history. The ordinary prior image is
    // already black, so even omitting a write can appear to work. Seed
    // only the candidate's output after saving the game's unmodified
    // result. Both abort and finish restore that original result.
    constexpr float white[4]={1.f,1.f,1.f,1.f};
    if(!Vkb::ClearColor(step.draw.rtv[1].id,white))return abort("history_clear");
    std::fprintf(stderr,"m4-temporal seeded=%lu\n",(unsigned long)step.sequence);
    if(!step.omission)if(const auto why=Issue(step,false))return abort(why);
    O::Finish(step.check);
}
}
