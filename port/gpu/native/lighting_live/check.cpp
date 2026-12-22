// SPDX-License-Identifier: GPL-2.0-or-later
#include "lighting_live/check.h"
#include "lighting_live/graph.h"
#include "native/native_guest.h"
#include "geometry_live/own.h"
#include "shadow_live/serial.h"
#include "lighting_live/own.h"
#include "lighting/reader.h"
#include "native/native_draw.h"
#include "native/native_vkb.h"
#include "native/native_vkb_aa.h"
#include "native/native_vkb_stream.h"
#include "native/native_vkb_lighting.h"
#include "native/native_vkb_objects.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "native/vkb_core/vkb_device.h"
#include "native/native_debug_server.h"
#include "render_gpu/timer.h"
#include <nlohmann/json.hpp>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace Core::LightingOwn {
namespace S=Vkb::Stream;
namespace L=Vkb::DeferredInputs;
using namespace lighting;
namespace {
constexpr auto At=[](auto role){return static_cast<std::size_t>(role);};
constexpr u32 ids[]={0xc7bc26c4,0xf3d1253d,0x775d0654};
constexpr auto Format=vk::Format::eB10G11R11UfloatPack32;
const vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor,0,1,0,1};
const vk::ImageSubresourceLayers layer{vk::ImageAspectFlagBits::eColor,0,0,1};
struct Programs {
    std::mutex lock;
    std::shared_ptr<Encoder> encoder;
    std::array<std::vector<u32>,3> code;
    bool conflict{};
};
Programs& shaders() {
    // Same lifetime as the rest of the device's compute pipeline cache.
    static auto* p=new Programs;
    return *p;
}
void Barrier(vk::CommandBuffer cb) {
    const vk::MemoryBarrier2 m{
        .srcStageMask=vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask=vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask=vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask=vk::AccessFlagBits2::eMemoryRead|vk::AccessFlagBits2::eMemoryWrite};
    cb.pipelineBarrier2({.memoryBarrierCount=1,.pMemoryBarriers=&m});
}
std::atomic<u64> attempted{},issued{};
bool On(const char* key);
enum Mode : unsigned { Game, Compare, Own, Early, Late };
constexpr const char* names[]={"game","check","own","early","late"};
std::atomic<Mode> request{Game};
std::atomic<u64> frameReads{},publications{},refused{},early{},late{},raced{},unready{};
thread_local std::shared_ptr<Producers> publication;
struct Count {
    std::atomic<u64> calls{}, gpu{}, ticks{};
};
enum Path : unsigned { Original, Replacement, Recovery };
Count stats[3], tileStats[3];
std::atomic<u64> tileEarly{},tileLate{};
gpu::PassTimer& tileTimer() {
    static auto* p=new gpu::PassTimer;
    return *p;
}
gpu::PassTimer& timer() {
    static auto* p=new gpu::PassTimer;
    return *p;
}
bool CanReplace() {
    static const bool enabled=On("TLG_LIGHT_OWN");
    return enabled;
}
void Register() {
    static const bool init=[] {
        request=On("TLG_LIGHT_CHECK")?Compare:Own;
        auto& d=Vkb::Device::Instance();
        if (GraphOn()) tileTimer().Make(d.GetDevice(),d.GetAllocator(),d.GetPhysicalDevice().getProperties().limits.timestampPeriod);
        timer().Make(d.GetDevice(),d.GetAllocator(),d.GetPhysicalDevice().getProperties().limits.timestampPeriod);
        DebugServer::Register("/light_own","S14 three dispatches, ?mode=game|check|own|early|late",
            [](const auto& args) {
                if (auto it=args.find("mode");it!=args.end() && CanReplace()) {
                    for (unsigned i=0;i<5;++i) if (it->second==names[i]) request=Mode(i);
                }
                nlohmann::json result={{"mode",names[request.load()]},{"attempted",attempted.load()},
                    {"frame_reads",frameReads.load()},{"checks",issued.load()},{"refused",refused.load()},{"early",early.load()},
                    {"late",late.load()},{"raced",raced.load()},{"unready",unready.load()}};
                unsigned i=0;
                for (auto k:{"game","native","recovery"}) {
                    auto& s=stats[i++];
                    result[k]={{"dispatches",s.calls.load()},{"gpu",s.gpu.load()},{"ns",s.ticks.load()}};
                }
                if (GraphOn()) {
                    GraphReport(result);
                    result["tile_early"]=tileEarly.load();
                    result["tile_late"]=tileLate.load();
                    unsigned path=0;
                    for (auto k:{"game","native","recovery"}) {
                        auto& t=tileStats[path++];
                        result["tiles"][k]={{"dispatches",t.calls.load()},{"gpu",t.gpu.load()},{"ns",t.ticks.load()}};
                    }
                }
                return result;
            });
        return true;
    }();
    (void)init;
}
void Refuse(const char* reason) {
    const auto k=++refused;
    if (k<10 || k%30==0) std::fprintf(stderr,"light-check refused=%llu reason=%s\n",(unsigned long long)k,reason);
}
bool On(const char* key) {const auto* e=std::getenv(key);return e && e[0]=='1';}
template <typename F> bool Guard(F&& fn) {
    return NativeDraw::GuardedCall([](void* p){(*static_cast<F*>(p))();},&fn);
}
} // namespace

