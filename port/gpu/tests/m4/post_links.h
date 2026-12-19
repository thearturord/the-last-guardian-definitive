// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "frame_passes/post.h"
#include <nlohmann/json.hpp>
#include <map>
#include <set>

namespace m4_test {
// An interval has no implied connection to the previous interval. Keep
// only actual outputs from this replay. A texture name alone never proves
// that these are the bytes the next recorded command read.
class PostLinks {
    using u32=frame_passes::u32;
    using u64=frame_passes::u64;
    using json=nlohmann::json;
    using Bytes=std::vector<std::uint8_t>;
    using View=frame_passes::PostView;
    struct Output {u64 shader; u32 format; Bytes bytes;};
    std::map<std::pair<u64,u32>,Output> prior;
public:
    unsigned connected{};
    void put(u64 shader,View v,const Bytes& bytes) {
        const auto n=u64(v.size.width)*v.size.height*(v.size.format==9?1:4);
        if(v.levels!=1 || bytes.size()!=n)throw std::runtime_error("unexpected post output extent");
        const auto key=std::pair{v.texture,v.mip};
        auto it=prior.find(key);
        // Post2 replaces Post1's target. Its input is a separate image.
        if(it!=prior.end() && !(shader==frame_passes::Post2 && it->second.shader==frame_passes::Post1))
            throw std::runtime_error("repeated post output");
        prior[key]={shader,v.size.format,bytes};
    }
    // Keep imported levels, including the last level of the bloom chain.
    // Compare only texels. Capture padding between mip levels is undefined.
    bool supply(u64 shader,unsigned slot,u32 outMip,View v,const json& parts,Bytes& input) {
        using namespace frame_passes;
        u64 producer=0;
        u32 mip=0;
        if(shader==BloomX){producer=outMip==3?Bright:BloomAdd;mip=outMip;}
        if(shader==BloomY){producer=BloomX;mip=outMip;}
        if(shader==BloomAdd){producer=slot?Bright:BloomY;mip=slot?outMip:outMip+1;}
        if(shader==DofX && slot==0)producer=DofY;
        if(shader==Post1 && slot==1)producer=DofX;
        if(shader==BilateralY)producer=BilateralX;
        if(shader==Post2 && slot==2)producer=BloomY;
        if(!producer)return false;
        bool seen=false;
        if(parts.size()!=v.levels)throw std::runtime_error("wrong post part count");
        for(unsigned j=0;j<v.levels;++j) {
            const auto& r=parts.at(j);
            if(r.at(1)!=1 || r.at(2)!=j || r.at(3)!=0 || r.at(4)!=(v.size.width>>j) ||
               r.at(5)!=(v.size.height>>j) || r.at(6)!=1)throw std::runtime_error("wrong post part");
            auto it=prior.find({v.texture,v.mip+j});
            if(it==prior.end())continue;
            auto& out=it->second;
            const auto start=r.at(0).get<u64>();
            if(out.format!=v.size.format || start>input.size() || out.bytes.size()>input.size()-start ||
               !std::equal(out.bytes.begin(),out.bytes.end(),input.begin()+start))
                throw std::runtime_error("post input version mismatch");
            if(v.mip+j==mip && out.shader==producer)seen=true;
            std::copy(out.bytes.begin(),out.bytes.end(),input.begin()+start);
        }
        if(!seen)throw std::runtime_error("missing post producer");
        ++connected;
        return true;
    }
    // Again::Run uses one scratch image per output texture. Bright writes
    // four disjoint one-level views of the same texture. Give each its own
    // scratch name only after the actual views and access modes passed.
    static void splitBright(json& images) {
        std::set<u64> names,views;
        for(const auto& v:images)names.insert(v.at("texture").get<u64>());
        auto scratch=~u64{0};
        for(unsigned i=3;i<7;++i) {
            auto& v=images.at(i);
            if(!views.insert(v.at("view").get<u64>()).second || !v.at("written").get<bool>() ||
               v.at("base_mip")!=i-3 || v.at("size").at(2)!=1)throw std::runtime_error("bad bright view");
            while(names.contains(scratch))--scratch;
            v.at("texture")=scratch--;
        }
    }
};
} // namespace m4_test
