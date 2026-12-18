// SPDX-License-Identifier: GPL-2.0-or-later
#include "common/headless.h"
#include "render_core/image_diff.h"
#include "render_gpu/host_buffer.h"
#include "render_gpu/depth_pair.h"
#include "compare.h"
#include <fstream>

using namespace render;
using namespace render::gpu;
void Require(bool ok,const char* why) {
    if (!ok) { std::fprintf(stderr,"FAIL %s\n",why); std::exit(1); }
}
int main(int argc,char** argv) {
    Require(argc%2==1,"supply pairs of D32 dumps");
    headless::Device d;
    d.Open(headless::Pick::Gpu,true);
    DepthCompare cmp;
    Require(cmp.Make(d.device,DEPTH_DIFF),"pipeline");
    constexpr u32 width=2048, count=width*width, bytes=count*4;
    HostBuffer ref,ours,result;
    for (auto* b:{&ref,&ours,&result})
        Require(b->Make(d.vma,b==&result?sizeof(DepthSummary):bytes,HostBuffer::For::Shaders),"allocation");
    const auto a=ref.As<float>(), b=ours.As<float>();
    HostBuffer upload;
    DepthPair pair;
    Require(pair.Make(d.vma,width,width) && upload.Make(d.vma,2*bytes,HostBuffer::For::Writing),"pair");
    const auto slot=d.MakeImage({.imageType=vk::ImageType::e2D,.format=vk::Format::eD32Sfloat,
        .extent={width,width,1},.mipLevels=1,.arrayLayers=2,.samples=vk::SampleCountFlagBits::e1,
        .usage=vk::ImageUsageFlagBits::eTransferDst|vk::ImageUsageFlagBits::eTransferSrc});
    const vk::ImageSubresourceRange layer{vk::ImageAspectFlagBits::eDepth,0,1,1,1};
    d.Run([&](vk::CommandBuffer cb){d.ToGeneral(cb,slot,layer);});
    int evidence=0;
    int runs=0;
    auto check=[&](u32 w,u32 n) {
        auto expected=CompareDepth({b,n},{a,n},w,1.f);
        auto* report=result.As<DepthSummary>();
        *report={};
        Require(!report->Complete(n),"empty report accepted");
        d.Run([&](vk::CommandBuffer cb){
            BufferBinding x{ref.Handle(),0,n*4}, y{ours.Handle(),0,n*4}, z{result.Handle(),0,result.Bytes()};
            Require(!cmp.Record(cb,x,x,z,w) && !cmp.Record(cb,x,y,z,0),"invalid dispatch");
            Require(cmp.Record(cb,x,y,z,w),"record");
            const vk::MemoryBarrier2 sync{.srcStageMask=vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask=vk::AccessFlagBits2::eShaderWrite,.dstStageMask=vk::PipelineStageFlagBits2::eHost,
                .dstAccessMask=vk::AccessFlagBits2::eHostRead};
            cb.pipelineBarrier2({.memoryBarrierCount=1,.pMemoryBarriers=&sync});
        });
        Require(report->Complete(n) && report->different==expected.differing,"exact count");
        if (expected.differing) {
            u32 first=0;
            while (first<n && !std::memcmp(a+first,b+first,4)) ++first;
            Require(~report->inverseFirst==first && ~report->inverseLeft==expected.x0 &&
                ~report->inverseTop==expected.y0 && report->right==expected.x1 &&
                report->bottom==expected.y1 && report->MaxAbs()==expected.max_abs,"diagnostics");
        }
        if (n==count) {
            std::memcpy(upload.As<u8>(),a,bytes);
            std::memcpy(upload.As<u8>()+bytes,b,bytes);
            pair.Begin();
            Require(!pair.Result(),"stale result");
            d.Run([&](vk::CommandBuffer cb) {
                for (u32 side=0;side<2;++side) {
                    const vk::BufferImageCopy copy{.bufferOffset=side*bytes,
                        .imageSubresource={vk::ImageAspectFlagBits::eDepth,0,1,1},.imageExtent={w,w,1}};
                    d.Everything(cb);
                    cb.copyBufferToImage(upload.Handle(),slot,vk::ImageLayout::eGeneral,copy);
                    d.Everything(cb);
                    Require(pair.Capture(cb,{slot,0,1},side),"capture");
                    if (!side) Require(!pair.Compare(cb,cmp),"missing second image accepted");
                }
                Require(pair.Compare(cb,cmp),"image pair dispatch");
                d.Everything(cb);
                cb.clearDepthStencilImage(slot,vk::ImageLayout::eGeneral,vk::ClearDepthStencilValue{0.25f,0},layer);
            });
            Require(pair.Result() && !std::memcmp(pair.Result(),report,sizeof(*report)),"D32 image comparison");
            HostBuffer saved;
            if (report->different) {
                Require(saved.Make(d.vma,2*bytes,HostBuffer::For::Reading),"evidence allocation");
                d.Run([&](vk::CommandBuffer cb){Require(pair.Evidence(cb,saved),"missing evidence");});
                Require(!std::memcmp(saved.As<u8>(),upload.As<u8>(),2*bytes),"original pixels lost after reuse");
                ++evidence;
            }
        }
        std::printf("pair %d: %u/%u different\n",++runs,report->different,n);
    };
    std::fill_n(a,count,1.f);
    std::fill_n(b,count,1.f);
    check(width,count);
    b[count-1]=std::bit_cast<float>(0x3f7fffffu);
    check(width,count);
    a[0]=0.f; b[0]=-0.f;
    check(1,1);
    b[512]=0.25f;
    check(27,513);
    std::fill_n(b,count,0.5f);
    check(width,count);
    for (int i=1;i<argc;i+=2) {
        auto load=[](const char* path,float* target) {
            std::ifstream file(path,std::ios::binary);
            Require(file.read(reinterpret_cast<char*>(target),bytes) && file.peek()==EOF,"bad image");
        };
        load(argv[i],a); load(argv[i+1],b);
        check(width,count);
    }
    std::printf("%d mismatched D32 pairs recovered after reuse\n",evidence);
    Require(!d.validation,"Vulkan validation");
    std::printf("PASS %d CPU/GPU pairs, %zu bytes per result, validation clean\n",runs,sizeof(DepthSummary));
}