void BeginAtlas() {
    publication=std::make_shared<Producers>();
    publication->id=++publications;
}
std::shared_ptr<Producers> Atlas() { return publication; }
void Geometry(u64 camera) {
    if (publication) publication->Geometry(camera);
}

bool Checking() {
    static const bool enabled=(On("TLG_LIGHT_CHECK") || CanReplace()) && On("TLG_LIGHT_PUBLISH");
    return enabled;
}
void ProgramSeen(u32 hash,std::span<const u32> module) {
    if (!Checking()) return;
    Module(hash,module);
    for (unsigned i=0;i<3;++i) if (ids[i]==hash) {
        auto& p=shaders();
        std::scoped_lock lock{p.lock};
        auto& code=p.code[i];
        if (code.empty()) code.assign(module.begin(),module.end());
        else if (!std::ranges::equal(code,module)) p.conflict=true;
    }
}

class Trial {
public:
    // Only host-side immutable data after attachment. The job owns the
    // comparison until the last command completes, even on cancellation.
    std::shared_ptr<Encoder> encoder;
    std::shared_ptr<const Packet> packet;
    Bindings actual;
    vk::Image original{},scratch{};
    vk::ImageView view{};
    VmaAllocation allocation{};
    gpu::HostBuffer read;
    vk::Extent3D extent{};
    u32 Pixels{};
    u64 Size{}; ///< bytes of one picture
    u64 serial{},release{};
    bool spoil{},tile{};
    std::shared_ptr<Route> route;
    std::array<std::array<u32,3>,3> grid{};
    gpu::PassTimer& Timer() const { return tile?tileTimer():timer(); }
    Mode mode{};
    Decision choice;
    std::shared_ptr<Producers> producers;
    u64 camera{};
    std::array<std::vector<u8>,2> constants;
    std::array<u64,2> addresses{};
    u64 tileBlock{}; // guest object, valid only during the enclosing tile call
    std::array<u32,3> groups{};
    gpu::PassTimer::Ticket time;
    bool Ready() const {
        return producers && producers->Ready(camera) &&
            (!GraphOn() || mode!=Own || (route && (tile || route->computed.load())));
    }
    std::atomic<unsigned> recorded{};
    std::array<std::atomic<u64>,3> clock{};
    ~Trial() {
        if (time) Timer().Give(time);
        auto& d=Vkb::Device::Instance();
        if (view) d.GetDevice().destroyImageView(view);
        if (scratch) vmaDestroyImage(d.GetAllocator(),static_cast<VkImage>(scratch),allocation);
    }
    bool Make() {
        auto& d=Vkb::Device::Instance();
        if (!read.Make(d.GetAllocator(),Size*6,gpu::HostBuffer::For::Reading)) return false;
        const vk::ImageCreateInfo ci{.imageType=vk::ImageType::e2D,.format=Format,.extent=extent,
            .mipLevels=1,.arrayLayers=1,.samples=vk::SampleCountFlagBits::e1,
            .usage=vk::ImageUsageFlagBits::eTransferDst|vk::ImageUsageFlagBits::eTransferSrc|vk::ImageUsageFlagBits::eStorage};
        VmaAllocationCreateInfo alloc{};
        alloc.usage=VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        VkImage h{};
        if (vmaCreateImage(d.GetAllocator(),reinterpret_cast<const VkImageCreateInfo*>(&ci),&alloc,&h,&allocation,nullptr)!=VK_SUCCESS) return false;
        scratch=vk::Image{h};
        const auto v=d.GetDevice().createImageView({.image=scratch,.viewType=vk::ImageViewType::e2D,
            .format=Format,.subresourceRange=range});
        if (v.result!=vk::Result::eSuccess) return false;
        view=v.value;
        return true;
    }
    void Report() const {
        const auto* data=read.As<u32>();
        u32 diff[3]{}, first[3]{Pixels,Pixels,Pixels};
        for (u32 j=0;j<3;++j) for (u32 i=0;i<Pixels;++i)
            if (data[(2*j)*Pixels+i]!=data[(2*j+1)*Pixels+i]) {
                if (!diff[j]++) first[j]=i;
            }
        std::fprintf(stderr,"light-check serial=%llu control=%d stages=%u,%u,%u first=%u,%u,%u timeline=%llu,%llu,%llu atlas=%llu producers=%u camera=%d\n",
            (unsigned long long)serial,int(spoil),diff[0],diff[1],diff[2],first[0],first[1],first[2],
            (unsigned long long)clock[0].load(),(unsigned long long)clock[1].load(),(unsigned long long)clock[2].load(),
            (unsigned long long)(producers?producers->id:0),producers?producers->mask.load():0,Ready());
    }
};
namespace {
thread_local std::shared_ptr<Trial> current;
thread_local unsigned next{};
thread_local std::vector<std::shared_ptr<Trial>> pending;
void Poll() {
    if (pending.empty()) return;
    const auto completed=S::CompletedValue();
    std::erase_if(pending,[&](const auto& t){
        if (t->recorded.load()!=7) return false;
        for (auto& v:t->clock) if (!v.load() || v.load()>completed) return false;
        t->Report();
        return true;
    });
}
}

