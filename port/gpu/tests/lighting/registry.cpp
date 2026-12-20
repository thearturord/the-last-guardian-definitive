// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the real backend's registry rather than the replay's lookup shim.
// Reuse live.sh's headless initialization. See registry.sh.
#include "scene_replay/library.h"
#include "native/native_device.h"
#include "native/lighting_live/camera_depth.h"
#include "native/native_vkb_stream.h"
#include "native/native_vkb.h"
#include "render_core/release_value.h"
#include "render_core/retained.h"
#include "render_gpu/published_buffer.h"
#include "native/native_vkb_pins.h"
#include "native/native_vkb_lighting.h"

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    setenv("TLG_VKB","1",1);
    setenv("TLG_VKB_DESTROY_DELAY","3",1);
    static Library port;
    port.Open(argv[1],argv[2]);
    namespace V = Core::Vkb;
    namespace D = Core::NativeDevice;
    alignas(V::QueueScope) std::byte scope[sizeof(V::QueueScope)];
    Find<void(void*,u32)>(port.lib,"_ZN4Core3Vkb10QueueScopeC1Ej")(scope,V::GraphicsQueue);
    auto* create = Find<decltype(V::BufferCreated)>(port.lib,"_ZN4Core3Vkb13BufferCreatedERKNS_12NativeDevice6ObjectE");
    auto* drop = Find<void(u64)>(port.lib,"_ZN4Core3Vkb13ObjectDeletedEm");
    auto* peek = Find<decltype(V::PeekContents)>(port.lib,"_ZN4Core3Vkb12PeekContentsESt4spanIKNS0_10ContentAskELm18446744073709551615EES1_INS0_12ContentFactsELm18446744073709551615EE");
    auto* pin = Find<decltype(V::PinDeviceObjects)>(port.lib,"_ZN4Core3Vkb16PinDeviceObjectsESt4spanIKNS0_12DeviceBorrowELm18446744073709551615EE");
    auto* write = Find<void(u64,u64)>(port.lib,"_ZN4Core3Vkb16BufferCpuWrittenEmm");
    Find<void()>(port.lib,"_ZN4Core3Vkb13TrackContentsEv")();
    alignas(4096) static std::array<u32,1024> bytes{};
    D::Object obj{};
    obj.kind=D::Kind::Buffer;
    obj.id=700001;
    obj.bind=0x80;
    obj.address=reinterpret_cast<u64>(bytes.data());
    obj.bytes=sizeof(bytes);
    auto sample = [&] {
        V::DeviceBorrow b{};
        b.ask={obj.address,obj.bytes};
        peek({&b.ask,1},{&b.expected,1});
        return b;
    };
    create(obj);
    port.Submit();
    auto old=sample();
    namespace L = V::DeferredInputs;
    const L::Position pos{{1,2,3},17,5};
    const lighting::BufferFact published{obj.address+64,obj.bytes-64,obj.id,obj.address,obj.bytes};
    auto bind=[&](auto b) {
        L::Sources sources(pos);
        sources.Add(lighting::Buffer::Spots,published,b);
        return sources;
    };
    V::ContentFacts slice=old.expected;
    slice.offset=64;
    const auto seal=[&](L::Sources&& sources,L::Position at) {
        return std::move(sources).Seal(at,{},{},pin);
    };
    {
        auto source=bind(slice);
        auto h=seal(std::move(source),pos);
        const auto& b=h.bound.buffers[static_cast<std::size_t>(lighting::Buffer::Spots)];
        Check(h.pins && h.stamp==pos.stamp && b.offset==64 && b.bytes==obj.bytes-64 &&
              reinterpret_cast<u64>(static_cast<VkBuffer>(b.buffer))==slice.handle,"device range to lighting");
        Check(!seal(std::move(source),pos).pins,"lighting packet sealed only once");
        auto later=pos;
        ++later.release;
        Check(!seal(bind(slice),later).pins,"different game release");
        later=pos;
        ++later.serial;
        Check(!seal(bind(slice),later).pins,"later ordered snapshot");
        later=pos;
        ++later.stamp.material;
        Check(!seal(bind(slice),later).pins,"different published material version");
        Check(!seal(bind(old.expected),pos).pins,"wrong offset in device allocation");
        auto wrong=slice;
        ++wrong.id;
        Check(!seal(bind(wrong),pos).pins,"wrong buffer owner");
        auto two=bind(slice);
        two.Add(lighting::Buffer::Spots,published,slice);
        Check(!seal(std::move(two),pos).pins,"duplicate role poisons batch");
    }
    auto pendingBuffer=bind(slice);
    auto cancelled=pin({&old,1});
    if (!cancelled || old.expected.id!=obj.id) Library::End("initial registry lookup");
    std::weak_ptr<const void> token=cancelled;
    cancelled.reset();
    Check(token.expired(),"abandoned plan retires");
    bytes.fill(123);
    write(obj.address,obj.bytes);
    Check(!pin({&old,1}),"in-place CPU write invalidates old version");
    Check(!seal(std::move(pendingBuffer),pos).pins,"lighting refuses CPU rewrite before seal");
    port.Submit();
    old=sample();
    auto held=pin({&old,1});
    if (!held) Library::End("updated registry lookup");
    auto handle=vk::Buffer{reinterpret_cast<VkBuffer>(old.expected.handle)};
    constexpr u32 marker=0x89abcdef;
    port.content.d.Run([&](vk::CommandBuffer cb) {
        headless::Device::Everything(cb);
        cb.fillBuffer(handle,0,obj.bytes,marker);
        headless::Device::Everything(cb);
    });
    ++obj.id;
    create(obj);
    auto next=sample();
    Check(next.expected.handle!=old.expected.handle && next.expected.id==obj.id,"replacement identity");
    Check(!pin({&old,1}) && pin({&next,1}),"stale binding refused");
    const V::DeviceBorrow mixed[]{next,old};
    Check(!pin(mixed),"stale member rejects whole batch");
    for (int i=0;i<6;++i) {
        write(obj.address,obj.bytes);
        port.Submit();
    }
    render::gpu::HostBuffer read;
    if (!read.Make(port.content.d.vma,obj.bytes,render::gpu::HostBuffer::For::Reading)) Library::End("readback");
    namespace S = Core::Vkb::Stream;
    using namespace render;
    auto* defer=Find<void(S::Work,std::function<void(vk::CommandBuffer)>&&)>(
        port.lib,"_ZN4Core3Vkb6Stream5DeferISt8functionIFvN2vk13CommandBufferEEEEEvNS1_4WorkEOT_");
    auto* when=Find<decltype(S::WhenValue)>(port.lib,"_ZN4Core3Vkb6Stream9WhenValueESt8functionIFvmEE");
    auto* completed=Find<decltype(S::CompletedValue)>(port.lib,"_ZN4Core3Vkb6Stream14CompletedValueEv");
    // Geometry prepares constants before FlushBatch can enqueue unrelated
    // work. Force that release, wrap the real ring, and read the kept bytes
    // with an actual command. The unowned control must lose its marker.
    auto* take=Find<decltype(S::HostRingFor)>(port.lib,
        "_ZN4Core3Vkb6Stream11HostRingForERNS1_8RingPinsEmm");
    auto* implicit=Find<decltype(S::HostRing)>(port.lib,"_ZN4Core3Vkb6Stream8HostRingEmm");
    auto* releasePins=Find<void(S::RingPins*)>(port.lib,"_ZN4Core3Vkb6Stream8RingPinsD1Ev");
    for (bool explicitOwner : {false,true}) {
        alignas(S::RingPins) std::byte holder[sizeof(S::RingPins)];
        auto* pins=new(holder) S::RingPins();
        auto kept=explicitOwner ? take(*pins,160,256) : implicit(160,256);
        std::memset(kept.data,0x5a,160);
        defer(S::Work::CopyBuffer,[](vk::CommandBuffer cb){headless::Device::Everything(cb);});
        port.Submit();
        for (int j=0;j<68;++j) {
            alignas(S::RingPins) std::byte transient[sizeof(S::RingPins)];
            auto* scratch=new(transient) S::RingPins();
            auto span=take(*scratch,1u<<20,1u<<20);
            std::memset(span.data,0xa5,1u<<20);
            releasePins(scratch);
        }
        defer(S::Work::CopyBuffer,[&,kept](vk::CommandBuffer cb) {
            headless::Device::Everything(cb);
            cb.copyBuffer(kept.buffer,read.Handle(),vk::BufferCopy{kept.offset,0,160});
            headless::Device::Everything(cb);
        });
        port.Submit();
        auto* data=read.As<u8>();
        Check(std::all_of(data,data+160,[&](u8 v){return v==(explicitOwner?0x5a:0xa5);}),
              explicitOwner?"held geometry survives unrelated submit and wrap":"implicit control overwritten by wrap");
        releasePins(pins);
    }
    // Current command owns this slice, even after the job is destroyed.
    // The host pointer is used only up to the recording. The deleter checks
    // real timeline progress instead of relying on the CPU call order.
    {
        auto* keep=Find<decltype(S::KeepForCommand)>(port.lib,
            "_ZN4Core3Vkb6Stream14KeepForCommandESt10shared_ptrIKvE");
        std::atomic<u64> sent{}, retired{};
        using Store = render::gpu::HostBuffer;
        auto version=std::shared_ptr<Store>(new Store,[&](Store* b) {
            retired.store(completed());
            delete b;
        });
        if (!version->Make(port.content.d.vma,obj.bytes,Store::For::Writing)) Library::End("constant publication");
        std::memset(version->As<void>(),0xb7,obj.bytes);
        std::weak_ptr<Store> active=version;
        defer(S::Work::CopyBuffer,[&,v=std::move(version)](vk::CommandBuffer cb) mutable {
            auto h=v->Handle();
            keep(std::move(v));
            if (active.expired()) Library::End("publication lost while recording");
            headless::Device::Everything(cb);
            cb.copyBuffer(h,read.Handle(),vk::BufferCopy{0,0,obj.bytes});
            headless::Device::Everything(cb);
            when([&](u64 value){sent.store(value);});
        });
        port.Submit();
        Check(sent.load() && sent.load()<=completed(),"constant submission reached");
        Check(std::all_of(read.As<u8>(),read.As<u8>()+obj.bytes,[](u8 b){return b==0xb7;}),
              "private constant bytes across delayed recording");
        for (u32 n=0;n<16 && !active.expired();++n) {
            defer(S::Work::CopyBuffer,[](vk::CommandBuffer cb){headless::Device::Everything(cb);});
            port.Submit();
        }
        if (!active.expired()) Library::End("completed command did not drop allocation");
        Check(retired.load()>=sent.load(),"no constant retirement before timeline completion");
    }
    Flights flight;
    const auto mem=old.expected.handle;
    std::weak_ptr<const void> lifetime=held;
    std::atomic<u64> released{};
    const u64 before=completed();
    std::function<void(u64)> lastRelease;
    render::gpu::HostBuffer lastRead;
    if (!lastRead.Make(port.content.d.vma,obj.bytes,render::gpu::HostBuffer::For::Reading))
        Library::End("split readback");
    {
        ResourceTable table{{1,1,1}};
        const Key key{1,1,1,Kind::Resource};
        table.Set({.resource=key,.content=1,.storage=1,
                   .lease=std::make_shared<Backing>(Backing{mem,0,obj.bytes,1}),
                   .provenance=Provenance::EngineImport});
        std::vector<PassDecl> plan{{"read retained version"}};
        plan[0].uses.push_back({key,Stage::Copy,false,{}});
        if (!Retain(table,key,std::move(held))) Library::End("backend retention");
        auto id=flight.Hold(plan,table,flight.Mark());
        auto use=flight.Reserve(id,table);
        if (!ok(use)) Library::End("reservation");
        // light9 splits consumers of one imported table across game releases.
        // Reserve both before either command can go out.
        auto lastId=flight.Hold(plan,table,flight.Mark());
        auto last=flight.Reserve(lastId,table);
        if (!ok(last)) Library::End("second reservation");
        lastRelease=AtRelease(std::move(std::get<Flights::Going>(last)),Lane::Graphics);
        auto release=AtRelease(std::move(std::get<Flights::Going>(use)),Lane::Graphics);
        defer(S::Work::CopyBuffer,[&,release](vk::CommandBuffer cb) {
            headless::Device::Everything(cb);
            cb.copyBuffer(handle,read.Handle(),vk::BufferCopy{0,0,obj.bytes});
            headless::Device::Everything(cb);
            when([&,release](u64 value) {
                release(value);
                released.store(value);
            });
        });
        flight.Cancel(id);
    }
    Check(!lifetime.expired() && !flight.Claim(mem,0,1),"cancelled recording retained");
    port.Submit();
    const u64 done=completed();
    if (released.load()<=before || released.load()>done) Library::End("unmatched release");
    Check(!flight.Claim(mem,0,1,Flights::For::Giving),"retained until completion delivered");
    flight.Reached(Lane::Graphics,done);
    Check(!lifetime.expired() && flight.Open()==1,"first completion leaves second consumer pending");
    Check(!flight.Claim(mem,obj.bytes-1,obj.bytes),"later frame cannot overwrite last byte");
    Check(!flight.Claim(mem,0,obj.bytes,Flights::For::Giving),"cannot recycle between releases");
    Check(bool(flight.Claim(mem,obj.bytes,obj.bytes+1)),"adjacent write still permitted");
    defer(S::Work::CopyBuffer,[&,release=std::move(lastRelease)](vk::CommandBuffer cb) {
        headless::Device::Everything(cb);
        cb.copyBuffer(handle,lastRead.Handle(),vk::BufferCopy{0,0,obj.bytes});
        headless::Device::Everything(cb);
        when([&,release](u64 value) {
            release(value);
            released.store(value);
        });
    });
    port.Submit();
    const u64 lastDone=completed();
    if (released.load()<=done || released.load()>lastDone) Library::End("unmatched last release");
    flight.Reached(Lane::Graphics,done);
    Check(!lifetime.expired() && !flight.Claim(mem,0,1),"stale completion cannot release later read");
    flight.Reached(Lane::Graphics,lastDone);
    Check(lifetime.expired() && flight.Open()==0 && flight.Claim(mem,0,1),"last completion releases storage");
    Check(std::all_of(lastRead.As<u32>(),lastRead.As<u32>()+bytes.size(),[](u32 n){return n==marker;}),
          "second consumer read original allocation");
    std::printf("first completion %llu, last release %llu, last completion %llu\n",
                (unsigned long long)done,(unsigned long long)released.load(),(unsigned long long)lastDone);
    std::printf("timeline before %llu last release %llu first completion %llu\n",
                (unsigned long long)before,(unsigned long long)released.load(),(unsigned long long)done);
    Check(std::all_of(read.As<u32>(),read.As<u32>()+bytes.size(),[](u32 n){return n==marker;}),"old data survived replacement");
    held.reset();
    // A CPU write announces a stamp even when the fixture's byte array
    // has no imported SourceWindow. Seed and verify the actual device
    // buffer before deleting its entry. Never infer its bytes from the CPU.
    constexpr u32 groupMarker=0xbafecafe;
    auto final=sample();
    auto srcGroup=vk::Buffer{reinterpret_cast<VkBuffer>(final.expected.handle)};
    auto checkMarker=[&] {
        auto* p=read.As<u32>();
        return std::all_of(p,p+bytes.size(),[](u32 n){return n==groupMarker;});
    };
    port.content.d.Run([&](vk::CommandBuffer cb) {
        headless::Device::Everything(cb);
        cb.fillBuffer(srcGroup,0,obj.bytes,groupMarker);
        headless::Device::Everything(cb);
        cb.copyBuffer(srcGroup,read.Handle(),vk::BufferCopy{0,0,obj.bytes});
        headless::Device::Everything(cb);
    });
    if (!checkMarker()) Library::End("group marker absent before deletion");
    using Cut = V::CutRead;
    auto* sample_cut=Find<decltype(V::TryPinCut)>(port.lib,
        "_ZN4Core3Vkb9TryPinCutESt4spanINS0_7CutReadELm18446744073709551615EE");
    Cut stale[]={{old},{next},{}};
    Check(!sample_cut(stale) && stale[0].flags==Cut::Rebound &&
          stale[1].flags==Cut::Changed && stale[2].flags==Cut::Unknown,
          "no ticket on replaced, rewritten or missing storage");
    Cut batch[]={{final},{old},{next},{final}};
    batch[3].binding.expected.offset=4;
    auto group=sample_cut(batch);
    if (!group || !(batch[0].flags & Cut::Matched)) Library::End("no current group binding");
    Check(batch[1].flags==Cut::Rebound && batch[2].flags==Cut::Changed &&
          batch[3].flags==Cut::Rebound && batch[0].at_cut==final.expected.stamp,
          "mixed publication retains only the current range");
    drop(obj.id);
    // Deletion follows earlier recorded work in the stream.
    port.Submit();
    Check(!pin({&final,1}),"deleted entry refused");
    {
        auto* keep=Find<decltype(S::KeepForCommand)>(port.lib,
            "_ZN4Core3Vkb6Stream14KeepForCommandESt10shared_ptrIKvE");
        auto last=group;
        std::weak_ptr<const void> shared=last;
        // Hold the second reader past the deletion delay and a completed
        // first command. Both must still see the contents of the old buffer.
        for (auto* reader:{&group,&last}) {
            for (int n=0;n<6;++n) port.Submit();
            std::atomic<u64> sent{};
            defer(S::Work::CopyBuffer,[&,owner=std::move(*reader)](vk::CommandBuffer cb) mutable {
                keep(std::move(owner));
                if (shared.expired()) Library::End("lost group before recording");
                headless::Device::Everything(cb);
                cb.fillBuffer(read.Handle(),0,obj.bytes,0);
                headless::Device::Everything(cb);
                cb.copyBuffer(srcGroup,read.Handle(),vk::BufferCopy{0,0,obj.bytes});
                headless::Device::Everything(cb);
                when([&](u64 value){sent.store(value);});
            });
            port.Submit();
            Check(sent.load() && sent.load()<=completed(),"group command completed");
            Check(checkMarker(),"shared pin survived deletion");
        }
        for (int n=0;n<16 && !shared.expired();++n) {
            defer(S::Work::CopyBuffer,[](vk::CommandBuffer cb){headless::Device::Everything(cb);});
            port.Submit();
        }
        Check(shared.expired(),"group retired after its last command");
    }
    auto* texture = Find<decltype(V::TextureCreated)>(port.lib,"_ZN4Core3Vkb14TextureCreatedERKNS_12NativeDevice6ObjectE");
    auto* view = Find<decltype(V::ViewCreated)>(port.lib,"_ZN4Core3Vkb11ViewCreatedERKNS_12NativeDevice6ObjectES4_");
    auto* lookup = Find<decltype(V::ViewForCompute)>(port.lib,"_ZN4Core3Vkb14ViewForComputeEmN2vk13ImageViewTypeENS1_13CommandBufferERNS1_9ImageViewEPNS1_5ImageE");
    auto* upload = Find<decltype(V::TextureCpuWritten)>(port.lib,"_ZN4Core3Vkb17TextureCpuWrittenEmj");
    D::Object image{};
    image.id=710001;
    image.kind=D::Kind::Texture2D;
    image.width=image.height=32;
    image.depth=image.layers=image.mips=1;
    image.format=28;
    image.bind=8;
    image.address=obj.address;
    image.bytes=obj.bytes;
    D::Object srv=image;
    srv.kind=D::Kind::ShaderResourceView;
    srv.resource_id=image.id;
    srv.resource_kind=image.kind;
    ++srv.id;
    texture(image);
    view(srv,image);
    port.Submit();
    V::DeviceBorrow tex{};
    tex.ask.view=srv.id;
    port.content.d.Run([&](vk::CommandBuffer cb) {
        if (!lookup(srv.id,vk::ImageViewType::e2D,cb,tex.view,nullptr)) Library::End("texture view");
    });
    peek({&tex.ask,1},{&tex.expected,1});
    const lighting::ImageFact textureFact{srv.id,image.id,32,32,1,1,1};
    const auto toImage=[&](const V::DeviceBorrow& t,vk::ImageViewType type) {
        L::Sources sources(pos);
        sources.Add(lighting::Image::Mask,textureFact,t.expected,t.view,
            vk::Image{reinterpret_cast<VkImage>(tex.expected.handle)},type);
        return sources;
    };
    {
        auto h=seal(toImage(tex,vk::ImageViewType::e2D),pos);
        const auto i=static_cast<std::size_t>(lighting::Image::Mask);
        Check(h.pins && h.bound.images[i]==tex.view && h.images[i].image &&
              h.imageVersions[i]==pos.serial,"device image to lighting");
        Check(!seal(toImage(tex,vk::ImageViewType::e3D),pos).pins,"wrong sampler dimensionality");
        auto wrong=tex;
        ++wrong.expected.id;
        Check(!seal(toImage(wrong,vk::ImageViewType::e2D),pos).pins,"foreign texture owner");
    }
    auto pendingTexture=toImage(tex,vk::ImageViewType::e2D);
    auto texHeld=pin({&tex,1});
    if (!texHeld) Library::End("initial texture pin");
    std::weak_ptr<const void> imageLife=texHeld;
    const Key texKey{1,1,1,Kind::Resource};
    ResourceState current{.resource=texKey,.content=tex.expected.stamp,.storage=1,
        .lease=std::make_shared<Backing>(Backing{tex.expected.handle,0,image.bytes,1}),
        .image=true,.provenance=Provenance::EngineImport,
        .width=image.width,.height=image.height,.format=image.format,.mips=1,.layers=1};
    ResourceTable viewTable{{1,2,1}};
    viewTable.Set(current);
    if (!Retain(viewTable,texKey,std::move(texHeld))) Library::End("texture retention");
    std::vector<PassDecl> readView{{"pending texture read"}};
    readView.front().uses.push_back({texKey,Stage::Compute,false,{}});
    const auto queued=flight.Hold(readView,viewTable,flight.Mark());
    auto refused=[&](ResourceTable updated,Code why) {
        auto check=flight.Stale(queued,updated);
        return check && check->code==why;
    };
    ResourceTable newLevel{{2,1,1}};
    Check(refused(newLevel,Code::WrongEpoch),"new level invalidates held texture");
    auto resized=viewTable;
    auto changed=current;
    changed.width*=2;
    resized.Set(changed);
    Check(refused(resized,Code::Stale),"resized target refuses stale extent");
    Check(!flight.Stale(queued,viewTable),"unmodified held texture still current");
    bytes.fill(456);
    upload(image.id,0);
    port.Submit();
    Check(!pin({&tex,1}),"late texture write invalidates version");
    Check(!seal(std::move(pendingTexture),pos).pins,"lighting refuses texture upload before seal");
    const auto oldImage=tex.expected;
    peek({&tex.ask,1},{&tex.expected,1});
    Check(oldImage.handle==tex.expected.handle && oldImage.stamp!=tex.expected.stamp,
          "in-place image upload changes content without a rename");
    // Test the reservation itself with backend observations. An old table
    // cannot report a write outside Flights, even if it retains the image.
    {
        ResourceTable refreshed=viewTable;
        auto now=*refreshed.Find(texKey);
        now.content=tex.expected.stamp;
        refreshed.Set(now);
        auto stale=flight.Reserve(queued,refreshed);
        Check(!ok(stale) && std::get<Refusal>(stale).code==Code::Stale,
              "refreshed backend stamp blocks a pending read before submission");
    }
    Check(bool(pin({&tex,1})),"new texture version accepted");
    // A view whose guest address is reused after publication. The command
    // using the original image is kept past the ordinary three-submit grace
    // period. The reservation, not the current registry lookup, must own it.
    auto pinnedImage=pin({&tex,1});
    if (!pinnedImage) Library::End("second image pin");
    std::weak_ptr<const void> laterLife=pinnedImage;
    std::function<void(u64)> imageRelease;
    {
        ResourceTable sealed{{1,3,1}};
        current.content=tex.expected.stamp;
        sealed.Set(current);
        if (!Retain(sealed,texKey,std::move(pinnedImage))) Library::End("retaining resized input");
        auto consume=flight.Reserve(flight.Hold(readView,sealed,flight.Mark()),sealed);
        if (!ok(consume)) Library::End("held image reservation");
        imageRelease=AtRelease(std::move(std::get<Flights::Going>(consume)),Lane::Graphics);
    }
    const auto oldHandle=vk::Image{reinterpret_cast<VkImage>(tex.expected.handle)};
    const vk::ImageSubresourceRange all{vk::ImageAspectFlagBits::eColor,0,1,0,1};
    const vk::BufferImageCopy region{.imageSubresource={vk::ImageAspectFlagBits::eColor,0,0,1},
        .imageExtent={32,32,1}};
    const auto paint=[&](vk::Image h, bool red) {
        defer(S::Work::CopyBuffer,[=](vk::CommandBuffer cb) {
            headless::Device::Everything(cb);
            const vk::ClearColorValue c{std::array<float,4>{red?1.f:0.f,red?0.f:1.f,0.f,1.f}};
            cb.clearColorImage(h,vk::ImageLayout::eGeneral,c,all);
            headless::Device::Everything(cb);
        });
    };
    paint(oldHandle,true);
    port.Submit();
    drop(srv.id);
    drop(image.id);
    port.Submit();
    Check(!pin({&tex,1}),"retired view refused");
    viewTable=ResourceTable{{2,2,1}};
    Check(!imageLife.expired(),"pending plan holds retired texture");
    flight.Cancel(queued);
    Check(imageLife.expired() && flight.Open()==1,"only the outstanding read survived cancellation");
    D::Object replacement=image;
    replacement.id+=10;
    replacement.width=16;
    replacement.height=64;
    D::Object renamed=srv;
    renamed.id+=10;
    renamed.resource_id=replacement.id;
    renamed.width=16;
    renamed.height=64;
    texture(replacement);
    view(renamed,replacement);
    port.Submit();
    V::DeviceBorrow newer{};
    newer.ask.view=renamed.id;
    port.content.d.Run([&](vk::CommandBuffer cb){
        if (!lookup(renamed.id,vk::ImageViewType::e2D,cb,newer.view,nullptr)) Library::End("resize lookup");
    });
    peek({&newer.ask,1},{&newer.expected,1});
    if (!pin({&newer,1}) || newer.expected.handle==tex.expected.handle)
        Library::End("no distinct backing after resize");
    Check(newer.expected.id!=tex.expected.id && replacement.address==image.address,
          "second texture reuses the guest address only");
    auto newHandle=vk::Image{reinterpret_cast<VkImage>(newer.expected.handle)};
    for (unsigned n=0;n<5;++n) { paint(newHandle,false); port.Submit(); }
    const auto pastGrace=completed();
    flight.Reached(Lane::Graphics,pastGrace);
    Check(!laterLife.expired() && !flight.Claim(tex.expected.handle,0,1,Flights::For::Giving),
          "image pin survives five unrelated submissions");
    released.store(0);
    defer(S::Work::CopyBuffer,[&,imageRelease=std::move(imageRelease)](vk::CommandBuffer cb) {
        headless::Device::Everything(cb);
        cb.copyImageToBuffer(oldHandle,vk::ImageLayout::eGeneral,read.Handle(),region);
        auto updated=region;
        updated.imageExtent=vk::Extent3D{16,64,1};
        cb.copyImageToBuffer(newHandle,vk::ImageLayout::eGeneral,lastRead.Handle(),updated);
        headless::Device::Everything(cb);
        when([&,imageRelease](u64 value){ imageRelease(value); released.store(value); });
    });
    port.Submit();
    const auto consumedImage=released.load();
    if (consumedImage<=pastGrace || consumedImage>completed()) Library::End("late image release");
    Check(std::all_of(read.As<u32>(),read.As<u32>()+1024,[](u32 w){return w==0xff0000ffu;}),
          "pending image still red on GPU after replacement");
    Check(std::all_of(lastRead.As<u32>(),lastRead.As<u32>()+1024,[](u32 w){return w==0xff00ff00u;}),
          "resized image green on GPU at the same guest address");
    flight.Reached(Lane::Graphics,consumedImage-1);
    Check(!laterLife.expired(),"prior completion cannot release image");
    flight.Reached(Lane::Graphics,consumedImage);
    Check(laterLife.expired() && !flight.Open(),"image retired at the final consumer");
    drop(renamed.id);
    drop(replacement.id);
    port.Submit();
    // Snapshot while the CPU owner still guarantees a stable source. The
    // raw binding in the queued command must be kept alive by Flights alone.
    for (u32 size : {160u,192u,688u,16384u,94208u}) {
        const FrameStamp stamp{1,2,1};
        const Key key{1,1,1,Kind::Resource};
        std::vector<std::byte> data(size,std::byte{0x73});
        auto takeVersion=[&](FrameStamp frame) {
            return gpu::PublishedBuffer::Copy(port.content.d.vma,frame,key,7,9,data);
        };
        Check(!takeVersion({2,2,1}).state.lease,"reject other load");
        gpu::HostBuffer result;
        if (!result.Make(port.content.d.vma,size,gpu::HostBuffer::For::Reading)) Library::End("readback");
        std::weak_ptr<const Backing> life;
        released.store(0);
        {
            auto version=takeVersion(stamp);
            if (!version.state.lease) Library::End("CPU publication");
            life=version.state.lease;
            const auto binding=version.binding;
            ResourceTable table{stamp};
            table.Set(version.state);
            std::vector<PassDecl> plan{{"read CPU snapshot"}};
            plan[0].uses.push_back({key,Stage::Copy,false,{}});
            auto ticket=flight.Reserve(flight.Hold(plan,table,flight.Mark()),table);
            if (!ok(ticket)) Library::End("CPU snapshot reservation");
            auto release=AtRelease(std::move(std::get<Flights::Going>(ticket)),Lane::Graphics);
            std::fill(data.begin(),data.end(),std::byte{0xcc});
            defer(S::Work::CopyBuffer,[&,binding,release](vk::CommandBuffer cb) {
                headless::Device::Everything(cb);
                cb.copyBuffer(binding.buffer,result.Handle(),vk::BufferCopy{0,0,binding.bytes});
                headless::Device::Everything(cb);
                when([&,release](u64 value){release(value); released.store(value);});
            });
        }
        if (life.expired()) Library::End("CPU version retired before submit");
        port.Submit();
        auto value=released.load();
        if (!value || value>completed()) Library::End("CPU snapshot submission");
        Check(!life.expired() && std::all_of(result.As<u8>(),result.As<u8>()+size,
            [](u8 b){return b==0x73;}),"CPU version unchanged after immediate reuse");
        flight.Reached(Lane::Graphics,value);
        Check(life.expired() && !flight.Open(),"CPU version retired after completion");
    }
    // The light producer owns its CPU pointer only until publication.
    // The headless host has no imported window for this memory. Exercise
    // both the single and split inline updates, with the original buffer
    // still bound when a later frame attempts to overwrite it.
    auto* publish=Find<void(u64,u64)>(port.lib,"_ZN4Core3Vkb15PublishLightMapEmm");
    alignas(4096) static std::array<u32,94208/4> source{};
    for (u64 size : {16384u,32768u,94208u}) {
        ++obj.id;
        obj.address=reinterpret_cast<u64>(source.data());
        obj.bytes=size;
        create(obj);
        port.Submit();
        auto binding=sample();
        if (!binding.expected.handle) Library::End("missing table allocation");
        const auto allocation=binding.expected.handle;
        const auto offset=binding.expected.offset;
        const auto buffer=vk::Buffer{reinterpret_cast<VkBuffer>(allocation)};
        render::gpu::HostBuffer result;
        if (!result.Make(port.content.d.vma,size,render::gpu::HostBuffer::For::Reading))
            Library::End("table readback");
        // A 32 KiB spot table has no CPU publication contract. Exercise it
        // as a device producer. Keep the CPU mirror poisoned throughout.
        const auto produce=[&](u32 value) {
            if (size==32768) {
                source.fill(0xdeadbeef);
                defer(S::Work::CopyBuffer,[=](vk::CommandBuffer cb) {
                    std::array<u32,32768/4> words;
                    for (u32 j=0;j<words.size();++j) words[j]=value+j;
                    headless::Device::Everything(cb);
                    cb.updateBuffer(buffer,offset,size,words.data());
                    headless::Device::Everything(cb);
                });
            } else {
                for (u32 j=0;j<size/4;++j) source[j]=value+j;
                publish(obj.address,size);
                source.fill(0xdeadbeef);
            }
        };
        auto send=[&](u32 value) {
            auto guard=flight.Claim(allocation,offset,offset+size);
            if (!guard) return false;
            produce(value);
            port.Submit(); // keep the claim until the real upload completes
            return true;
        };
        auto verify=[&](u32 value) {
            port.content.d.Run([&](vk::CommandBuffer cb) {
                headless::Device::Everything(cb);
                cb.copyBuffer(buffer,result.Handle(),vk::BufferCopy{offset,0,size});
                headless::Device::Everything(cb);
            });
            for (u32 j=0;j<size/4;++j) if (result.As<u32>()[j]!=value+j) return false;
            return true;
        };
        Check(send(7000) && verify(7000),"published bytes survive immediate CPU reuse");
        const auto mark=flight.Mark();
        auto current=sample();
        ResourceTable inputs{{1,2,1}};
        Key tableKey{1,1,1,Kind::Resource};
        inputs.Set({.resource=tableKey,.content=1,.storage=1,
                    .lease=std::make_shared<Backing>(Backing{allocation,offset,size,1}),
                    .provenance=Provenance::EngineImport});
        if (!Retain(inputs,tableKey,pin({&current,1}))) Library::End("pin uploaded table");
        std::vector<PassDecl> plan{{"read published lighting table"}};
        plan[0].uses.push_back({tableKey,Stage::Copy,false,{}});
        auto heldId=flight.Hold(plan,inputs,mark);
        auto ticket=flight.Reserve(heldId,inputs);
        if (!ok(ticket)) Library::End("table read reservation");
        auto release=AtRelease(std::move(std::get<Flights::Going>(ticket)),Lane::Graphics);
        Check(!send(9000),"writer blocked before release");
        released.store(0);
        defer(S::Work::CopyBuffer,[&,release](vk::CommandBuffer cb) {
            headless::Device::Everything(cb);
            cb.copyBuffer(buffer,result.Handle(),vk::BufferCopy{offset,0,size});
            headless::Device::Everything(cb);
            when([&,release](u64 value){ release(value); released.store(value); });
        });
        port.Submit();
        const auto value=released.load();
        if (!value || value>completed()) Library::End("table release missing");
        Check(!send(9000),"writer blocked before completion delivery");
        bool same=true;
        for (u32 j=0;j<size/4;++j) same &= result.As<u32>()[j]==7000+j;
        Check(same,"pending reader got published bytes");
        flight.Reached(Lane::Graphics,value);
        Check(send(9000) && verify(9000),"writer succeeds after completion");
        // The game's writer cannot be assumed to call Claim. Take an immutable
        // device snapshot in stream order, then let that writer republish the
        // very same binding between releases. Read both on the next release.
        auto beforeReuse=sample();
        auto pinned=pin({&beforeReuse,1});
        if (!pinned || beforeReuse.expected.handle!=allocation || beforeReuse.expected.offset!=offset)
            Library::End("moved before overwrite test");
        std::weak_ptr<const Backing> owned;
        std::function<void(u64)> last;
        vk::Buffer saved;
        u64 memoryId{},begin{};
        {
            ResourceTable snapshot{{1,2,1}};
            const auto reserve=[&](u32 producer) {
                return gpu::PublishedBuffer::Destination(port.content.d.vma,snapshot.Stamp(),
                                                          tableKey,1,1,size,producer);
            };
            Check(!reserve(0).state.lease,"private destination rejects absent producer");
            auto dst=reserve(1);
            if (!dst.state.lease) Library::End("cannot reserve private table");
            Check(dst.state.ready==Readiness::Pending && dst.state.owner==Owner::Scratch,
                  "private device snapshot starts pending");
            saved=dst.binding.buffer;
            owned=dst.state.lease;
            memoryId=dst.state.lease->allocation;
            begin=dst.state.lease->base;
            snapshot.Set(dst.state);
            // The retained reader is reserved while its separate copy is still pending.
            // A level change or a renamed destination must invalidate a pending WRITE.
            // A sealed reader may keep the old allocation across a rename.
            auto copyPlan=plan;
            copyPlan[0].uses[0].write=true;
            for (const FrameStamp next : {FrameStamp{2,2,1},FrameStamp{1,3,1}}) {
                auto cancelled=flight.Hold(copyPlan,snapshot,flight.Mark());
                ResourceTable changed=snapshot;
                changed.Restamp(next);
                if (next.load==1) {
                    const auto renamed=gpu::PublishedBuffer::Destination(port.content.d.vma,
                        next,tableKey,2,2,size+16,1);
                    if (!renamed.state.lease) Library::End("rename failed");
                    changed.Set(renamed.state);
                    auto readId=flight.Hold(plan,snapshot,flight.Mark());
                    auto readOld=flight.Reserve(readId,changed);
                    Check(ok(readOld),"rename preserves sealed reader");
                }
                Check(!ok(flight.Reserve(cancelled,changed)),"reject stale destination");
                flight.Cancel(cancelled);
            }
            auto id=flight.Hold(plan,snapshot,flight.Mark());
            auto reader=flight.Reserve(id,snapshot);
            if (!ok(reader)) Library::End("private table reservation");
            last=AtRelease(std::move(std::get<Flights::Going>(reader)),Lane::Graphics);
        }
        const auto resultHandle=result.Handle();
        defer(S::Work::CopyBuffer,[=](vk::CommandBuffer cb) {
            headless::Device::Everything(cb);
            cb.copyBuffer(buffer,saved,vk::BufferCopy{offset,0,size});
            headless::Device::Everything(cb);
            // The spot-table capture has no useful last-write stamp. Model a
            // device overwrite without a CPU notification in the SAME submit.
            if (size==32768) {
                cb.fillBuffer(buffer,offset,size,0x76543210u);
                headless::Device::Everything(cb);
                cb.copyBuffer(buffer,resultHandle,vk::BufferCopy{offset,0,size});
                headless::Device::Everything(cb);
            }
        });
        port.Submit();
        const auto copied=completed();
        if (size==32768) {
            const auto* words=result.As<u32>();
            Check(std::all_of(words,words+size/4,[](u32 v){return v==0x76543210u;}),
                  "device changed the shared spot buffer in the copy submission");
            Check(sample().expected.stamp==beforeReuse.expected.stamp,
                  "unannounced device write cannot be detected from the stamp");
        }
        flight.Reached(Lane::Graphics,copied);
        Check(!owned.expired() && !flight.Claim(memoryId,begin,begin+size),
              "private table held across releases");
        produce(11000); // no cooperation with Flights
        port.Submit();
        auto reused=sample();
        Check(reused.expected.handle==allocation && reused.expected.offset==offset &&
              verify(11000),"pinned shared table really overwritten by next publication");
        released.store(0);
        defer(S::Work::CopyBuffer,[&,last=std::move(last)](vk::CommandBuffer cb) {
            headless::Device::Everything(cb);
            cb.copyBuffer(saved,result.Handle(),vk::BufferCopy{0,0,size});
            headless::Device::Everything(cb);
            when([&,last](u64 value){last(value); released.store(value);});
        });
        port.Submit();
        const auto consumed=released.load();
        if (consumed<=copied || consumed>completed()) Library::End("private table release");
        bool preserved=true;
        for (u32 j=0;j<size/4;++j) preserved &= result.As<u32>()[j]==9000+j;
        Check(preserved && !owned.expired(),"later consumer retained old bytes across unguarded write");
        flight.Reached(Lane::Graphics,consumed);
        Check(owned.expired() && flight.Open()==0,"private table retired after last use");
        drop(obj.id);
        port.Submit();
    }
    // M4 camera copy. Use real registered D32S8 images, a different
    // initial destination, then change only the source after the copy.
    {
        using namespace Core::LightingOwn;
        auto* transfer=Find<decltype(V::CopyCameraDepth)>(port.lib,
            "_ZN4Core3Vkb15CopyCameraDepthEmmRNS_11LightingOwn9DepthCopyERNS1_10DepthCountE");
        constexpr u32 pixels=320*180;
        gpu::HostBuffer result;
        if (!result.Make(port.content.d.vma,5*pixels,gpu::HostBuffer::For::Reading)) Library::End("depth readback");
        D::Object z=image;
        z.width=320; z.height=180; z.format=19; z.bind=0x48;
        z.depth=z.mips=z.layers=1;
        z.bytes=8*pixels;
        alignas(4096) static std::array<u8,2*8*pixels> memory{};
        for (u64 i=0;i<2;++i) {
            z.id=780001+i;
            z.address=reinterpret_cast<u64>(memory.data()+i*z.bytes);
            texture(z);
            auto s=srv;
            s.resource_id=z.id;
            s.id=z.id+2;
            s.format=21;
            view(s,z);
        }
        auto wrong=image;
        wrong.id=780005;
        texture(wrong);
        port.Submit();
        std::array<V::ContentAsk,2> ask{{{.view=780003},{.view=780004}}};
        std::array<V::ContentFacts,2> initial{},finalDepth{};
        peek(ask,initial);
        if (!initial[0].handle || !initial[1].handle) Library::End("camera images absent");
        auto src=vk::Image{reinterpret_cast<VkImage>(initial[0].handle)};
        auto dst=vk::Image{reinterpret_cast<VkImage>(initial[1].handle)};
        const auto clear=[&](vk::Image h,float depth,u32 stencil) {
            defer(S::Work::Copy,[=](vk::CommandBuffer cb) {
                headless::Device::Everything(cb);
                cb.clearDepthStencilImage(h,vk::ImageLayout::eGeneral,vk::ClearDepthStencilValue{depth,stencil},
                    vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eDepth|vk::ImageAspectFlagBits::eStencil,0,1,0,1});
                headless::Device::Everything(cb);
            });
        };
        clear(src,.25f,0x39);
        clear(dst,.50f,0xb7);
        DepthCount count;
        DepthCopy proof{51,61};
        Check(!transfer(780001,780001,proof,count) && !transfer(780002,790001,proof,count) &&
              !transfer(780002,wrong.id,proof,count) && !proof.version,"invalid pair refused before recording");
        if (!transfer(780002,780001,proof,count)) Library::End("camera copy refused");
        Check(!transfer(780002,780001,proof,count),"same receipt cannot issue twice");
        clear(src,.75f,0xe2);
        defer(S::Work::Copy,[&](vk::CommandBuffer cb) {
            headless::Device::Everything(cb);
            for (auto aspect:{vk::ImageAspectFlagBits::eDepth,vk::ImageAspectFlagBits::eStencil}) {
                vk::BufferImageCopy reg{.bufferOffset=aspect==vk::ImageAspectFlagBits::eDepth?0u:4*pixels,
                    .imageSubresource={aspect,0,0,1},.imageExtent={320,180,1}};
                cb.copyImageToBuffer(dst,vk::ImageLayout::eGeneral,result.Handle(),reg);
            }
            headless::Device::Everything(cb);
        });
        port.Submit();
        peek(ask,finalDepth);
        Check(count.recorded==1 && count.submitted==1 && count.last && count.last<=completed(),"one submission completed");
        Check(std::all_of(result.As<float>(),result.As<float>()+pixels,[](float x){return x==.25f;}),"early depth preserved");
        Check(std::all_of(result.As<u8>()+4*pixels,result.As<u8>()+5*pixels,[](u8 x){return x==0x39;}),"early stencil preserved");
        std::array<u64,7> args{51,61,initial[0].id,initial[1].id,initial[0].handle,initial[1].handle,finalDepth[1].stamp};
        auto fits=[&]{return std::apply([&](auto... x){return proof.Fits(x...);},args);};
        Check(fits(),"current publication and destination stamp");
        for (auto& arg:args) {
            ++arg; Check(!fits(),"wrong publication, owner, handle or content version"); --arg;
        }
        auto* cameraClear=Find<decltype(V::ClearCamera)>(port.lib,
            "_ZN4Core3Vkb11ClearCameraEmbRNS_11LightingOwn10DepthCountE");
        auto asDepth=srv;
        asDepth.kind=D::Kind::DepthStencilView;
        asDepth.format=20; asDepth.id=780006; asDepth.resource_id=z.id;
        view(asDepth,z);
        D::Object color=image;
        color.width=320; color.height=180; color.bind=0x28;
        color.id=780007; color.bytes=4*pixels;
        alignas(4096) static std::array<u8,4*pixels> rgba{};
        color.address=reinterpret_cast<u64>(rgba.data());
        texture(color);
        auto asColor=srv;
        asColor.kind=D::Kind::RenderTargetView;
        asColor.id=780008; asColor.resource_id=color.id;
        view(asColor,color);
        auto small=srv;
        small.id=780009; small.resource_id=wrong.id;
        view(small,wrong);
        port.Submit();
        std::array<V::ContentAsk,2> targets{{{.view=asDepth.id},{.view=asColor.id}}};
        std::array<V::ContentFacts,2> ids{};
        peek(targets,ids);
        if (!ids[1].handle || ids[0].handle!=initial[1].handle) Library::End("camera clear targets absent");
        auto rgb=vk::Image{reinterpret_cast<VkImage>(ids[1].handle)};
        gpu::HostBuffer pixelsOut;
        if (!pixelsOut.Make(port.content.d.vma,9*pixels,gpu::HostBuffer::For::Reading)) Library::End("camera clear readback");
        DepthCount clears;
        Check(!cameraClear(0,true,clears) && !cameraClear(small.id,false,clears) &&
              !cameraClear(asDepth.id,false,clears) && !cameraClear(asColor.id,true,clears),"wrong camera clear refused");
        defer(S::Work::Copy,[=](vk::CommandBuffer cb) {
            headless::Device::Everything(cb);
            cb.clearColorImage(rgb,vk::ImageLayout::eGeneral,vk::ClearColorValue{std::array<float,4>{1,1,1,1}},
                vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor,0,1,0,1});
            headless::Device::Everything(cb);
        });
        auto readTargets=[&] {
            defer(S::Work::Copy,[&](vk::CommandBuffer cb) {
                headless::Device::Everything(cb);
                auto copyAspect=[&](vk::Image im,vk::ImageAspectFlagBits aspect,u64 offset) {
                    cb.copyImageToBuffer(im,vk::ImageLayout::eGeneral,pixelsOut.Handle(),
                         vk::BufferImageCopy{.bufferOffset=offset,.imageSubresource={aspect,0,0,1},.imageExtent={320,180,1}});
                };
                copyAspect(dst,vk::ImageAspectFlagBits::eDepth,0);
                copyAspect(dst,vk::ImageAspectFlagBits::eStencil,4*pixels);
                copyAspect(rgb,vk::ImageAspectFlagBits::eColor,5*pixels);
                headless::Device::Everything(cb);
            });
            port.Submit();
        };
        auto expect=[&](float depth,u8 stencil,u8 channel) {
            const auto* bytes=pixelsOut.As<u8>();
            Check(std::all_of(pixelsOut.As<float>(),pixelsOut.As<float>()+pixels,[&](float v){return v==depth;}),"camera depth");
            Check(std::all_of(bytes+4*pixels,bytes+5*pixels,[&](u8 v){return v==stencil;}),"camera stencil");
            Check(std::all_of(bytes+5*pixels,bytes+9*pixels,[&](u8 v){return v==channel;}),"camera RGBA");
        };
        readTargets(); expect(.25f,0x39,255);
        Check(cameraClear(asDepth.id,true,clears),"camera direct clear depth");
        readTargets(); expect(1.f,0x80,255);
        Check(cameraClear(asColor.id,false,clears),"camera direct clear colour");
        readTargets(); expect(1.f,0x80,0);
        Check(clears.recorded==2 && clears.submitted==2 && clears.last && clears.last<=completed(),"only two completed camera clears");
        drop(small.id); drop(asColor.id); drop(color.id); drop(asDepth.id);
        drop(wrong.id); drop(780003); drop(780004); drop(780001); drop(780002); port.Submit();
    }
    // Real S1 array and stream. Leave the far layers untouched across a
    // release, then refresh just one. Inspect all four planes each time.
    {
        auto* clear=Find<decltype(V::ClearSunLayer)>(port.lib,
            "_ZN4Core3Vkb13ClearSunLayerEmjfRNS_11LightingOwn10DepthCountE");
        constexpr u32 edge=2048, pixels=edge*edge;
        D::Object array=image;
        array.id=781000;
        array.width=array.height=edge;
        array.format=39;
        array.layers=4;
        array.bind=0x48;
        array.bytes=4*pixels*sizeof(float);
        std::vector<u8> storage(array.bytes);
        array.address=reinterpret_cast<u64>(storage.data());
        texture(array);
        for(u32 i=0;i<5;++i){
            auto dsv=array;
            dsv.kind=D::Kind::DepthStencilView;
            dsv.resource_kind=array.kind;
            dsv.resource_id=array.id;
            dsv.id=array.id+1+i;
            dsv.has_desc=true;
            dsv.format=dsv.desc[0]=40;
            dsv.desc[1]=4;
            dsv.desc[4]=i%4;
            dsv.desc[5]=i==4 ? 4 : 1;
            view(dsv,array);
        }
        port.Submit();
        V::ContentAsk query{.view=array.id+1};
        V::ContentFacts found{};
        peek({&query,1},{&found,1});
        if(!found.handle) Library::End("missing directional image");
        const auto h=vk::Image{reinterpret_cast<VkImage>(found.handle)};
        gpu::HostBuffer out;
        if(!out.Make(port.content.d.vma,array.bytes,gpu::HostBuffer::For::Reading))
            Library::End("directional readback");
        defer(S::Work::Copy,[=](vk::CommandBuffer cb){
            headless::Device::Everything(cb);
            for (u32 i=0;i<4;++i)
                cb.clearDepthStencilImage(h,vk::ImageLayout::eGeneral,vk::ClearDepthStencilValue{(i+1)*.125f,0},
                    vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eDepth,0,1,i,1});
            headless::Device::Everything(cb);
        });
        auto verify=[&](std::array<float,4> values){
            defer(S::Work::Copy,[&](vk::CommandBuffer cb){
                headless::Device::Everything(cb);
                cb.copyImageToBuffer(h,vk::ImageLayout::eGeneral,out.Handle(),
                    vk::BufferImageCopy{.imageSubresource={vk::ImageAspectFlagBits::eDepth,0,0,4},
                                        .imageExtent={edge,edge,1}});
                headless::Device::Everything(cb);
            });
            port.Submit();
            for(u32 i=0;i<4;++i){
                const auto* base=out.As<float>()+i*pixels;
                Check(std::all_of(base,base+pixels,[&](float v){return v==values[i];}),
                      "only the requested sun planes change");
            }
        };
        Core::LightingOwn::DepthCount counts;
        Check(!clear(array.id+1,1,1.f,counts),"wrong sun layer refused");
        Check(!clear(array.id+5,0,1.f,counts),"multi-layer sun view refused");
        Check(!clear(array.id+1,0,.5f,counts),"noncanonical sun depth refused");
        Check(!clear(array.id+1,4,0.f,counts),"invalid sun layer refused");
        verify({.125f,.25f,.375f,.5f});
        Check(clear(array.id+1,0,1.f,counts) && clear(array.id+2,1,0.f,counts),"sun near pair");
        verify({1,0,.375f,.5f});
        Check(clear(array.id+3,2,1.f,counts),"sun third split");
        verify({1,0,1,.5f});
        Check(clear(array.id+4,3,1.f,counts),"sun last split");
        verify({1,0,1,1});
        Check(counts.submitted==4 && counts.recorded==4 && counts.last && counts.last<=completed(),
              "sun clear receipts after the last split");
        for(u32 i=1;i<=5;++i)drop(array.id+i);
        drop(array.id);
        port.Submit();
    }
    Find<void(void*)>(port.lib,"_ZN4Core3Vkb10QueueScopeD1Ev")(scope);
    std::printf("%s registry %u checks, %u failed\n",failed?"FAIL":"PASS",checks,failed);
    std::fflush(stdout);
    std::_Exit(failed!=0);
}
