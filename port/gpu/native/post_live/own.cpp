// SPDX-License-Identifier: GPL-2.0-or-later
#include "native/post_live/api.h"
#include "native/display_stage/api.h"
#include "native/display_stage/observe.h"
#include "native/display_stage/target.h"
#include "native/native_vkb_aa.h"
#include "native/native_vkb_objects.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "native/vkb_core/vkb_device.h"
#include "render_gpu/timer.h"
#include "native/native_shadow_census.h"

namespace display_stage {
extern "C" const Planners* TlgDisplayStagesV1() {
    static const Planners planners;
    return &planners;
}
} // namespace display_stage

namespace Core::PostOwn {
extern "C" const Stages* TlgPostStages() {
    static const Stages stages;
    return &stages;
}
} // namespace Core::PostOwn

#include "native/post_live/own.h"
#include "native/post_live/site.h"
#include "native/frame_passes/fullscreen.h"
#include "native/frame_passes/private_issue.h"
#include "native/native_c8.h"
#include "native/native_debug_server.h"
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <utility>
#include <nlohmann/json.hpp>

namespace Core::PostOwn {
namespace {
namespace CP = Vkb::Compute;
namespace CG = Vkb::Graphics;
namespace O = Vkb::Stream::Outcheck;
using FrameFullscreen::Ref;
using FrameFullscreen::R;
using frame_passes::PostPicture;
using bloom::Tex;
constexpr u32 Total = bloom::Steps + Commands;
struct Counts {
    std::array<std::atomic<u64>, Total> seen{}, issued{}, checked{}, spoiled{}, discarded{}, equal{}, different{};
    std::mutex mutex;
    std::map<std::string,u64> refused, display, formats;
    std::map<std::string,std::array<u64,4>> triangles;
    render::gpu::PassTimer timer;
    std::once_flag clock;
};
Counts& Counters() { static Counts c; return c; }
bool Fail(const std::string& reason) {
    auto& c = Counters();
    std::scoped_lock lock(c.mutex);
    ++c.refused[reason];
    return false;
}

PostPicture Picture(u64 view, u32 level = 0) {
    Vkb::ViewImage image;
    if (!view || !Vkb::ViewImageFor(R<u64>(view + 0x10), image) || image.samples != 1 ||
        image.range.baseMipLevel != level || image.range.baseArrayLayer != 0 || image.range.layerCount != 1) return {};
    return {{image.width,image.height,static_cast<u32>(image.format), image.type == vk::ImageType::e3D ? image.depth : 1u},
            image.texture_id,image.range.levelCount};
}

struct Ticket {
    u64 device{}, epoch{}, colour{}, depth{};
};
struct Scene {
    u64 epoch{}, device{}, view{}, async{};
    Ticket prior{}, published{};
    u64 target{}, bloom{}, aa{};
    u32 committed{};
    bool prepared{};
};
thread_local Scene scene;
struct Run {
    Inputs in{};
    const char* refused = "outside_site";
    std::optional<bloom::Plan> pyramid;
    std::optional<AsyncStage> async;
    std::optional<FinishStage> finish;
    std::array<u64,8> textures{};
    std::array<u64,13> roles{};
    u32 next{}, queue{}, probe{};
    CP::DispatchDesc desc;
    O::Check* check{};
    bool spoil{};
    C8::PassRecord ref;
};
thread_local Run run;

bool On(const char* key) {
    const char* p = std::getenv(key);
    return p && std::string_view(p) == "1";
}

bool Describe(Run& r, u32 step, u64 cs, u32 x, u32 y) {
    const bool async = step != Total - 1;
    const auto& f = r.in;
    const auto ctx = f.context;
    auto& d = r.desc;
    d.Clear();
    if (!cs || !R<u64>(cs + 0x120)) return Fail("shader_unready");
    const u64 srv = ctx + (async ? 0x1d18 : 0x1980), uav = ctx + (async ? 0x2118 : 0x2098);
    const u64 cb = ctx + (async ? 0x21f8 : 0x500), sampler = ctx + (async ? 0x2178 : 0x2000);
    std::array<u64,8> reads{};
    std::array<u64,4> outputs{};
    u32 count = 1, program = 0;
    std::array<u32,3> groups{};
    if (step < bloom::Steps) {
        if (!r.pyramid) return Fail("no_pyramid");
        const auto& s = r.pyramid->steps[step];
        const auto slots = bloom::SlotsOf(s);
        groups = s.groups;
        program = static_cast<u32>(s.program);
        for (u32 i = 0; i < slots.srv.size(); ++i)
            reads[i] = r.textures[static_cast<u32>(slots.srv[i])];
        count = slots.uav_count;
        for (u32 i = 0; i < count; ++i) {
            const u64 v = R<u64>(uav + 8*i);
            const auto pic = Picture(v,slots.uav_mip+i);
            const auto storage = Picture(r.textures[static_cast<u32>(slots.uav)]).storage;
            if (!storage || pic.storage != storage || pic.levels != 1) return Fail("pyramid_target");
            outputs[i] = v;
        }
        d.constants.resize(sizeof(s.constants));
        std::memcpy(d.constants.data(),s.constants.data(),sizeof(s.constants));
    } else {
        const auto& c = async ? r.async->commands[step - bloom::Steps] : r.finish->command;
        groups = c.groups;
        program = c.program;
        for (u32 i = 0; i < reads.size(); ++i) reads[i] = r.roles[static_cast<u32>(c.srvs[i])];
        // The intermediate output is a UAV. The following dispatch reads
        // a different view of that same texture, which is held in roles.
        const u64 destination = r.roles[static_cast<u32>(c.uav)];
        outputs[0] = destination;
        if (c.uav == Role::DofX || c.uav == Role::DofY) {
            outputs[0] = R<u64>(f.post + (c.uav == Role::DofX ? 0x1568 : 0x1540));
            const auto view = Picture(outputs[0]);
            if (view.levels != 1 || !view.storage || view.storage != Picture(destination).storage)
                return Fail("scratch_views");
        }
    }
    if (groups != std::array<u32,3>{x,y,1}) return Fail("groups");
    d.x = groups[0], d.y = groups[1], d.z = groups[2];
    d.cs = Ref(cs);
    d.queue = async ? CP::DispatchDesc::Queue::Async : CP::DispatchDesc::Queue::Graphics;
    d.gds_base = R<u32>(ctx + (async ? 0x22f8 : 0x130b8));
    if (async) {
        if (!R<u8>(ctx + 0x1c7c) || NativeDraw::AsyncContextQueue(ctx) != r.queue) return Fail("async_changed");
        d.async_queue = r.queue;
        d.counter_range = R<u32>(ctx + 0x1940);
        d.immediate = R<u32>(ctx + 0x1944);
        d.global_table = R<u64>(ctx + 0x118);
        const u32 n = R<u16>(cs + 0x130);
        if (n > 0x600) return Fail("staging_size");
        d.staging.resize(n);
        if (n) std::memcpy(d.staging.data(), reinterpret_cast<const void*>(ctx + 0x138), n * sizeof(u32));
    }
    for (u32 s=0; s<reads.size(); ++s) {
        if (!reads[s]) continue;
        if (R<u64>(srv + s*8) != reads[s]) return Fail("input_" + std::to_string(s));
        d.slots.push_back({.kind=1, .slot=static_cast<u8>(s), .object=Ref(reads[s])});
    }
    for (u32 s=0; s<16; ++s) {
        if (u64 v = R<u64>(sampler + s*8)) d.slots.push_back({.kind=2,.slot=static_cast<u8>(s),.object=Ref(v)});
    }
    for (u32 s=0; s<16; ++s) {
        if (step < bloom::Steps ? s > (step == 0 ? 1u : 0u) : s != 7) continue;
        const u64 v = R<u64>(cb + 8*s);
        const bool own = !s;
        if (!v || R<u32>(v + 0x180) != (s == 7 ? 608u : 16u)) return Fail("cb_size");
        if (own && std::memcmp(d.constants.data(),reinterpret_cast<const void*>(f.post+0x2c0),16))
            return Fail("blur_constants");
        d.slots.push_back({.kind=3,.slot=static_cast<u8>(s),.cb={.kind=own ? CG::ConstRange::Kind::Owned : CG::ConstRange::Kind::Engine,
            .offset=0,.size=own ? 16u : 0u,.buffer=Ref(v)}});
    }
    for (u32 s=0; s<count; ++s) {
        if (!outputs[s] || R<u64>(uav + s*8) != outputs[s]) return Fail("target");
        d.slots.push_back({.kind=4,.slot=static_cast<u8>(s),.object=Ref(outputs[s]),.initial_count=~0u});
    }
    C8::DrawRecord ours;
    if (!CP::DescribeNative(d, ours)) {
        CP::NativeWhy why{};
        (void)CP::CanDispatchNative(d, &why);
        return Fail("describe_" + std::to_string(step) + "_" + std::to_string(static_cast<unsigned>(why)));
    }
    if (static_cast<u32>(ours.vs) != program) return Fail("program_" + std::to_string(step));
    return true;
}

bool Issue(Run& r, u32 step, bool effects, bool* discarded=nullptr) {
    auto& d = r.desc;
    auto& c = Counters();
    static const bool exercise = On("TLG_M4_POST_EXERCISE");
    const bool drop = effects && exercise && scene.epoch % 32 == step;
    const auto* why = FramePasses::IssuePrivate<Vkb::Stream::Work::Dispatch>(r.queue, [&] {
        return CP::DispatchNativeEx(d, {.ghidra=0x01c6ccb0, .family=static_cast<u8>(C8::Pass::Count)});
    }, [&] {
        if (!effects) return;
        if (r.queue == Vkb::GraphicsQueue) NativeDraw::DispatchContextEffects(r.in.context,d.x,d.y,d.z,false,true);
        else NativeDraw::AsyncContextEffects(r.in.context,d.x,d.y,d.z,true);
    }, drop);
    if (!why) return true;
    if (std::string_view(why) == "exercise_discard") {
        ++c.discarded[step];
        if (discarded) *discarded=true;
    }
    return Fail(why);
}
// The existing post check describes each dispatch. This observer joins
// those descriptions to context snapshots before the four reference draws.
// No new recording, queue changes or presenter authority.
namespace ds = display_stage;
struct Watch {
    ds::DisplayFacts facts{};
    std::array<ds::ObservedDraw,3> draws{};
    ds::ObservedDraw hdr{};
    u64 ctx{}, raster{}, depth{};
    std::array<u64,3> samplerIds{};
    std::array<u64,6> inputs{},outputs{};
    std::array<u64,3> vertex{},pixel{};
    frame_passes::Finish aa{};
    u32 count{};
    bool started{}, done{}, fallback{};
};
thread_local Watch watch;

void Result(const std::string& reason) {
    if (watch.done) return;
    watch.done = true;
    auto& c = Counters();
    std::scoped_lock lock(c.mutex);
    ++c.display[reason];
}
template<class F> bool ReadGuard(F read) {
    return NativeDraw::GuardedCall([](void* data){ (*static_cast<F*>(data))(); }, &read);
}
u64 SamplerId(u64 ctx, u32 slot) {
    const auto p = R<u64>(ctx+0x1e00+slot*8);
    return p ? R<u64>(p+0x10) : 0;
}
PostPicture View(u64 id, u32* viewFormat=nullptr) {
    Vkb::ViewImage image;
    if (!id || !Vkb::ViewImageFor(id,image) || image.samples!=1 || image.range.baseMipLevel ||
        image.range.baseArrayLayer || image.range.layerCount!=1 || image.range.levelCount!=1 ||
        image.type!=vk::ImageType::e2D || (!viewFormat && image.view_format!=image.format)) return {};
    if (viewFormat) *viewFormat=static_cast<u32>(image.view_format);
    return {{image.width,image.height,static_cast<u32>(image.format),1}, image.texture_id,1};
}
// Guest reads are guarded. Resolve the saved IDs outside the guard.
bool Snapshot(ds::ObservedDraw& d, u32 step, u64 g, u64 smaa, u64 global) {
    const bool hdr=step==ds::StepHdr;
    const auto rd=scene.device;
    const unsigned n=step==ds::StepWeights ? 3 : step==ds::StepBlend ? 2 : 1;
    std::array<u64,3> slots{};
    u64 target{};
    const auto read=[&] {
        auto id=[](u64 p){return p ? R<u64>(p+0x10) : u64{};};
        auto hash=[](u64 p){return p ? static_cast<u32>(ShadowCensus::ShaderHash(p)) : 0u;};
        d.vs=hash(R<u64>(g+0x4698));
        d.ps=hash(R<u64>(g+0x4690));
        target=id(R<u64>(g+0x4488));
        for (u32 i=0;i<n;++i) slots[i]=id(R<u64>(g+0x980+8*i));
        for (u32 i : {0u,2u}) {
            const auto sid=SamplerId(g,i);
            if (sid && (hdr || sid==watch.samplerIds[i])) d.samplers |= 1u<<i;
        }
        d.viewport=R<u32>(g+0x44e8)==1 && R<u64>(g+0x44ec)==0 &&
            R<float>(g+0x44f4)==320 && R<float>(g+0x44f8)==180 &&
            R<float>(g+0x44fc)==0 && R<float>(g+0x4500)==1;
        d.state=R<u32>(g+0x4484)==(hdr ? 4u : 1u) && !R<u64>(g+0x44d0) &&
            R<u64>(g+0x46f0)==R<u64>(hdr ? rd+0x3ca8 : smaa+0xe0) &&
            R<u64>(g+0x46c8)==(hdr ? R<u64>(rd+0x3bf8) : watch.raster) &&
            R<u64>(g+0x46e0)==(hdr ? R<u64>(global+0x3c20) :
                               step==ds::StepBlend ? R<u64>(smaa+0xe8) : watch.depth);
        if (hdr) {
            auto& h=watch.facts.hdr;
            h.display=R<u32>(rd+0x3c8)!=0;
            h.route=R<u8>(rd+0x18a51) && !R<u64>(rd+0x8930);
            h.white=R<float>(rd+0x18a60);
            d.state &= R<u64>(g+0x4488)==R<u64>(rd+0x2f8);
            d.block=R<u64>(g+0x310) && R<u64>(g+0x310)==R<u64>(rd+0x18a70);
        } else {
            const auto cb=R<u64>(smaa+0xd0);
            const std::array<float,8> metrics{0,0,0,0,1.f/320,1.f/180,320,180};
            d.block=cb && R<u64>(g+0x290)==cb && R<u64>(g+0x310)==cb &&
                std::memcmp(reinterpret_cast<const void*>(smaa+0xb0),metrics.data(),sizeof(metrics))==0;
        }
    };
    if (!ReadGuard(read)) return false;
    auto& h=watch.facts.hdr;
    const auto dest=View(target,hdr ? &h.view_format : nullptr);
    d.target=dest.storage;
    for (u32 i=0;i<n;++i) {
        const auto src=View(slots[i]);
        d.slots[i]=src.storage;
        if (hdr) h.source=src;
    }
    if (hdr) h.display_image=dest;
    return true;
}
} // namespace

static int DisplayMode() {
    static const int mode=[] {
        const auto* env=std::getenv("TLG_M4_DISPLAY");
        const std::string_view value=env ? env : "";
        if (value=="1" && Mode()==1) return 3;
        if (value=="verify" && Mode()==2) return 2;
        if (value=="check" && Mode()==2) return 1;
        return 0;
    }();
    return mode;
}
bool WatchDisplay() { return DisplayMode()!=0; }

void WatchAa(u64 rd, u64 view, u64 g, const frame_passes::FinishInputs& in,
             const u64* inputs, const u64* outputs, const u64* vertex, const u64* pixel) {
    if (watch.done) return;
    if (watch.started || rd!=scene.device || view!=scene.view) return Result("skip_aa_view");
    if (scene.prior.device!=rd || scene.prior.epoch+1!=scene.epoch ||
        scene.committed!=(1u<<(Total-1))-1 || scene.target!=in.storage[0])
        return Result("skip_prior");
    const auto aa=frame_passes::PlanFinish(2,in);
    if (!aa || Vkb::Aa::Running()) return Result("skip_unsupported_aa");
    watch.aa=*aa;
    std::copy_n(inputs,6,watch.inputs.begin());
    std::copy_n(outputs,6,watch.outputs.begin());
    std::copy_n(vertex,3,watch.vertex.begin());
    std::copy_n(pixel,3,watch.pixel.begin());
    watch.started=true;
    watch.ctx=g;
    auto& f=watch.facts;
    f.interval=scene.epoch;
    f.picture=scene.prior.epoch;
    f.aa={.mode=2,.kind=2,.source={in.scene,in.storage[0],1,f.picture},.area={in.area,in.storage[1],1},
          .search={in.search,in.storage[2],1},.edges={in.edges,in.storage[3],1},
          .weights={in.weights,in.storage[4],1},.target={in.target,in.storage[5],1},
          .vertex=in.vertex,.fragment=in.fragment};
    if (!ReadGuard([&]{
        watch.raster=R<u64>(g+0x46c8);
        watch.depth=R<u64>(g+0x46e0);
        for (u32 i : {0u,2u}) watch.samplerIds[i]=SamplerId(g,i);
    })) Result("skip_state_read");
}

void WatchDraw(u64 g, u64 smaa) {
    if (watch.done || !watch.started) return;
    if (g!=watch.ctx || watch.count>=3) return Result("skip_aa_draw_order");
    if (!Snapshot(watch.draws[watch.count],watch.count,g,smaa,0)) return Result("skip_aa_read");
    ++watch.count;
}

void WatchOverlays(u64 rd, u64 view) {
    if (watch.done) return;
    if (!watch.started || watch.count!=3) return Result("skip_no_aa");
    auto& f=watch.facts;
    if (scene.device!=rd || scene.view!=view || f.overlays.known ||
        scene.committed!=(1u<<Total)-1 || f.post2.colour.made!=f.interval) return Result("skip_post2");
    auto& o=f.overlays;
    u64 target{};
    if (!ReadGuard([&]{
        o=ds::OverlayCounts([&](u32 offset){return R<u32>(view+offset);}, (R<u8>(rd+0x12c)&0x20)!=0);
        const auto ctx=R<u64>(rd+0x2d8);
        if (R<u32>(ctx+0x4484) && R<u64>(ctx+0x4488)) target=R<u64>(R<u64>(ctx+0x4488)+0x10);
    })) return Result("skip_overlay_read");
    o.target=View(target).storage;
}

void WatchHdr(u64 rd, u64 view, u64 global, bool c8) {
    if (watch.done) return;
    auto& f=watch.facts;
    if (!f.overlays.known || scene.device!=rd || scene.view!=view || c8) return Result("skip_hdr_view");
    if (!Snapshot(watch.hdr,ds::StepHdr,R<u64>(rd+0x2d8),0,global)) return Result("skip_hdr_read");
    f.hdr.upscaling=Vkb::Aa::Running();
}

void WatchHdrEnd(u32 attachmentFormat) {
    if (watch.done) return;
    auto& f=watch.facts;
    auto hdr=watch.hdr;
    if (!attachmentFormat) return Result("skip_no_unique_attachment");
    // Keep storage, default view and pipeline view as three separate facts.
    const auto base=f.hdr.view_format;
    f.hdr.view_format=attachmentFormat;
    // The game remains the writer of overlays. Count these cases separately
    // and never use their presence as proof of picture equivalence.
    f.allowOverlays=true;
    {
        auto& c=Counters();
        std::scoped_lock lock(c.mutex);
        ++c.formats[std::to_string(f.hdr.display_image.shape.format)+"/"+std::to_string(base)+"/"+std::to_string(attachmentFormat)];
    }
    const auto* api=ds::TlgDisplayStagesV1();
    const char* why=nullptr;
    auto plan=api->display(f,why,{});
    if (!plan) return Result(std::string("skip_plan_")+(why ? why : "unknown"));
    const auto commands=api->commands(*plan,f,why,0);
    if (!commands) return Result("skip_commands");
    if (f.overlays.target!=f.post2.target.storage) return Result("different_overlay_target");
    for (u32 i : {u32(ds::StepEdges),u32(ds::StepWeights),u32(ds::StepBlend),u32(ds::StepHdr)}) {
        const auto& d=i==ds::StepHdr ? hdr : watch.draws[i];
        if (const auto* error=ds::CompareDraw(commands->steps[i],f,d))
            return Result("different_"+std::to_string(i)+"_"+error);
    }
    // A copy only. An HDR draw reading AA directly would bypass Post 2.
    hdr.slots[0]=f.aa.target.storage;
    if (!ds::CompareDraw(commands->steps[ds::StepHdr],f,hdr)) return Result("missed_control");
    Result(plan->overlays ? "matched_with_game_overlays" : "matched");
}

namespace {
// Sample each draw at its original stream position. The reference remains
// in the frame, including on an aborted check or deliberate omission.
struct Triangle {
    CG::DrawDesc draw;
    O::Check* check{};
    u32 index{}, format{};
    bool control{}, rescue{};
};
thread_local Triangle triangle;
void CountDraw(const std::string& reason) {
    auto& c=Counters();
    std::scoped_lock lock(c.mutex);
    ++c.triangles[reason][triangle.index];
}
bool HandBack(const std::string& reason) {
    CountDraw(reason);
    watch.fallback=true;
    return false;
}
const char* IssueTriangle(bool effects, bool drop) {
    auto& d=triangle.draw;
    const auto g=watch.ctx;
    const Vkb::QueueScope lane{Vkb::GraphicsQueue};
    const CG::Site site{.ghidra=triangle.index==3 ? 0x01c6ca21ull : 0x01c69359ull,
                        .family=static_cast<u8>(C8::Pass::Post)};
    NativeDraw::FlushPendingMaps();
    const auto stamp=R<u32>(g+0x47ac);
    return FramePasses::IssuePrivate<Vkb::Stream::Work::Draw>(Vkb::GraphicsQueue,[&]{
        return CG::DrawNativeEx(d,site);
    },[&]{
        if (!effects) return;
        const std::array<u64,7> views{d.rtv[0].object};
        NativeDraw::TargetSideEffects(d.rtv_count,views.data(),0,stamp);
        NativeDraw::DrawContextEffects(g,1,3,0,0,true);
    },drop);
}
bool DescribeTriangle(u64 ctx,u64 smaa,u64 global) {
    const auto index=triangle.index;
    const bool hdr=index==3;
    auto& f=watch.facts;
    const auto& seen=hdr ? watch.hdr : watch.draws[index];
    const auto rd=scene.device;
    using Draw=FrameFullscreen::DrawFacts;
    Draw::State state{};
    Draw in{.width=320,.height=180,.factors=0x02523930,.own_constants=true,.state=&state};
    std::array<float,4> white{};
    std::span<const u8> bytes;
    u64 cb{};
    if (hdr) {
        if (!global || f.hdr.upscaling || !f.hdr.display || !f.hdr.route ||
            !f.overlays.known || f.overlays.target!=f.post2.target.storage ||
            f.hdr.source.storage!=f.post2.target.storage) return HandBack("hdr_route");
        state={R<u64>(global+0x838),R<u64>(rd+0x3ca8),R<u64>(rd+0x3bf8),R<u64>(global+0x3c20),5,0,4};
        in.ps=R<u64>(global+0xff8);
        in.target=R<u64>(rd+0x2f8);
        in.inputs[0]=watch.inputs[0];
        in.input_count=1;
        cb=R<u64>(rd+0x18a70);
        white[0]=f.hdr.white;
        bytes={reinterpret_cast<const u8*>(white.data()),sizeof(white)};
    } else {
        const auto& step=watch.aa.draws[index];
        if (seen.vs!=step.vertex || seen.ps!=step.fragment ||
            !((index==0 ? 1u : 4u)&seen.samplers)) return HandBack("aa_shader_or_sampler");
        state={watch.vertex[index],R<u64>(smaa+0xe0),watch.raster,
            index==2 ? R<u64>(smaa+0xe8) : watch.depth,R<u32>(ctx+0x4480),R<u32>(ctx+0x46e8),1};
        in.ps=watch.pixel[index];
        in.target=watch.outputs[static_cast<u32>(step.target)];
        in.input_count=step.count;
        for (u32 j=0;j<step.count;++j)
            in.inputs[frame_passes::ContextSlot(step,j)]=watch.inputs[static_cast<u32>(step.read[j])];
        cb=R<u64>(smaa+0xd0);
        bytes={reinterpret_cast<const u8*>(watch.aa.constants.data()),sizeof(watch.aa.constants)};
    }
    if (!seen.state || !seen.block || !seen.viewport || !seen.target || !state.vs || !in.ps ||
        !cb || R<u32>(cb+0x180)!=bytes.size() || in.target!=R<u64>(ctx+0x4488) ||
        state.vs!=R<u64>(ctx+0x4698) || in.ps!=R<u64>(ctx+0x4690) || R<u64>(ctx+0x130e0))
        return HandBack("state_or_block");
    for (u32 i=0;i<in.input_count;++i)
        if (!in.inputs[i] || in.inputs[i]!=R<u64>(ctx+0x980+8*i)) return HandBack("input_view");
    auto& d=triangle.draw;
    if (!FrameFullscreen::DescribeDraw(rd,ctx,in,d,cb,bytes)) return HandBack("description");
    std::array<u64,24> key{};
    if (!NativeDraw::FixedStateOf(ctx,&key) || key!=d.fixed_key) return HandBack("fixed_key");
    C8::DrawRecord record;
    if (!CG::DescribeWithColour(d,record,triangle.format)) {
        CG::NativeWhy why{};
        (void)CG::CanDrawNative(d,&why);
        return HandBack("unavailable_"+std::to_string(static_cast<unsigned>(why)));
    }
    if (u32(record.vs)!=seen.vs || u32(record.ps)!=seen.ps) return HandBack("compiled_program");
    if (hdr) {
        auto check=f;
        check.hdr.view_format=triangle.format;
        check.allowOverlays=true;
        const char* why=nullptr;
        auto plan=ds::PlanDisplay(check,why);
        if (!plan) return HandBack(why ? why : "plan");
        auto table=ds::CommandsFor(*plan,check,why);
        if (!table || plan->hdr.constants!=white) return HandBack("conversion");
        if (const auto* error=ds::CompareDraw(table->steps[ds::StepHdr],check,seen)) return HandBack(error);
    } else if (triangle.format!=(index==1 ? ds::WeightsFormat : ds::SceneFormat)) {
        return HandBack("aa_format");
    }
    return true;
}
} // namespace

bool DisplayDraw(u64 ctx,u64 smaa,u64 global) {
    if (DisplayMode()<2 || watch.done || !watch.started || watch.fallback || ctx!=watch.ctx ||
        !watch.count || watch.count>3 || (smaa==0 && watch.count!=3)) return false;
    auto& t=triangle;
    t.index=smaa ? watch.count-1 : 3;
    t.control=t.rescue=false;
    CountDraw("offered");
    if (!DescribeTriangle(ctx,smaa,global)) return false;
    static const bool exercise=On("TLG_M4_DISPLAY_EXERCISE");
    const auto epoch=watch.facts.interval;
    const bool replace=DisplayMode()==3;
    const bool drop=replace && exercise && epoch%16==t.index;
    if (replace) {
        // Timestamp only opt-in takeover attempts. Keep both timer
        // commands outside the discardable stage. Refusals always close
        // their ticket, but never count as a successful GPU sample.
        static const bool timing=On("TLG_M4_DISPLAY_TIMERS");
        render::gpu::PassTimer::Ticket sample;
        const Vkb::QueueScope lane{Vkb::GraphicsQueue};
        if(timing && Vkb::Device::Ready() && !drop && !Vkb::Stream::Staging()) {
            auto& counters=Counters();
            std::call_once(counters.clock,[&]{
                const auto& d=Vkb::Device::Instance();
                if(counters.timer.Make(d.GetDevice(),d.GetAllocator(),d.GetPhysicalDevice().getProperties().limits.timestampPeriod))
                    CountDraw("no_timer");
            });
            counters.timer.Poll([&](u32 site,std::span<const u64> ns){
                if(site>=4 || ns.empty())return;
                std::scoped_lock lock(counters.mutex);
                ++counters.triangles["gpu"][site];
                counters.triangles["gpu_ns"][site]+=ns.front();
            });
            NativeDraw::FlushPendingMaps();
            CG::FlushBatch();
            sample=counters.timer.Take(t.index);
            if(sample) Vkb::Stream::Defer(Vkb::Stream::Work::Other,[sample](vk::CommandBuffer cmd){
                Vkb::Stream::OwnMemoryOnly();
                Vkb::Stream::BreakPass(cmd);
                Counters().timer.Start(cmd,sample);
            });
        }
        const auto* why=IssueTriangle(true,drop);
        if(sample) {
            if(why) Counters().timer.Say(sample,4);
            Vkb::Stream::Defer(Vkb::Stream::Work::Other,[sample](vk::CommandBuffer cmd){
                Vkb::Stream::OwnMemoryOnly();
                Vkb::Stream::BreakPass(cmd);
                Counters().timer.Mark(cmd,sample,1);
                Counters().timer.Finish(cmd,sample,2);
            });
        }
        if (!why) {
            CountDraw("issued");
            if (!smaa) {
                Vkb::PublishConversion(t.draw.rtv[0].id);
                WatchHdrEnd(t.format);
            }
            return true;
        }
        if (!drop || std::string_view(why)!="exercise_discard") return HandBack(why);
        t.rescue=true;
        watch.fallback=true;
        CountDraw("discarded");
    } else if (epoch%4!=t.index) {
        return false;
    }
    NativeDraw::FlushPendingMaps();
    CG::FlushBatch();
    t.control=!replace && (epoch/4)%3==1;
    const O::Target target{.view_id=t.draw.rtv[0].id,.label=t.index};
    const O::Meta meta{.frame=DebugServer::PresentCount(),.view=(replace ? 0x174ull : 0x170ull)+t.index,
        .seq=epoch,.control=t.control,.queue=Vkb::GraphicsQueue,.keep_reference=true};
    const char* why=nullptr;
    t.check=O::Begin(std::span(&target,1),meta,why);
    if (!t.check) return HandBack(why ? why : "no_outcheck");
    return false;
}
void DisplayReferenceDone() {
    auto& t=triangle;
    auto* check=std::exchange(t.check,nullptr);
    if (!check) return;
    CG::FlushBatch();
    O::Reference(check);
    if (!t.control) {
        if (const auto* why=IssueTriangle(false,false)) {
            O::Abort(check,why);
            HandBack(why);
            return;
        }
    }
    O::Finish(check);
    CountDraw(t.control ? "omitted" : t.rescue ? "recovery_check" : "compared");
}

int Mode() {
    static const int mode = [] {
        const auto* env = std::getenv("TLG_M4_POST");
        if (!env) return 0;
        return std::string_view(env) == "check" ? 2 : std::string_view(env) == "1" ? 1 : 0;
    }();
    return mode;
}

void BeginScene(u64 device, u64 context, u64 view) {
    if (WatchDisplay()) {
        if (scene.epoch && !watch.done) Result(watch.started ? "skip_incomplete" : "skip_ineligible");
        watch = {};
    }
    const Ticket previous = scene.published;
    scene = {.epoch=scene.epoch+1, .device=device, .view=view, .async=context, .prior=previous};
    run.refused = "no_prepare";
}

void Lit(u64 device, u64 colour, u64 depth) {
    if (device == scene.device)
        scene.published = {device,scene.epoch,Picture(colour).storage,Picture(depth).storage};
}

void AntiAlias(u64 device, u64 source, u64 target, u32 mode) {
    scene.aa = 0;
    if (device == scene.device && mode == 2 && scene.target && scene.target == Picture(source).storage)
        scene.aa = Picture(target).storage;
}

void Prepare(const Inputs& f) {
    Run& r = run;
    r.in = f;
    r.async.reset();
    r.pyramid.reset();
    r.finish.reset();
    r.roles = {};
    r.next = f.mode == 3 ? Total-1 : 0;
    r.refused = "outside_site";
    if (!Vkb::On() || !scene.epoch || scene.device != f.device || f.second) return;
    if (scene.view != f.view) { r.refused = "different_view"; return; }
    r.refused = "output_route";
    if (!SupportedSite(R<u8>(f.device+0x18a51) != 0, R<u64>(f.device+0x8930) != 0)) return;
    r.refused = "bloom_off";
    if (!(f.flags & 0x10)) return;
    r.refused = "context";
    const bool async = f.mode == 0;
    if (async) {
        if (f.context != scene.async || scene.prepared || !(f.flags & 0x20)) return;
        scene.prepared = true;
        r.queue = NativeDraw::AsyncContextQueue(f.context);
        if (!r.queue || r.queue > 64) return;
    } else {
        if (f.mode != 3 || f.context != R<u64>(f.device+0x2d8)) return;
        r.queue = Vkb::GraphicsQueue;
    }
    const auto role = [&](Role k, u64 v) {
        r.roles[static_cast<u32>(k)] = v;
        return Picture(v);
    };
    const u64 block = R<u64>(f.device+0x34b0);
    if (!block) { r.refused = "missing_block"; return; }
    const u64 bytes = R<u32>(block+0x180);
    const u64 id = (1ull<<62) | R<u64>(block+0x10);
    const auto target = role(Role::Target, R<u64>(f.post+0x1518));
    r.refused = nullptr;
    if (async) {
        frame_passes::PostFacts a{.interval=scene.prior.epoch};
        a.lit = role(Role::Lit, f.lit);
        a.depth = role(Role::Depth, f.depth);
        if (scene.prior.device == f.device && scene.prior.epoch+1 == scene.epoch) {
            if (a.lit.storage == scene.prior.colour) a.lit.made = a.interval;
            if (a.depth.storage == scene.prior.depth) a.depth.made = a.interval;
        }
        a.motion = role(Role::Motion, f.motion);
        a.fog = role(Role::Fog, f.fog);
        a.dofY = role(Role::DofY,R<u64>(f.post+0x1538));
        a.dofX = role(Role::DofX,R<u64>(f.post+0x1560));
        a.target = target;
        a.block = id;
        a.blockBytes = bytes;
        r.async = TlgPostStages()->async(a,r.refused,0);
        if (r.async) scene.target = target.storage;
    } else {
        frame_passes::FinishFacts b{.interval=scene.epoch,.picture=scene.prior.epoch};
        b.colour = role(Role::Colour,f.lit);
        b.bloom = role(Role::Bloom,R<u64>(f.post+0x180));
        if (scene.aa && scene.aa == b.colour.storage) b.colour.made = b.interval;
        if (scene.committed == (1u<<(Total-1))-1 && scene.bloom && scene.bloom == b.bloom.storage)
            b.bloom.made = b.picture;
        b.remap0 = role(Role::Remap0,f.remap0);
        b.remap1 = role(Role::Remap1,f.remap1);
        b.target = target;
        b.block = id;
        b.blockBytes = bytes;
        if (scene.target != target.storage) r.refused = "target_replaced";
        else r.finish = TlgPostStages()->finish(b,r.refused,0);
        if (WatchDisplay() && watch.started && !watch.done && r.finish) watch.facts.post2=b;
        scene.aa = 0;
    }
}

void Pyramid(const u64* inputs, u32 wide) {
    auto& r = run;
    if (!r.async || r.refused) return;
    const auto p = r.in.post;
    r.textures = {0, R<u64>(p+0x118), R<u64>(p+0x1e8), R<u64>(p+0x250), R<u64>(p+0x180), inputs[0], inputs[2], inputs[4]};
    bloom::Facts f{};
    for (u32 i=1;i<8;++i) {
        const auto pic = Picture(r.textures[i]);
        f.tex[i] = {pic.shape,pic.levels,pic.storage};
    }
    for (u32 i=0;i<2;++i) {
        const u64 cb = R<u64>(p+0x2d0+i*0x20);
        if (cb) f.brightBytes[i] = R<u32>(cb+0x180);
    }
    f.blurBytes.fill(f.brightBytes[0]);
    r.pyramid = TlgPostStages()->pyramid(f,r.refused,0,{},wide!=0);
    if (r.pyramid) scene.bloom = f.tex[static_cast<u32>(Tex::Y)].storage;
}

bool Dispatch(u32 step, u64 shader, u32 x, u32 y) {
    Run& r = run;
    auto& c = Counters();
    if (step >= Total) return Fail("step_outside_table");
    ++c.seen[step];
    if (r.refused) return Fail(std::to_string(step)+"_"+r.refused);
    if (step != r.next || (step < Total-1 ? !r.async : !r.finish)) {
        r.refused = "step_order";
        return Fail(r.refused);
    }
    ++r.next;
    if (R<u64>(r.in.context + (r.queue ? 0x1d10 : 0x4670)) != shader) return Fail("shader_changed");
    if (!Describe(r,step,shader,x,y)) return false;
    const Vkb::QueueScope lane{r.queue};
    NativeDraw::FlushPendingMaps();
    bool discarded=false;
    if (Mode() == 1) {
        if (Issue(r,step,true,&discarded)) {
            ++c.issued[step];
            scene.committed |= 1u<<step;
            return true;
        }
        // Never retry an unexpected refusal. In exercise mode a discarded
        // private command is safe to compare to the actual game fallback.
        if (!discarded) return false;
    } else {
        scene.committed |= 1u<<step;
        if (scene.epoch % Total != step) return false;
    }
    r.probe = step;
    static const bool controls = On("TLG_M4_POST_CONTROL");
    r.spoil = !discarded && controls && (scene.epoch / Total) % 2;
    std::array<O::Target,4> targets{};
    u32 count = 0;
    for (auto& s : r.desc.slots) if (s.kind == 4)
        targets[count++] = {.view_id=s.object.id, .label=step};
    const O::Meta meta{.frame=DebugServer::PresentCount(),.view=(discarded ? 0x190u : 0x150u)+step,.seq=scene.epoch,
                       .control=r.spoil,.queue=r.queue,.keep_reference=true};
    const char* why = nullptr;
    r.check = O::Begin(std::span(targets.data(),count),meta,why);
    if (!r.check) return Fail(why ? why : "outcheck");
    r.ref = {};
    CP::SetReferenceSink(&r.ref, r.queue != Vkb::GraphicsQueue);
    return false;
}

void AfterGame() {
    auto& r = run;
    if (!r.check) return;
    CP::SetReferenceSink(nullptr);
    auto* check = std::exchange(r.check,nullptr);
    auto& c = Counters();
    const auto step = r.probe;
    const Vkb::QueueScope lane{r.queue};
    O::Reference(check);
    C8::DrawRecord ours;
    if (r.ref.draws.size() != 1 || !CP::DescribeNative(r.desc,ours)) {
        O::Abort(check,"reference_missing");
        Fail("reference_missing");
        return;
    }
    if (C8::SameContent(ours,r.ref.draws.front())) ++c.equal[step];
    else ++c.different[step];
    if (r.spoil) r.desc.x = r.desc.y = 1;
    if (!Issue(r,step,false)) {
        O::Abort(check,"post_failed");
        return;
    }
    O::Finish(check);
    ++c.checked[step];
    if (r.spoil) ++c.spoiled[step];
}

nlohmann::json Report() {
    auto& c = Counters();
    std::scoped_lock lock(c.mutex);
    nlohmann::json out{{"mode",Mode()},{"refused",c.refused}};
    if (WatchDisplay()) {
        out["display"] = c.display;
        out["display_formats"] = c.formats;
        out["display_mode"] = DisplayMode();
        out["triangles"] = c.triangles;
    }
    if (Mode() == 2 || DisplayMode()==3 || On("TLG_M4_POST_EXERCISE")) out["pictures"] = O::Report();
    for (u32 i=0;i<Total;++i)
        out["commands"].push_back({{"seen",c.seen[i].load()},{"issued",c.issued[i].load()},{"checked",c.checked[i].load()},
            {"spoiled",c.spoiled[i].load()},{"discarded",c.discarded[i].load()},{"equal",c.equal[i].load()},{"different",c.different[i].load()}});
    return out;
}
} // namespace Core::PostOwn

#include "native/post_live/temporal.inc"
