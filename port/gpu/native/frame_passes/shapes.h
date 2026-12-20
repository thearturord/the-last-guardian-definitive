// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <map>
#include <mutex>
#include <span>
#include <string>
#include "work.h"

// What the dispatches of a program the planner does not know arrive with (TLG_M4_PLAN=1): the distinct shapes and how often
// each came. Evidence for writing a rule in work.h, never a decision. Bounded: a program or a shape beyond the caps is only counted.
namespace frame_passes {
/// One line for one shape: groups, bytes of each buffer, each image as width x height x depth:format, samplers and what is written.
/// The written bindings are 64-bit masks: a program can have 40 buffers and 64 images, more than the planner's 31.
inline std::string ShapeText(std::array<u32,3> groups, std::span<const u64> bytes, std::span<const Image> images,
                             u32 samplers, u64 writeBuffers, u64 writeImages, bool indirect, bool shaped) {
    auto n=[](u64 v){ return std::to_string(v); };
    std::string t=indirect ? std::string{"indirect"} : "groups "+n(groups[0])+"x"+n(groups[1])+"x"+n(groups[2]);
    t+=" buffers";
    for(auto b:bytes) t+=" "+n(b);
    t+=" images";
    for(auto& i:images) t+=" "+n(i.width)+"x"+n(i.height)+"x"+n(i.depth)+":"+n(i.format);
    t+=" samplers "+n(samplers)+" writes "+n(writeBuffers)+"/"+n(writeImages);
    if(!shaped) t+=" (not every binding has a shape)";
    return t;
}
class ShapeCensus {
public:
    struct Program { u64 dispatches{}, beyond{}; std::map<std::string,u64> shapes; };
    constexpr ShapeCensus(std::size_t programs,std::size_t each) : programs_{programs}, each_{each} {}
    void Add(u64 program,std::string shape) {
        const std::scoped_lock lock{m_};
        auto it=seen_.find(program);
        if(it==seen_.end()) {
            if(seen_.size()>=programs_) { ++left_out_; return; }
            it=seen_.emplace(program,Program{}).first;
        }
        auto& p=it->second;
        ++p.dispatches;
        if(auto s=p.shapes.find(shape); s!=p.shapes.end()) ++s->second;
        else if(p.shapes.size()<each_) p.shapes.emplace(std::move(shape),1);
        else ++p.beyond;
    }
    /// A copy to report from, and the dispatches of programs beyond the cap.
    std::map<u64,Program> Programs() const { const std::scoped_lock lock{m_}; return seen_; }
    u64 LeftOut() const { const std::scoped_lock lock{m_}; return left_out_; }
private:
    mutable std::mutex m_;
    std::map<u64,Program> seen_;
    std::size_t programs_, each_;
    u64 left_out_{};
};
} // namespace frame_passes
