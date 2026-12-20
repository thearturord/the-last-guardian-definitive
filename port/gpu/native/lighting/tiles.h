// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "lighting/chain.h"
#include "lighting/packet.h"

namespace lighting {
// A frame-local graph executed in stream order. The draw and dispatch
// jobs retain their inputs on the command through GPU completion.
class Schedule {
    u32 done_{};
    Chain chain_;
public:
    explicit Schedule(Chain c):chain_(std::move(c)) {}
    bool Begin(Chain::Step step) {
        if (!chain_.Ordered(step,done_)) return false;
        done_|=1u<<step;
        return true;
    }
    void Sync(vk::CommandBuffer cb,Chain::Step step) const {
        gpu::BarrierBatch batch;
        for (auto barrier:chain_.graph.steps[step].before) {
            // Different device views may span the same allocation. Order
            // the planned access scopes across every alias in this release.
            barrier.resource={};
            batch.Add(barrier,[](Key){return gpu::Home{};});
        }
        batch.Record(cb);
    }
    static void Fence(vk::CommandBuffer cb) {
        constexpr auto all=vk::PipelineStageFlagBits2::eAllCommands;
        constexpr auto write=vk::AccessFlagBits2::eMemoryWrite;
        const vk::MemoryBarrier2 m{.srcStageMask=all,.srcAccessMask=write,
            .dstStageMask=all,.dstAccessMask=write|vk::AccessFlagBits2::eMemoryRead};
        cb.pipelineBarrier2({.memoryBarrierCount=1,.pMemoryBarriers=&m});
    }
};

// Three compute dispatches. Private copies are needed for the four light
// tables. Take them immediately before populate, at their real consumer,
// after the game's uploads. Outputs stay in their exact original ranges.
class TilePacket {
    Deferred plan_;
    Bindings bound_;
    std::shared_ptr<const void> pins_;
    struct Copy {gpu::BufferBinding src; gpu::PublishedBuffer dst;};
    std::vector<Copy> copies_;
    std::array<gpu::HostBuffer,3> host_;
    static constexpr auto at=[](auto role){return static_cast<std::size_t>(role);};
public:
    static std::shared_ptr<const TilePacket> Prepare(VmaAllocator allocator,const Gpu& gpu,
        const Deferred& d,Handoff hand,std::string& why) {
        const auto refuse=[&](const std::string& msg)->std::shared_ptr<const TilePacket>{why=msg;return {};};
        if (!allocator || !hand.pins || !hand.stamp.valid() || hand.stamp!=d.stamp || d.passes.size()!=6)
            return refuse("unretained tile handoff");
        auto p=std::make_shared<TilePacket>();
        p->pins_=std::move(hand.pins);
        auto& plan=p->plan_=d;
        plan.passes.resize(3);
        auto& b=p->bound_=std::move(hand.bound);
        b.words.clear();
        const auto publish=[&](unsigned slot,const auto& data,gpu::BufferBinding& to) {
            auto& host=p->host_[slot];
            const auto bytes=data.size()*sizeof(u32);
            if (!bytes || !host.Make(allocator,bytes,gpu::HostBuffer::For::Shaders)) return false;
            std::memcpy(host.As<u8>(),data.data(),bytes);
            to={host.Handle(),0,bytes};
            return true;
        };
        if (!publish(0,plan.tile_constants,b.buffers[at(Buffer::TileConstants)]))
            return refuse("private tile constants");
        for (unsigned j=0;j<3;++j) {
            const auto& spec=*plan.passes[j].program;
            if (spec.descriptor_words && !publish(j,DescriptorWords(spec,plan),b.words[spec.hash]))
                return refuse("private tile descriptors");
            for (auto r:spec.images) {
                if (!hand.imageVersions[at(r)] || !hand.images[at(r)].image || !b.images[at(r)])
                    return refuse(NameOf(r));
            }
            for (auto r:spec.buffers) if (r!=Buffer::TileConstants) {
                const auto& src=b.buffers[at(r)];
                if (!hand.bufferVersions[at(r)] || !src.buffer || !src.bytes ||
                    src.bytes!=plan.buffers[at(r)].bytes || src.offset>~u64{}-src.bytes)
                    return refuse(NameOf(r));
            }
        }
        for (auto r:{Buffer::Lights,Buffer::Spots,Buffer::Probes,Buffer::MoreProbes}) {
            const auto i=at(r);
            auto& src=b.buffers[i];
            const auto key=Key{d.stamp.load,static_cast<u32>(Images+Buffers+i+1),1,Kind::Resource};
            if ((src.offset|src.bytes)&3) return refuse("tile transfer alignment");
            auto dst=gpu::PublishedBuffer::Destination(allocator,d.stamp,key,hand.bufferVersions[i],1,src.bytes,1);
            if (!dst.state.lease) return refuse("private tile table");
            p->copies_.push_back({src,std::move(dst)});
            src=p->copies_.back().dst.binding;
        }
        if (!gpu.Resolves(plan,b,why)) return {};
        return p;
    }
    // Extra storage used by this packet, over the externally validated
    // descriptor set. The caller retains the original bindings for fallback.
    template<class Visit> void VisitBuffers(unsigned index, Visit visit) const {
        if (index==2) {
            for (const auto& x:copies_) {
                if (x.src.buffer) visit(x.src,false);
                visit(x.dst.binding,true);
            }
        }
        VisitStageBuffers(plan_.passes.at(index),bound_,visit);
    }

    const gpu::HostBuffer& Published(unsigned i) const { return host_.at(i); }
    void Record(vk::CommandBuffer cb,const Gpu& gpu,unsigned index) const {
        if (index==2) {
            Schedule::Fence(cb);
            for (const auto& x:copies_) cb.copyBuffer(x.src.buffer,x.dst.binding.buffer,
                vk::BufferCopy{x.src.offset,x.dst.binding.offset,x.src.bytes});
            Schedule::Fence(cb);
        }
        gpu.Encode(cb,plan_.passes.at(index),bound_);
    }
};
} // namespace lighting