int GraphMode() { return static_cast<int>(request.load()); }

void StartTiles(u64 rd,u64 camera,u64 targets) {
    Register();
    tileTimer().Poll([](u32 path,std::span<const u64> ns){
        if (path<3 && !ns.empty()) {
            tileStats[path].ticks+=ns[0];
            ++tileStats[path].gpu;
        }
    });
    next=0;
    current.reset();
    const auto mode=request.load();
    if (mode==Compare || Vkb::Aa::On()) return;
    auto t=std::make_shared<Trial>();
    t->tile=true;
    t->release=S::GameReleaseSeq(Vkb::GraphicsQueue)+1;
    t->camera=camera;
    t->producers=Atlas();
    t->mode=mode;
    auto r=CurrentRoute(camera);
    if (!r || mode==Game || mode==Early) {
        if (mode!=Game) t->mode=Early;
        current=std::move(t);
        return;
    }
    t->route=r;
    Facts f{};
    f.stamp=r->inputs.stamp;
    if (!Guard([&]{
        Lighting::ReadFacts(rd,camera,targets,f);
        using NativeGuest::R;
        t->tileBlock=R<u64>(R<u64>(targets+0x38)+0x150);
    })) return Refuse("tile publication");
    if (!r->publication || !DepthMatches(r->publication->id,camera,f)) return Refuse("changed S6 before tiles");
    if (const auto* e=GeometryOwn::ExitFor(camera)) f.lights=e->last.has_value();
    if (f.images!=r->inputs.images || f.buffers!=r->inputs.buffers ||
        f.tile_constants!=r->inputs.tile_constants || f.tile_programs!=r->inputs.tile_programs)
        return Refuse("changed tile facts");
    auto made=Plan(f,Reach::Tiles);
    if (!ok(made)) return Refuse(std::get<Refusal>(made).detail.c_str());
    const auto& d=std::get<Deferred>(made);
    if (d.passes.size()!=6) return Refuse("incomplete tile plan");
    L::Sources sources({f.stamp,t->release,f.stamp.frame});
    auto peek=[](Vkb::ContentAsk ask) {
        Vkb::ContentFacts c{};
        Vkb::PeekContents({&ask,1},{&c,1});
        return c;
    };
    for (auto role:{Buffer::TileLists,Buffer::TileLights,Buffer::TileProbes,Buffer::Lights,
            Buffer::Spots,Buffer::Probes,Buffer::Arguments,Buffer::TileDepths,Buffer::TileMarks,Buffer::MoreProbes}) {
        const auto& b=d.buffers[At(role)];
        if (!sources.Add(role,b,peek({b.address,b.bytes}))) return Refuse(NameOf(role));
    }
    for (auto role:{Image::Depth,Image::DepthDrawn,Image::Surface3}) {
        const auto& x=d.images[At(role)];
        const auto type=L::ViewType(role);
        vk::ImageView v{};
        vk::Image img{};
        if (!Vkb::ViewForCompute(x.view,type,{},v,&img) ||
            !sources.Add(role,x,peek({.view=x.view}),v,img,type)) return Refuse(NameOf(role));
    }
    auto h=std::move(sources).Seal({f.stamp,S::GameReleaseSeq(Vkb::GraphicsQueue)+1,f.stamp.frame},{},{});
    if (!h.pins) return Refuse("tile storage changed");
    t->actual=r->actual=h.bound;
    std::string why;
    r->tiles=TilePacket::Prepare(Vkb::Device::Instance().GetAllocator(),*r->gpu,d,std::move(h),why);
    if (!r->tiles) return Refuse(why.c_str());
    for (unsigned j=0;j<3;++j) t->grid[j]=d.passes[j].groups;
    const auto* src=reinterpret_cast<const u8*>(d.tile_constants.data());
    t->constants[0].assign(src,src+sizeof(d.tile_constants));
    if (!r->order->Begin(Chain::Overlay)) return Refuse("tile entry order");
    current=std::move(t);
}

