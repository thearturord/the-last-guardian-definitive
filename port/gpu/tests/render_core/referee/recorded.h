// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdlib>
#include <fstream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include "../plan_cases.h"

namespace cases {
// Projection for the two existing referees. Each distinct interval is a
// separate surrogate resource. Preserve overlap by splitting at every
// endpoint (in particular the two indirect argument records). The colour
// target is imported and preserved. The real byte counts, storage identity
// and table producers are checked separately by verify_handoff.sh.
inline Case Recorded(const char* file) {
    using json=nlohmann::json;
    std::ifstream in(file);
    auto require=[](bool ok){ if (!ok) throw std::runtime_error("invalid lighting fixture"); };
    require(in.good());
    const std::string programs[]{"9c667237","d3bcee20","63375a84","c7bc26c4","f3d1253d","775d0654"};
    struct Access { bool image; u64 first,end; Stage stage; bool write,keep; };
    std::vector<std::vector<Access>> uses(12*7);
    std::set<u64> points;
    unsigned count=0;
    u64 indirect=0,colour=0;
    for (std::string line;std::getline(in,line);) {
        const auto d=json::parse(line);
        if (!d.contains("whole")) continue;
        auto program=d.at("program").get<std::string>();
        auto p=std::find(std::begin(programs),std::end(programs),program.substr(program.size()-8));
        if (p==std::end(programs)) continue; // fog lies outside this fixture
        const unsigned frame=count/6,step=count%6;
        require(frame<12 && d.at("whole").at("frame")==frame && p==programs+step);
        auto& pass=uses[7*frame+step+1];
        const auto& bindings=d.at("bindings");
        if (step==0) indirect=bindings.at(0).at(0).get<u64>();
        for (size_t i=0;i<bindings.size();++i) {
            const auto& b=bindings.at(i);
            u64 a=b.at(0),n=b.at(1);
            if (!a) continue;
            require(n && a+n>a);
            points.insert(a);
            points.insert(a+n);
            const bool counter=step==1 && i==0;
            if ((step==0 || counter) && i==0) require(a==indirect && n==24);
            pass.push_back({false,a,a+n,Stage::Compute,b.at(2).get<bool>(),counter});
        }
        for (auto& version:d.at("whole").at("upload_versions")) {
            if (!(step==2 || (step==4 && version.at(0)==2))) continue;
            const auto& b=bindings.at(version.at(0).get<size_t>());
            u64 a=b.at(0),n=b.at(1);
            require(a && n && !b.at(2).get<bool>() && version.at(4).get<bool>());
            uses[7*frame].push_back({false,a,a+n,Stage::Copy,true,false});
        }
        require(d.at("whole").at("indirect")==bool(step==3 || step==4));
        if (step==3 || step==4) {
            u64 a=indirect+(step==3?12:0);
            points.insert(indirect+12);
            pass.push_back({false,a,a+12,Stage::Indirect,false,false});
        }
        int targets=0;
        for (const auto& im:d.at("whole").at("images")) {
            u64 id=im.at("texture");
            bool w=im.at("written");
            require(id!=0);
            if (w) {
                if (step==3) colour=id;
                require(id==colour);
                ++targets;
            }
            pass.push_back({true,id,0,Stage::Compute,w,w});
        }
        require(targets==(step>=3?1:0));
        ++count;
    }
    require(count==72);
    Case f;
    std::map<std::pair<bool,u64>,Key> keys;
    for (size_t i=0;i<uses.size();++i) {
        require(!uses[i].empty() && (i%7 || uses[i].size()==4));
        PassDecl node{.name="step"+std::to_string(i)};
        std::set<u32> touched;
        for (const auto& a:uses[i]) {
            auto add=[&](u64 pos) {
                auto& key=keys[{a.image,pos}];
                if (!key.valid()) key=f.Add({.name=(a.image?"img":"buf")+std::to_string(pos),.image=a.image}).key;
                require(touched.insert(key.index).second);
                node.uses.push_back({key,a.stage,a.write,{},a.keep});
            };
            if (a.image) add(a.first);
            else for (auto it=points.lower_bound(a.first);it!=points.end() && *it<a.end;++it) add(*it);
        }
        f.passes.push_back(std::move(node));
    }
    auto plan=PlanFrame(f.passes,f.table,{});
    require(ok(plan) && Judge(f,std::get<FramePlan>(plan)).empty());
    std::printf("Recorded lighting projection: %zu resources, %zu steps, 12 frames\n",keys.size(),f.passes.size());
    return f;
}
} // namespace cases
