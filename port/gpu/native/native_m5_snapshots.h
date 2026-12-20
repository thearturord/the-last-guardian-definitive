// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstring>
#include "native/native_m5_inputs.h"
#include "native/native_vkb_objects.h"
#include "native/frame_passes/skin.h"

namespace Core::Vkb::Stream {
// Duplicate a live pose owner's section pins into a job. Each recorder
// converts its pins against its own timeline value, including split jobs.
void ShareHostPins(RingPins& dst,const RingPins& src);
}
namespace Core::Vkb::CoordTrace {
enum class SnapshotMode { Off, Check, Bind, Reject };
inline SnapshotMode Snapshots() {
    static const auto mode=[] {
        const auto* v=std::getenv("TLG_M5_SNAPSHOTS");
        if (v && std::string_view(v)=="1") return SnapshotMode::Bind;
        if (v && std::string_view(v)=="check") return SnapshotMode::Check;
        if (v && std::string_view(v)=="reject") return SnapshotMode::Reject;
        return SnapshotMode::Off;
    }();
    return mode;
}

// Only the synchronous GenerateSkin call can publish a matrix span.
// A nested or later generation never inherits the preceding generation.
struct PoseScope {
    static inline thread_local PoseScope* current{};
    PoseScope* prior{};
    u64 address{},size{};
    Stream::RingPins pins;
    Stream::Slice copy;
    PoseScope(u64 base,u64 bytes):prior(current),address(base),size(bytes) { current=this; }
    ~PoseScope() { current=prior; }
    PoseScope(const PoseScope&)=delete;
};

struct SnapshotsForJob {
    struct Entry {
        u32 index,slot;
        u64 address,size;
        Stream::Slice copy;
        bool pose;
    };
    std::vector<Entry> entries;
    Stream::RingPins pins;
    bool compared{},equal{},apply{};

    static bool Small(u32 hash,u64 bytes) {
        switch (hash) {
        case 0x54b67dbe: return bytes==48;
        case 0xc47e2cf0: case 0xcda6fb39: return bytes==32;
        case 0x1d99a308: return bytes==288 || bytes==32;
        case 0xee29a0b1: return bytes==608 || bytes==32;
        case 0xeb218825: return bytes==32 || bytes==1456;
        case 0xa3c4525b: return bytes==32 || bytes==64 || bytes==1456;
        default: return false;
        }
    }

    void Capture(u32 hash,u32 index,u32 slot,u64 address,u64 bytes,
                 const Stream::Use& use,u64 alignment) {
        if (!address || !bytes || address>~u64{}-bytes || use.write || use.image ||
            use.end<=use.begin || use.end-use.begin!=bytes) return;
        bool pose=false;
        for (auto l:frame_passes::skin::layouts)
            if (l.hash==hash && l.phase==frame_passes::skin::Phase::Pose) pose=true;
        if (!pose && !Small(hash,bytes)) return;
        BufferWindow w{};
        if (ConstantHostRange(address,bytes)!=HostRange::FrameRing ||
            !BufferInRing(address,bytes,w) || w.offset!=use.begin ||
            Stream::BufferUse(w.buffer,w.offset,bytes,false).handle!=use.handle) return;
        auto* p=PoseScope::current;
        if (pose) {
            if (!p || p->address!=address || !p->size || p->size%64 || p->size>bytes ||
                p->size>(4ull<<20)) return;
            bytes=p->size;
        }
        Stream::Slice copy{};
        if (pose && p->copy.buffer) {
            copy=p->copy;
        } else {
            copy=Stream::HostRingFor(pose ? p->pins : pins,bytes,alignment);
            std::memcpy(copy.data,reinterpret_cast<const void*>(address),bytes);
            if (Snapshots()==SnapshotMode::Reject)
                *static_cast<u8*>(copy.data)^=1; // private control, never bind it
            if (pose) p->copy=copy;
        }
        if (pose) Stream::ShareHostPins(pins,p->pins);
        entries.push_back({index,slot,address,bytes,copy,pose});
    }

    // Only on the ordinary graphics handoff. A concurrent rewrite, an
    // unobserved cut or a control keeps all original bindings for this job.
    void Compare(u32 id,bool safe) {
        compared=true;
        equal=true;
        for (auto& e:entries) {
            const bool exact=std::memcmp(e.copy.data,reinterpret_cast<const void*>(e.address),e.size)==0;
            equal=equal && exact;
            Ev(SnapshotRead,id,e.index|(u64{e.slot}<<32)|(u64{e.pose}<<62)|(u64{exact}<<63),e.address,e.size);
        }
        apply=safe && equal && Snapshots()==SnapshotMode::Bind;
    }
    template<class Buffers,class Push>
    void Record(Buffers& buffers,Push& push) const {
        if (!compared) return;
        for (const auto& e:entries) {
            auto& desc=buffers[e.slot];
            if (apply) {
                desc=vk::DescriptorBufferInfo{e.copy.buffer,e.copy.offset,e.size};
                push.buf_offsets[e.slot]=0;
            }
            const auto used=Stream::BufferUse(desc.buffer,desc.offset+push.buf_offsets[e.slot],
                                               desc.range-push.buf_offsets[e.slot],false);
            Ev(SnapshotBind,Current(),e.index|(u64{apply}<<63),used.handle,used.begin);
        }
    }
};
} // namespace Core::Vkb::CoordTrace
