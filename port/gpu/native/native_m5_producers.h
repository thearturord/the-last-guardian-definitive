// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "native/native_m5_snapshots.h"
#include "native/native_vkb_pins.h"

namespace Core::Vkb::CoordTrace {
inline bool WatchProducers() {
    static const bool on=[] {
        const auto* v=std::getenv("TLG_M5_PRODUCERS");
        return v && std::string_view(v)=="1";
    }();
    return on && Inputs::Active();
}

// Instantiated only for ordinary, declared, traced graphics dispatches.
// Private constants retain their existing RingPins. The ranges here are
// exactly the published external reads, indexed before deduplication.
struct Producer : Stream::Job {
    struct Read { u32 index; DeviceBorrow binding; };
    std::vector<Read> reads;
    u64 label{},cut{};
    size_t kept{};
    std::shared_ptr<SnapshotsForJob> snapshots;
    std::shared_ptr<const void> ticket;

    void Bind(std::vector<Stream::Use> uses, std::span<const ContentAsk> asks,
              std::span<const vk::DescriptorImageInfo> images, size_t image_start) {
        work=Stream::Work::Dispatch;
        declared=std::make_unique<std::vector<Stream::Use>>(std::move(uses));
        label=ContentLabel();
        std::vector<ContentFacts> facts(asks.size());
        PeekContents(asks,facts);
        for (u32 i=0;i<declared->size();++i) {
            const auto& u=(*declared)[i];
            if (u.write) continue;
            const auto& a=asks[i];
            vk::ImageView view{};
            if (u.image && i>=image_start && i-image_start<images.size())
                view=images[i-image_start].imageView;
            auto& f=facts[i];
            // Never pin a different slot just because the address resolved.
            if (f.handle!=u.handle || f.offset!=u.begin ||
                (u.image ? !a.view || !view :
                 !a.address || u.end<=u.begin || a.size!=u.end-u.begin))
                f.there=false;
            reads.push_back({i,{a,f,view}});
        }
    }
};

template<class F> struct ProducerDispatch final : Producer {
    F run;
    explicit ProducerDispatch(F&& f):run(std::move(f)) {}
    void Run(vk::CommandBuffer cmd) override {
        if (ticket) {
            Stream::KeepForCommand(ticket);
            Ev(ProducerKeep,coord_id,cut,kept,reads.size());
        }
        run(cmd);
    }
};
} // namespace Core::Vkb::CoordTrace
