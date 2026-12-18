// SPDX-License-Identifier: GPL-2.0-or-later
#include "lighting_live/check.h"
#include "shadow_live/serial.h"
#include "lighting_live/own.h"
#include "lighting/reader.h"
#include "native/native_draw.h"
#include "native/native_vkb.h"
#include "native/native_vkb_aa.h"
#include "native/native_vkb_stream.h"
#include "native/native_vkb_lighting.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "native/vkb_core/vkb_device.h"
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
constexpr u32 Width=320, Height=180, Pixels=Width*Height;
constexpr u64 Size=Pixels*4;
constexpr auto Format=vk::Format::eB10G11R11UfloatPack32;
const vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor,0,1,0,1};
const vk::ImageSubresourceLayers layer{vk::ImageAspectFlagBits::eColor,0,0,1};
const vk::Extent3D extent{Width,Height,1};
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
void Refuse(const char* reason) {
    static std::atomic<u64> n{};
    const auto k=++n;
    if (k<10 || k%30==0) std::fprintf(stderr,"light-check refused=%llu reason=%s\n",(unsigned long long)k,reason);
}
bool On(const char* key) {const auto* e=std::getenv(key);return e && e[0]=='1';}
template <typename F> bool Guard(F&& fn) {
    return NativeDraw::GuardedCall([](void* p){(*static_cast<F*>(p))();},&fn);
}
} // namespace

bool Checking() {
    static const bool enabled=On("TLG_LIGHT_CHECK") && On("TLG_LIGHT_PUBLISH");
    return enabled;
}
void ProgramSeen(u32 hash,std::span<const u32> module) {
    if (!Checking()) return;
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
    u64 serial{},release{};
    bool spoil{};
    std::atomic<unsigned> recorded{};
    std::array<std::atomic<u64>,3> clock{};
    ~Trial() {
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
        std::fprintf(stderr,"light-check serial=%llu control=%d stages=%u,%u,%u first=%u,%u,%u timeline=%llu,%llu,%llu\n",
            (unsigned long long)serial,int(spoil),diff[0],diff[1],diff[2],first[0],first[1],first[2],
            (unsigned long long)clock[0].load(),(unsigned long long)clock[1].load(),(unsigned long long)clock[2].load());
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

void Start(u64 rd,u64 camera,u64 targets) {
    if (!Checking()) return;
    Poll();
    // In the two-light cave comparison wait for both shadow producers.
    // A one-light loading window must not exhaust the comparison budget.
    if (On("TLG_LIGHT_CHECK_TWO") && !ShadowOwn::BothStarted()) return;
    current.reset();
    next=0;
    if (issued.load()>=32 || pending.size()>=3) return;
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
    const auto id=++attempted;
    const auto release=S::GameReleaseSeq(Vkb::GraphicsQueue)+1;
    // This graph is confined to this publication. No key carries over
    // between frames, even if the same guest addresses reappear.
    Facts facts{};
    facts.stamp={id,id,NativeDraw::NextSeq()};
    if (!Guard([&]{Lighting::ReadFacts(rd,camera,targets,facts);}))
        return Refuse("scene facts");
    if (facts.width!=Width || facts.height!=Height) return Refuse("outside cave dimensions");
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
    if (!Vkb::ViewImageFor(d.images[colour].view,image) || image.width!=Width ||
        image.height!=Height || image.samples!=1 || image.format!=Format ||
        image.range.baseMipLevel || image.range.baseArrayLayer ||
        (image.view_format!=vk::Format::eUndefined && image.view_format!=Format))
        return Refuse("scene colour format");
    auto h=std::move(sources).Seal({facts.stamp,S::GameReleaseSeq(Vkb::GraphicsQueue)+1,id},
                                   std::move(constants),samplers);
    if (!h.pins || image.image!=h.images[colour].image) return Refuse("owner changed");
    auto t=std::make_shared<Trial>();
    t->serial=id;
    t->release=release;
    t->encoder=std::move(encoder);
    t->actual=h.bound;
    t->original=image.image;
    if (!t->Make()) return Refuse("private target allocation");
    h.images[colour].image=t->scratch;
    h.bound.images[colour]=t->view;
    std::string why;
    t->packet=t->encoder->Prepare(facts,std::move(h),why);
    if (!t->packet) return Refuse(why.c_str());
    t->spoil=issued.load()%4==3;
    current=std::move(t);
}
void Finish() {
    if (current) {
        if (next==3) {
            pending.push_back(current);
            ++issued;
        } else Refuse("incomplete dispatch sequence");
        current.reset();
    }
}

Pair Attach(u32 program,bool async,std::span<const vk::DescriptorImageInfo> images,
            vk::Buffer arguments,u64 offset) {
    if (!current) return {};
    const auto stop=[](const char* why){Refuse(why);current.reset();return Pair{};};
    if (next>=3 || program!=ids[next] || async || Vkb::CurrentQueue()!=Vkb::GraphicsQueue ||
        S::GameReleaseSeq(Vkb::GraphicsQueue)+1!=current->release)
        return stop("different program, queue or release");
    const auto& roles=Find(program)->images;
    if (roles.size()!=images.size()) return stop("image count");
    for (unsigned i=0;i<images.size();++i)
        if (images[i].imageView!=current->actual.images[At(roles[i])])
            return stop("different image binding");
    const auto& a=current->actual.buffers[At(Buffer::Arguments)];
    if (next==2 ? bool(arguments) : arguments!=a.buffer || offset!=a.offset+(next?0:12))
        return stop("indirect arguments");
    return {current,next++};
}

void Pair::Before(vk::CommandBuffer cb) const {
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
                 vk::ImageCopy{layer,{},layer,{},extent});
    Barrier(cb);
}
void Pair::After(vk::CommandBuffer cb) const {
    Barrier(cb);
    run->encoder->RecordStage(cb,*run->packet,stage);
    Barrier(cb);
    if (run->spoil && stage==2) {
        cb.clearColorImage(run->scratch,vk::ImageLayout::eGeneral,vk::ClearColorValue{},range);
        Barrier(cb);
    }
    for (unsigned i=0;i<2;++i) cb.copyImageToBuffer(i?run->scratch:run->original,
        vk::ImageLayout::eGeneral,run->read.Handle(),
        vk::BufferImageCopy{.bufferOffset=(2*stage+i)*Size,.imageSubresource=layer,.imageExtent=extent});
    Barrier(cb);
    S::WhenValue([t=run,i=stage](u64 value){t->clock[i].store(value);});
    run->recorded.fetch_or(1u<<stage);
}
} // namespace Core::LightingOwn