void FinishTiles() { Finish(); }

void Start(u64 rd,u64 camera,u64 targets) {
    if (!Checking()) return;
    Register();
    timer().Poll([](u32 path,std::span<const u64> ns){
        if (path<3 && !ns.empty()) {
            stats[path].ticks+=ns[0];
            ++stats[path].gpu;
        }
    });
    Poll();
    current.reset();
    next=0;
    auto joined=GraphOn()?CurrentRoute(camera):nullptr;
    auto sourcesThisFrame=std::move(publication);
    // In the two-light cave comparison wait for both shadow producers.
    // A one-light loading window must not exhaust the comparison budget.
    if (On("TLG_LIGHT_CHECK_TWO") && !ShadowOwn::BothStarted()) return;
    const Mode mode=request.load();
    if (mode==Compare && (issued.load()>=32 || pending.size()>=3)) return;
    const auto id=++attempted;
    const auto release=S::GameReleaseSeq(Vkb::GraphicsQueue)+1;
    auto t=std::make_shared<Trial>();
    t->serial=id;
    t->release=release;
    t->mode=mode;
    t->producers=std::move(sourcesThisFrame);
    t->camera=camera;
    if (mode==Game || mode==Early) {
        current=std::move(t);
        return;
    }
    Vkb::TrackContents();
    auto& p=shaders();
    std::shared_ptr<Encoder> encoder;
    {
        std::scoped_lock lock{p.lock};
        if (p.conflict) return Refuse("program variants");
        if (!p.encoder) {
            for (const auto& words:p.code) if (words.empty()) return Refuse("pipeline warmup");
            TlgLightingEncoder(encoder);
            for (unsigned i=0;i<3;++i)
                if (auto* why=encoder->Add(ids[i],p.code[i])) return Refuse(why);
            p.encoder=encoder;
        }
        encoder=p.encoder;
    }
    // This graph is confined to this publication. No key carries over
    // between frames, even if the same guest addresses reappear.
    Facts facts{};
    facts.stamp={id,id,NativeDraw::NextSeq()};
    if (!Guard([&]{Lighting::ReadFacts(rd,camera,targets,facts);}))
        return Refuse("scene facts");
    if (mode==Own && GraphOn() && (!t->producers || !DepthMatches(t->producers->id,camera,facts)))
        return Refuse("changed S6 before lighting");
    if (const auto* exit=GeometryOwn::ExitFor(camera)) {
        facts.lights=exit->last.has_value();
        if (exit->secondary!=bool(facts.second_list)) return Refuse("changed secondary list");
    }
    if (!facts.width || !facts.height) return Refuse("no dimensions");
    t->extent=vk::Extent3D{facts.width,facts.height,1};
    t->Pixels=facts.width*facts.height,t->Size=u64(t->Pixels)*4;
    auto result=Plan(facts,Reach::Lighting);
    if (!ok(result)) return Refuse(std::get<Refusal>(result).detail.c_str());
    const auto& d=std::get<Deferred>(result);
    if (d.passes.size()!=3) return Refuse("inactive view");
    std::array<std::vector<u8>,2> constants;
    std::array<vk::Sampler,16> samplers{};
    if (!Guard([&]{
        for (unsigned i=0;i<2;++i) constants[i]=Lighting::ReadConstants(facts.buffers[i]);
        const auto look=Vkb::Aa::ForSampler(Vkb::Aa::LookFor(0),false);
        for (auto k:d.passes.back().program->samplers)
            samplers[k]=Vkb::SamplerFor(d.samplers[k],false,look.bias_q,look.aniso);
    })) return Refuse("constants or samplers");
    L::Sources sources({facts.stamp,release,id});
    const auto peek=[](Vkb::ContentAsk ask) {
        Vkb::ContentFacts c{};
        Vkb::PeekContents({&ask,1},{&c,1});
        return c;
    };
    for (unsigned i=At(Buffer::Table);i<=At(Buffer::Arguments);++i) {
        const auto& f=d.buffers[i];
        if (!sources.Add(Buffer(i),f,peek({f.address,f.bytes}))) return Refuse(NameOf(Buffer(i)));
    }
    for (unsigned i=0;i<At(Image::DepthDrawn);++i) {
        const auto& f=d.images[i];
        const auto type=L::ViewType(Image(i));
        vk::ImageView v{};
        vk::Image img{};
        if (!Vkb::ViewForCompute(f.view,type,{},v,&img) ||
            !sources.Add(Image(i),f,peek({.view=f.view}),v,img,type)) return Refuse(NameOf(Image(i)));
    }
    const auto colour=At(Image::SceneColour);
    Vkb::ViewImage image{};
    if (!Vkb::ViewImageFor(d.images[colour].view,image) || image.width!=facts.width ||
        image.height!=facts.height || image.samples!=1 || image.format!=Format ||
        image.range.baseMipLevel || image.range.baseArrayLayer ||
        (image.view_format!=vk::Format::eUndefined && image.view_format!=Format))
        return Refuse("scene colour format");
    auto h=std::move(sources).Seal({facts.stamp,S::GameReleaseSeq(Vkb::GraphicsQueue)+1,id},
                                   std::move(constants),samplers);
    if (!h.pins || image.image!=h.images[colour].image) return Refuse("owner changed");
    if (mode==Own && GraphOn()) {
        if (!joined || !joined->tiles || !joined->Fits(facts,h.bound))
            return Refuse("unjoined mask, tiles or camera");
        t->route=joined;
    }
    t->encoder=std::move(encoder);
    t->constants=h.constants;
    t->addresses={facts.buffers[0].address,facts.buffers[1].address};
    t->groups=d.passes.back().groups;
    t->actual=h.bound;
    t->original=image.image;
    if (mode==Compare) {
        if (!t->Make()) return Refuse("private target allocation");
        h.images[colour].image=t->scratch;
        h.bound.images[colour]=t->view;
    }
    std::string why;
    t->packet=t->encoder->Prepare(facts,std::move(h),why);
    if (!t->packet) return Refuse(why.c_str());
    t->spoil=issued.load()%4==3;
    current=std::move(t);
}
void Finish() {
    if (current) {
        if (next==3) {
            if (current->mode==Compare) {
                pending.push_back(current);
                ++issued;
            } else {
                if (current->mode==Early) ++(current->tile?tileEarly:early);
                if (current->mode==Late) ++(current->tile?tileLate:late);
                const bool commit=current->mode==Own &&
                    current->release==S::GameReleaseSeq(Vkb::GraphicsQueue)+1;
                if (!current->choice.Seal(commit) && commit) ++raced;
            }
        } else Refuse("incomplete dispatch sequence");
        current.reset();
    }
}

