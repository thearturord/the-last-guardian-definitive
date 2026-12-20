// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdlib>
#include "render_core/m5_publication.h"
#include "render_core/upload_packet.h"
#include <string_view>
#include "native/native_coord_trace.h"
#include "native/native_vkb_stream.h"

namespace Core::Vkb::CoordTrace {
// TLG_M5_INPUTS=1, with TLG_COORD_DECLARE and a coordination capture.
// Observe the resolved external bindings before recording. Deliberately
// separate from Job::Publish: these are not promises about host writes,
// query state, private constants, transitions or submission authority.
struct Inputs final : Stream::UseSink {
    explicit Inputs(u32 job) : id(job) {}
    static bool Watching(u32 job) { return job && Active(); }
    static bool Active() {
        if (!Armed()) return false;
        static const bool enabled=[] {
            const char* v=std::getenv("TLG_M5_INPUTS");
            return v && std::string_view(v)=="1";
        }();
        return enabled;
    }
    static void Note(u8 event,u32 job,const Stream::Use& u) {
        Ev(event,job,u.handle,u.begin | (u64{u.image}<<62) | (u64{u.write}<<63),
           u.end | (u64{u.write}<<63));
    }
    void Add(const Stream::Use& u) override {
        Note(PreparedUse,id,u);
        ++count;
    }
    void Finish(u8 tag, bool known) const {
        Ev(Prepared,id,tag,count,known);
    }
    u32 id;
    u64 count{};
};

// This contract can only be used behind a real ungranted writer in
// the same ordered graphics stream. It never certifies external data
// for speculative execution, or feeds C5's producer_authorized bit.
struct DrawConsumer : Stream::Job {
    bool resolved{};
    virtual void ReadBuffers(Stream::UseSink&) const = 0;
};
inline bool DrawGraph() {
    static const bool on=[] {
        const auto* v=std::getenv("TLG_M5_DRAW_GRAPH");
        return v && std::string_view(v)=="1";
    }();
    return on;
}

inline bool CameraRecord() {
    static const bool on=[] {
        const auto* v=std::getenv("TLG_M5_CAMERA_RECORD");
        return v && std::string_view(v)=="1";
    }();
    return on;
}

inline bool Boundaries() {
    static const bool on=[] {
        const auto* v=std::getenv("TLG_M5_BOUNDARIES");
        return v && std::string_view(v)=="1";
    }();
    return on;
}

enum class PacketMode : unsigned { Off, Observe, Send, Reject };
inline PacketMode UploadMode() {
    static const auto mode=[] {
        const auto* v=std::getenv("TLG_M5_PACKET");
        if (!v || !Boundaries()) return PacketMode::Off;
        const std::string_view name(v);
        if (name=="check") return PacketMode::Observe;
        if (name=="1") return PacketMode::Send;
        if (name=="reject") return PacketMode::Reject;
        return PacketMode::Off;
    }();
    return mode;
}
// A positive type test distinguishes an owned command payload from
// deferred host reads with the same Work code or destination length.
struct FrozenTransfer : Stream::Job {
    virtual u64 PayloadBytes() const = 0;
};

// A conditional contract is deliberately separate from Job::Publish.
// It can be consumed by the M5 graph audit, never the older scheduler
// that only understands unconditional access. Preserve NoPrerecordNext.
template<class F> struct Composite final : Stream::Job {
    F run;
    u32 program;
    std::vector<Stream::Use> base,extra;
    Composite(F&& fn,u32 hash,std::vector<Stream::Use> ordinary,std::vector<Stream::Use> other)
        :run(std::move(fn)),program(hash),base(std::move(ordinary)),extra(std::move(other)) {
        work=Stream::Work::Dispatch;
    }
    void Prepare() override {
        if (!Inputs::Watching(coord_id) || base.empty() || !copies_first.empty()) return;
        for (const auto& u:base) Inputs::Note(ContractBase,coord_id,u);
        for (const auto& u:extra) Inputs::Note(ContractExtra,coord_id,u);
        Ev(Contract,coord_id,program,base.size(),extra.size());
    }
    void Run(vk::CommandBuffer cb) override { run(cb); }
};
} // namespace Core::Vkb::CoordTrace
