// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the real backend's registry rather than the replay's lookup shim.
// Reuse live.sh's headless initialization. See registry.sh.
#include "scene_replay/library.h"
#include "native/native_device.h"
#include "native/native_vkb_pins.h"

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    setenv("TLG_VKB","1",1);
    setenv("TLG_VKB_DESTROY_DELAY","3",1);
    static Library port;
    port.Open(argv[1],argv[2]);
    namespace V = Core::Vkb;
    namespace D = Core::NativeDevice;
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
    auto cancelled=pin({&old,1});
    if (!cancelled || old.expected.id!=obj.id) Library::End("initial registry lookup");
    std::weak_ptr<const void> token=cancelled;
    cancelled.reset();
    Check(token.expired(),"abandoned plan retires");
    bytes.fill(123);
    write(obj.address,obj.bytes);
    Check(!pin({&old,1}),"in-place CPU write invalidates old version");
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
    port.content.d.Run([&](vk::CommandBuffer cb) {
        headless::Device::Everything(cb);
        cb.copyBuffer(handle,read.Handle(),vk::BufferCopy{0,0,obj.bytes});
        headless::Device::Everything(cb);
    });
    Check(std::all_of(read.As<u32>(),read.As<u32>()+bytes.size(),[](u32 n){return n==marker;}),"old data survived replacement");
    held.reset();
    auto final=sample();
    drop(obj.id);
    // Deletion follows earlier recorded work in the stream.
    port.Submit();
    Check(!pin({&final,1}),"deleted entry refused");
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
    auto texHeld=pin({&tex,1});
    if (!texHeld) Library::End("initial texture pin");
    bytes.fill(456);
    upload(image.id,0);
    port.Submit();
    Check(!pin({&tex,1}),"late texture write invalidates version");
    peek({&tex.ask,1},{&tex.expected,1});
    Check(bool(pin({&tex,1})),"new texture version accepted");
    drop(srv.id);
    drop(image.id);
    port.Submit();
    Check(!pin({&tex,1}),"retired view refused");
    texHeld.reset();
    std::printf("%s registry %u checks, %u failed\n",failed?"FAIL":"PASS",checks,failed);
    std::fflush(stdout);
    std::_Exit(failed!=0);
}