Pair Attach(u32 program,bool async,std::span<const vk::DescriptorImageInfo> images,
            vk::Buffer arguments,u64 offset,std::span<const vk::DescriptorBufferInfo> buffers,
            std::span<const vk::DescriptorImageInfo> samplers,
            const u8* offsets,u32 x,u32 y,u32 z) {
    if (!current) return {};
    const auto stop=[](const char* why){Refuse(why);current.reset();return Pair{};};
    constexpr u32 tileIds[]={0x9c667237,0xd3bcee20,0x63375a84};
    if (next>=3 || program!=(current->tile?tileIds:ids)[next] || async || Vkb::CurrentQueue()!=Vkb::GraphicsQueue ||
        S::GameReleaseSeq(Vkb::GraphicsQueue)+1!=current->release)
        return stop("different program, queue or release");
    if (current->mode==Game || current->mode==Early) return {current,next++};
    const auto& spec=*Find(program);
    const auto& roles=spec.images;
    if (buffers.size()!=spec.buffers.size()+(spec.descriptor_words?1:0)) return stop("buffer count");
    for (unsigned i=0;i<spec.buffers.size();++i) {
        const auto j=At(spec.buffers[i]);
        const auto& b=buffers[i];
        if (offsets[i]>b.range || b.offset>~u64{}-offsets[i]) return stop("buffer offset");
        const auto begin=b.offset+offsets[i], bytes=b.range-offsets[i];
        if (j<2 || j==At(Buffer::TileConstants)) {
            const auto c=current->tile ? 0u : j;
            const auto& saved=current->constants[c];
            if (bytes!=saved.size()) return stop("constant size");
            const auto* words=S::HostBytes(b.buffer,begin,bytes);
            // HostBytes sees the stream upload ring and imported memory.
            // R7 can instead bind the renderer's mapped frame ring. Only
            // read the published address if the actual descriptor proves
            // it is the very same window, including the pushed offset.
            if (!words) {
                auto address=current->addresses[c];
                if (current->tile) {
                    // TileCullDispatches renames the backing at UpdateSubresource,
                    // after publication. Only the binding may change here. Never
                    // derive the expected data from the renamed buffer.
                    const u64 block=current->tileBlock;
                    if (!block || !Guard([&]{
                        using NativeGuest::R;
                        address=u64(R<u32>(block+0x60)) | (u64(R<u32>(block+0x64)&255)<<32);
                    }) || !address || (current->addresses[0] && current->addresses[0]!=address))
                        return stop("tile constant version");
                    current->addresses[0]=address;
                }
                Vkb::BufferWindow w{};
                if (!address || !bytes || address>~u64{}-bytes ||
                    Vkb::ConstantHostRange(address,bytes)!=Vkb::HostRange::FrameRing ||
                    !Vkb::ConstantInRing(address,bytes,w) || w.buffer!=b.buffer || w.offset!=begin)
                    return stop(current->tile?"tile constants not mapped":j?"light constants not mapped":"view constants not mapped");
                words=reinterpret_cast<const u8*>(address);
                ++frameReads;
            }
            if (std::memcmp(words,saved.data(),bytes))
                return stop(current->tile?"changed tile constants":j?"changed light constants":"changed view constants");
        } else {
            const auto& expected=current->actual.buffers[j];
            if (b.buffer!=expected.buffer || begin!=expected.offset || bytes!=expected.bytes)
                return stop(NameOf(spec.buffers[i]));
        }
    }
    if (samplers.size()!=spec.samplers.size()) return stop("sampler count");
    for (unsigned i=0;i<samplers.size();++i)
        if (samplers[i].sampler!=current->actual.samplers[spec.samplers[i]]) return stop("sampler");
    if (current->tile && current->grid[next]!=std::array<u32,3>{x,y,z}) return stop("tile grid");
    if (!current->tile && next==2 && current->groups!=std::array<u32,3>{x,y,z}) return stop("dispatch grid");
    if (roles.size()!=images.size()) return stop("image count");
    for (unsigned i=0;i<images.size();++i)
        if (images[i].imageView!=current->actual.images[At(roles[i])])
            return stop("different image binding");
    const auto& a=current->actual.buffers[At(Buffer::Arguments)];
    if ((current->tile || next==2) ? bool(arguments) : arguments!=a.buffer || offset!=a.offset+(next?0:12))
        return stop("indirect arguments");
    if (current->route) {
        const auto step=Chain::Step((current->tile?Chain::Clear:Chain::Direct)+next);
        if (!current->route->order->Begin(step)) return stop("incomplete graph");
    }
    return {current,next++};
}

