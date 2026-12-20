// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "lighting/constants.h"
#include "lighting/gpu.h"
#include "render_gpu/host_buffer.h"
#include "render_gpu/plan_barriers.h"
#include "render_gpu/published_buffer.h"
#include <cstring>

namespace lighting {
/// One ordered graphics-queue interval. The caller must guarantee the exact
/// producer position, GENERAL images and no foreign-queue or host writers.
/// Retain the returned packet on the recording through its final timeline
/// value. A handle pin by itself does not establish a producer position.
struct Handoff {
    FrameStamp stamp{};
    std::shared_ptr<const void> pins;
    Bindings bound;
    std::array<gpu::Home, Images> images{};
    std::array<u64, Images> imageVersions{};
    std::array<u64, Buffers> bufferVersions{};
    std::array<std::vector<u8>,2> constants; // published CPU bytes
};

// Include each direction for storage updated in place. The indirect
// command consumes a distinct twelve-byte subrange.
template<class Visit>
void VisitStageBuffers(const Pass& pass,const Bindings& bindings,Visit visit) {
    const auto& spec=*pass.program;
    unsigned bit=0;
    for (auto role:spec.buffers) {
        const auto& b=bindings.buffers[static_cast<unsigned>(role)];
        if (!((spec.writes>>bit)&1) || ((spec.keeps>>bit)&1)) visit(b,false);
        if ((spec.writes>>bit)&1) visit(b,true);
        ++bit;
    }
    if (spec.descriptor_words) visit(bindings.words.at(spec.hash),false);
    if (pass.indirect) {
        auto a=bindings.buffers[static_cast<unsigned>(Buffer::Arguments)];
        a.offset+=pass.arguments;
        a.bytes=12;
        visit(a,false);
    }
}

class Packet {
    struct Copy {
        gpu::BufferBinding src;
        gpu::PublishedBuffer dst;
        std::vector<u8> frozen;
    };
    Deferred plan_;
    Bindings bind_;
    std::shared_ptr<const void> pins_;
    std::vector<Copy> copies_;
    gpu::HostBuffer words_;
    std::array<gpu::BarrierBatch,4> barriers_;
    static constexpr auto at=[](auto role){ return static_cast<std::size_t>(role); };
    static void Boundary(vk::CommandBuffer cb) {
        const vk::MemoryBarrier2 m{
            .srcStageMask=vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask=vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask=vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask=vk::AccessFlagBits2::eMemoryRead|vk::AccessFlagBits2::eMemoryWrite};
        cb.pipelineBarrier2({.memoryBarrierCount=1,.pMemoryBarriers=&m});
    }
public:
    // Only the three programs after the original tile producer. No recording
    // or external writes on refusal. A fresh import table for this interval
    // is valid only between the two full same-queue barriers.
    static std::shared_ptr<const Packet> Prepare(VmaAllocator allocator,const Gpu& gpu,
                                                const Facts& facts,Handoff hand,std::string& why) {
        const auto refuse=[&](std::string reason)->std::shared_ptr<const Packet>{
            why=std::move(reason); return {};
        };
        if (!allocator || !hand.pins || !hand.stamp.valid() || hand.stamp!=facts.stamp)
            return refuse("unretained or stale lighting handoff");
        auto made=Plan(facts,Reach::Lighting);
        if (!ok(made)) return refuse(std::get<Refusal>(made).detail);
        auto p=std::make_shared<Packet>();
        auto& plan=p->plan_=std::move(std::get<Deferred>(made));
        if (plan.passes.size()!=3) return refuse("unsupported deferred span");
        p->pins_=std::move(hand.pins);
        auto& b=p->bind_=std::move(hand.bound);
        b.words.clear();
        Imports imports;
        ResourceTable table{facts.stamp};
        auto imported=Import(plan,imports,table,
            [&](Image i){return Imports::Content{.token=hand.imageVersions[at(i)]};},
            [&](Buffer i){return Imports::Content{.token=hand.bufferVersions[at(i)]};});
        if (!ok(imported)) return refuse(std::get<Refusal>(imported).detail);
        auto names=std::get<Names>(imported);
        std::map<Key,gpu::Home> homes;
        for (std::size_t i=0;i<Images;++i) if (names.images[i].valid()) {
            const auto& home=hand.images[i];
            if (!home.image || !home.aspect || !hand.imageVersions[i] || !b.images[i])
                return refuse("unavailable image");
            if (i!=at(Image::SceneColour) && home.image==hand.images[at(Image::SceneColour)].image)
                return refuse("sampled colour output");
            homes[names.images[i]]=home;
        }
        for (std::size_t i=0;i<Buffers;++i) if (names.buffers[i].valid()) {
            const auto& x=b.buffers[i];
            if (!hand.bufferVersions[i]) return refuse("unavailable buffer");
            if (i<hand.constants.size()) continue;
            if (!x.buffer || x.bytes!=plan.buffers[i].bytes || x.offset<names.parts[i].begin ||
                x.offset>~u64{}-x.bytes) return refuse("invalid input range");
            homes[names.buffers[i]]={.buffer=x.buffer,.offset=x.offset-names.parts[i].begin};
        }
        auto declared=Declare(plan,names);
        if (!ok(PlanFrame(declared,table,{},{}))) return refuse("source alias or missing producer");
        PassDecl transfer{.name="freeze lighting inputs"};
        for (Buffer role:{Buffer::ViewConstants,Buffer::LightConstants,Buffer::Lights,
                          Buffer::Spots,Buffer::Table,Buffer::Probes}) {
            const auto i=at(role);
            const auto n=plan.buffers[i].bytes;
            const auto key=Key{facts.stamp.load,static_cast<u32>(Images+Buffers+i+1),1,Kind::Resource};
            auto dst=gpu::PublishedBuffer::Destination(allocator,facts.stamp,key,hand.bufferVersions[i],1,n,1);
            if (!names.buffers[i].valid() || !dst.state.lease) return refuse("missing private destination");
            Copy x{.dst=std::move(dst)};
            if (i<hand.constants.size()) {
                x.frozen=std::move(hand.constants[i]);
                if (!ConstantCopy::Valid(role,x.dst.binding,x.frozen)) return refuse("invalid CPU snapshot");
            } else {
                x.src=b.buffers[i];
                if ((x.src.offset|n)&3) return refuse("unaligned device copy");
                transfer.uses.push_back({names.buffers[i],Stage::Copy,false,names.parts[i]});
            }
            transfer.uses.push_back({key,Stage::Copy,true,{0,n}});
            table.Set(x.dst.state);
            b.buffers[i]=x.dst.binding;
            names.buffers[i]=key;
            names.parts[i]={0,n};
            homes[key]={.buffer=x.dst.binding.buffer};
            p->copies_.push_back(std::move(x));
        }
        const auto& first=*plan.passes.front().program;
        const auto words=DescriptorWords(first,plan);
        if (words.empty() || !p->words_.Make(allocator,words.size()*4,gpu::HostBuffer::For::Shaders))
            return refuse("missing private descriptor words");
        std::memcpy(p->words_.As<u8>(),words.data(),words.size()*4);
        b.words[first.hash]={p->words_.Handle(),0,words.size()*4};
        if (!gpu.Resolves(plan,b,why)) return {};
        declared=Declare(plan,names);
        declared.insert(declared.begin(),std::move(transfer));
        auto answer=PlanFrame(declared,table,{},{});
        if (!ok(answer)) return refuse(std::get<Refusal>(answer).detail);
        const auto& graph=std::get<FramePlan>(answer);
        if (graph.steps.size()!=4) return refuse("incomplete lighting graph");
        for (unsigned i=0;i<4;++i) {
            const auto& step=graph.steps[i];
            if (step.pass!=i || step.lane!=Lane::Graphics || step.waits_frame || !step.waits.empty())
                return refuse("outside the ordered interval");
            for (const auto& barrier:step.before) {
                if (barrier.resource.valid() && !homes.contains(barrier.resource))
                    return refuse("unresolved barrier");
                p->barriers_[i].Add(barrier,[&](Key k){return homes.at(k);});
            }
        }
        return p;
    }

