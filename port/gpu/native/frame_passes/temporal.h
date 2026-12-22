// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <cstdint>
#include <optional>

namespace frame_passes {
struct Temporal {
    using Id=std::uint64_t;
    struct Image {
        Id storage{};
        unsigned width{},height{},format{};
    };
    struct Request {
        std::array<Id,2> outputs{}; // candidate environment colours
        Id lit{};
        std::array<Id,2> history{};
        unsigned current{};
    };
    struct Choice { Id colour{},history{}; unsigned next{}; };
    static constexpr std::optional<Choice> Plan(const Request& r) {
        if(!r.lit || r.current>1 || !r.history[r.current] || !r.outputs[0])return {};
        const auto next=r.current^1u;
        Choice out{r.outputs[r.outputs[0]==r.lit],r.history[next],next};
        if(!out.colour || out.colour==r.lit || !out.history || out.history==r.history[r.current])return {};
        return out;
    }
    static constexpr bool Roles(Image colour,Image history,const std::array<Image,10>& read) {
        constexpr unsigned formats[]{122,130,64,76,97,97,130,122,122,37};
        const auto screen=[&](Image i){return i.width && i.height && i.width==colour.width && i.height==colour.height;};
        if(!screen(colour) || !screen(history) || colour.format!=122 || history.format!=122 ||
           !colour.storage || !history.storage || colour.storage==history.storage)return false;
        for(unsigned i=0;i<read.size();++i){
            const auto& in=read[i];
            if(!in.storage || in.storage==colour.storage || in.storage==history.storage ||
               in.format!=formats[i])return false;
        }
        return screen(read[0]) && screen(read[1]) && screen(read[6]) && screen(read[7]);
    }
};
}
