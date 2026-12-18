// SPDX-License-Identifier: GPL-2.0-or-later
#include "scene_replay/library.h"
#include "lighting_live/own.h"

// Keep this TU separate from the independent planner and image judge.
// Reserve and populate the memory here once, as in the other library cases.
dataset::Content& OpenLighting(const char* lib,const char* data,replay::Mapped*& memory,
                               std::shared_ptr<Core::LightingOwn::Encoder>& encoder) {
    setenv("TLG_VKB","1",1);
    static Library port;
    port.Open(lib,data);
    memory=&port.memory;
    Find<decltype(Core::LightingOwn::TlgLightingEncoder)>(port.lib,"TlgLightingEncoder")(encoder);
    if (!encoder) Library::End("missing lighting encoder");
    return port.content;
}

// Replay the live source tickets at the original single-release boundary.
// Only the registry lookup is substituted. IDs, write stamps, device
// ownership and the view types come from the captured dispatches. Physical
// handles and lifetimes belong to the real headless replay device.
#include "native/native_vkb_lighting.h"
#include "shots.h"
namespace {
namespace V=Core::Vkb;
namespace L=V::DeferredInputs;
thread_local std::shared_ptr<const void> keep;
std::shared_ptr<const void> CheckBatch(std::span<const V::DeviceBorrow> batch) {
    if (batch.size()!=27) return {};
    for (const auto& r:batch)
        if (!r.expected.there || !r.expected.handle || !r.expected.id ||
            bool(r.ask.view)!=bool(r.view)) return {};
    return keep;
}
}
lighting::Handoff FromTickets(const lighting::Shot& shot,const lighting::Deferred& d,
                              lighting::Handoff input) {
    using namespace lighting;
    if (shot.game.size()!=3 || d.passes.size()!=3) return {};
    const auto release=shot.game[0]->whole.at("device_borrow").at("release").get<render::u64>();
    L::Position pos{shot.facts.stamp,release,shot.n+1};
    L::Sources sources(pos);
    std::array<V::ContentFacts,Buffers> buffers{};
    std::array<V::ContentFacts,Images> images{};
    std::array<vk::ImageViewType,Images> types{};
    for (const auto& pass:d.passes) {
        const auto* dispatch=shot.Of(*pass.program);
        if (!dispatch) return {};
        const auto& w=dispatch->whole;
        const auto& record=w.at("device_borrow");
        if (record.at("release")!=release || !record.at("held").get<bool>()) return {};
        for (const auto& row:record.at("rows")) {
            const auto idx=row.at(1).get<std::size_t>();
            V::ContentFacts c{.id=row.at(2).get<render::u64>(),.stamp=row.at(3).get<render::u64>(),
                              .there=row.at(4).get<bool>()};
            if (row.at(0)=="image") {
                if (idx>=pass.program->images.size()) return {};
                const auto i=At(pass.program->images[idx]);
                const auto& x=w.at("images").at(idx);
                if (x.at("view")!=d.images[i].view || x.at("texture")!=c.id || !c.there) return {};
                types[i]=vk::ImageViewType(x.at("as").get<unsigned>());
                c.handle=reinterpret_cast<render::u64>(static_cast<VkImage>(input.images[i].image));
                if (images[i].there && images[i].id!=c.id) return {};
                images[i]=c;
            } else if (row.at(0)=="buffer") {
                if (idx>=pass.program->buffers.size() && (!w.at("indirect").get<bool>() ||
                    idx!=dispatch->bindings.size())) return {};
                const auto i=At(idx<pass.program->buffers.size()?pass.program->buffers[idx]:Buffer::Arguments);
                if (i<2) continue; // host constants, privately copied
                const auto& binding=input.bound.buffers[i];
                c.handle=reinterpret_cast<render::u64>(static_cast<VkBuffer>(binding.buffer));
                c.offset=binding.offset;
                if (!c.there || (buffers[i].there && (buffers[i].id!=c.id || buffers[i].stamp!=c.stamp)))
                    return {};
                buffers[i]=c;
            } else return {};
        }
    }
    for (auto i=At(Buffer::Table);i<=At(Buffer::Arguments);++i)
        if (!sources.Add(Buffer(i),d.buffers[i],buffers[i])) return {};
    for (std::size_t i=0;i<At(Image::DepthDrawn);++i)
        if (!sources.Add(Image(i),d.images[i],images[i],input.bound.images[i],input.images[i].image,types[i]))
            return {};
    keep=std::move(input.pins);
    auto h=std::move(sources).Seal(pos,std::move(input.constants),input.bound.samplers,CheckBatch);
    keep.reset();
    return h;
}