bool Pair::Comparing() const { return run && run->mode==Compare; }

bool Pair::Describe(S::UseSink& sink) const {
    // Attach checked external image views and sampler identity. The
    // original resource list stays in the contract on either decision.
    if (!run || stage>=3) return false;
    if (run->mode==Game || run->mode==Early) return true;
    const auto visit=[&](const auto& b,bool write) {
        sink.Add(S::BufferUse(b.buffer,b.offset,b.bytes,write));
    };
    if (run->tile) {
        if (!run->route || !run->route->tiles) return false;
        run->route->tiles->VisitBuffers(stage,visit);
    } else {
        if (!run->packet || !run->original) return false;
        run->packet->VisitBuffers(stage,visit);
        // Deferred colour preserves pixels of the prior version.
        sink.Add(S::ImageUse(run->original,false));
        if (Comparing()) {
            if (!run->scratch || !run->read.Handle()) return false;
            sink.Add(S::ImageUse(run->scratch,true));
            sink.Add(S::ImageUse(run->scratch,false));
            sink.Add(S::BufferUse(run->read.Handle(),2*stage*run->Size,2*run->Size,true));
        }
    }
    return true;
}

bool Pair::Replace(vk::CommandBuffer cb,u32& stamp) const {
    if (run->mode==Compare) return false;
    S::KeepForCommand(run);
    const bool ready=run->Ready();
    const bool own=run->choice.Record(ready);
    const auto path=own?Replacement:run->mode==Game?Original:Recovery;
    if (stage==0) {
        if (!ready && run->mode==Own) ++unready;
        run->time=run->Timer().Take(path);
        run->Timer().Start(cb,run->time);
    }
    ++(run->tile?tileStats:stats)[path].calls;
    if (own) {
        stamp=S::Stamp(cb);
        if (auto& r=run->route) {
            r->order->Sync(cb,Chain::Step((run->tile?Chain::Clear:Chain::Direct)+stage));
            if (run->tile) {
                r->tiles->Record(cb,*r->gpu,stage);
                if (stage==2) r->computed.store(true);
                return true;
            }
        }
        run->encoder->RecordStage(cb,*run->packet,stage);
    }
    return own;
}