    // Extra storage used by this packet, over the externally validated
    // descriptor set. The caller retains the original bindings for fallback.
    template<class Visit> void VisitBuffers(unsigned index, Visit visit) const {
        if (index==0) {
            for (const auto& x:copies_) {
                if (x.src.buffer) visit(x.src,false);
                visit(x.dst.binding,true);
            }
        }
        VisitStageBuffers(plan_.passes.at(index),bind_,visit);
    }

    // The encoder owns this storage. The command observer checks both
    // the actual descriptor and the words in its host allocation.
    [[nodiscard]] const gpu::HostBuffer& DescriptorBlock() const { return words_; }

    // Execute only at the corresponding original release position. A
    // diagnostic may read scene colour between stages. In this case it
    // inserts its own transfer boundaries.
    void RecordStage(vk::CommandBuffer cb,const Gpu& gpu,unsigned index) const {
        if (index>=3) return;
        if (!index) Freeze(cb);
        barriers_[index+1].Record(cb);
        gpu.Encode(cb,plan_.passes[index],bind_);
        if (index==2) Boundary(cb);
    }
    void Record(vk::CommandBuffer cb,const Gpu& gpu) const {
        for (unsigned i=0;i<3;++i) RecordStage(cb,gpu,i);
    }
private:
    void Freeze(vk::CommandBuffer cb) const {
        Boundary(cb);
        barriers_[0].Record(cb);
        for (const auto& copy:copies_) {
            const auto& dst=copy.dst.binding;
            if (copy.src.buffer) cb.copyBuffer(copy.src.buffer,dst.buffer,
                vk::BufferCopy{copy.src.offset,dst.offset,dst.bytes});
            else ConstantCopy::Record(cb,dst,copy.frozen);
        }
    }
};
} // namespace lighting