void Pair::Before(vk::CommandBuffer cb) const {
    if (run->mode!=Compare) return;
    S::KeepForCommand(run);
    if (stage) return;
    Barrier(cb);
    const vk::ImageMemoryBarrier2 layout{
        .srcStageMask=vk::PipelineStageFlagBits2::eAllCommands,
        .dstStageMask=vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask=vk::AccessFlagBits2::eTransferWrite,
        .oldLayout=vk::ImageLayout::eUndefined,.newLayout=vk::ImageLayout::eGeneral,
        .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
        .image=run->scratch,.subresourceRange=range};
    cb.pipelineBarrier2({.imageMemoryBarrierCount=1,.pImageMemoryBarriers=&layout});
    cb.copyImage(run->original,vk::ImageLayout::eGeneral,run->scratch,vk::ImageLayout::eGeneral,
                 vk::ImageCopy{layer,{},layer,{},run->extent});
    Barrier(cb);
}
void Pair::After(vk::CommandBuffer cb) const {
    if (run->mode!=Compare) {
        if (stage==2) {
            run->Timer().Mark(cb,run->time,1);
            run->Timer().Finish(cb,run->time,2);
            run->time={};
        }
        return;
    }
    Barrier(cb);
    run->encoder->RecordStage(cb,*run->packet,stage);
    Barrier(cb);
    if (run->spoil && stage==2) {
        cb.clearColorImage(run->scratch,vk::ImageLayout::eGeneral,vk::ClearColorValue{},range);
        Barrier(cb);
    }
    for (unsigned i=0;i<2;++i) cb.copyImageToBuffer(i?run->scratch:run->original,
        vk::ImageLayout::eGeneral,run->read.Handle(),
        vk::BufferImageCopy{.bufferOffset=(2*stage+i)*run->Size,.imageSubresource=layer,.imageExtent=run->extent});
    Barrier(cb);
    S::WhenValue([t=run,i=stage](u64 value){t->clock[i].store(value);});
    run->recorded.fetch_or(1u<<stage);
}
} // namespace Core::LightingOwn
