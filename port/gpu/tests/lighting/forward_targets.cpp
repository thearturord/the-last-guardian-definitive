// SPDX-License-Identifier: GPL-2.0-or-later
// Cave S16 reference only. Verify each physical picture from the piece store.
// A write count here means changed values, never the number of shader invocations.
#include "scene_replay/pieces.h"
#include <nlohmann/json.hpp>
#include <array>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
using json = nlohmann::json;
using replay::u64;
using replay::u8;

namespace {
constexpr int N=320*180;
constexpr std::array formats{122,64,122,37,37,83,130};
using Picture=std::array<std::vector<u8>,7>;
using Counts=std::array<unsigned,8>;
void check(bool ok,const char* why) {
    if (!ok) throw std::runtime_error(why);
}
Counts changes(const Picture& a,const Picture& b) {
    Counts c{};
    for (int i=0;i<7;++i) {
        check(a[i].size()==(i==6?5:4)*N && b[i].size()==a[i].size(),"truncated image");
        for (int p=0;p<N;++p) {
            c[i]+=std::memcmp(&a[i][4*p],&b[i][4*p],4)!=0;
            if (i==6) c[7]+=a[i][4*N+p]!=b[i][4*N+p];
        }
    }
    return c;
}
void preserved(const Counts& c,int stage) {
    check(!c[7],"stencil changed");
    if (stage<2) check(!c[6],"leading depth changed");
    if (stage==1) check(c==Counts{},"image changed between lists");
}
// Compare the actual piece references. The reader below validates these
// content keys against decompressed bytes, including both D32S8 planes.
void handoff(const json& shot,const json& lighting,const json& geometry) {
    for (auto k : {0,1,2,3,4,6}) {
        const int binding=std::array{5,0,2,3,4,-1,1}[k];
        const auto& input=lighting.at(binding);
        check(input.at("written")==(k==0) &&
              input.at(k==0?"after":"before")==shot.at(k).at("piece"),"S14 to S16 content mismatch");
    }
    check(geometry.at(4).at("piece")==shot.at(5).at("piece"),"velocity content mismatch");
    check(geometry.at(7).at("piece")==shot.at(6).at("piece"),"early depth content mismatch");
}
json analyse(const json& f,const json& camera,const json& lighting,const replay::PieceReader& pieces) {
    const auto& s=f.at("s16");
    const auto& names=s.at("steps");
    check(f.at("seen_to_the_end") && !s.contains("error") && s.at("n")==f.at("n") &&
          s.at("view")==camera.at("frame_view") && s.at("view")==f.at("s11").at("view") &&
          names==json::array({"before700","after700","before760","after760"}) &&
          s.at("snapshots").size()==4,"unpaired camera or incomplete S16");
    handoff(s.at("snapshots").at("before700"),lighting,camera.at("snapshots").at("after"));
    std::array<Picture,4> pics;
    std::array<std::array<u64,7>,4> views{};
    for (int j=0;j<4;++j) {
        const auto& shot=s.at("snapshots").at(names.at(j).get<std::string>());
        check(shot.is_array() && shot.size()==7,"missing S16 target");
        std::set<u64> seen;
        for (int k=0;k<7;++k) {
            const auto& t=shot.at(k);
            const auto view=t.at("view").get<u64>();
            views[j][k]=view;
            check(view && seen.insert(view).second && t.at("size")==json::array({320,180,1,1}) &&
                  t.at("format")==formats[k] && t.at("view_format")==formats[k] &&
                  t.at("depth")==(k==6) && t.at("stencil")==(k==6),"unexpected S16 target");
            check(t.at("parts").size()==(k==6?2:1) && t.at("parts").at(0)==json::array({0,0,0,320,180}) &&
                  (k!=6 || t.at("parts").at(1)==json::array({N*4,0,0,320,180})),"invalid S16 planes");
            if (k>0 && k<6)
                check(view==camera.at("snapshots").at("after").at(k-1).at("view"),"other camera surfaces");
            if (j%2) check(view==views[j-1][k],"view changed inside list");
            if (k!=6) check(view==views[0][k],"colour view changed");
            const auto id=replay::Name::Parse(t.at("piece").get<std::string>());
            check(id.has_value(),"missing S16 bytes");
            std::string why;
            auto p=pieces.Get(*id,why);
            if (!p) throw std::runtime_error("S16 piece: "+why);
            pics[j][k]=std::move(*p);
        }
    }
    json result={{"n",f.at("n")},{"views",views}};
    for (int j=0;j<3;++j) {
        auto c=changes(pics[j],pics[j+1]);
        preserved(c,j);
        result["changed"].push_back(c);
    }
    return result;
}
void controls() {
    json geometry=json::array(),lighting=json::array(),shot=json::array();
    for (int i=0;i<8;++i) geometry.push_back({{"piece",i+10}});
    for (int i=0;i<6;++i) lighting.push_back({{"written",i==5},{"before",i},{"after",i+20}});
    lighting[1]["before"]=17;
    for (int k : {25,0,2,3,4,14,17}) shot.push_back({{"piece",k}});
    handoff(shot,lighting,geometry);
    for (int k=0;k<8;++k) {
        auto wrong=shot;
        auto camera=geometry;
        if (k==7) camera[7]["piece"]=0;
        else wrong[k]["piece"]=k==0 ? 5 : 99;
        bool refused=false;
        try { handoff(wrong,lighting,camera); } catch (const std::runtime_error&) { refused=true; }
        check(refused,"missed invalid forward input");
    }
    Picture a;
    for (int i=0;i<7;++i) a[i].resize((i==6?5:4)*N);
    for (int i=0;i<8;++i) {
        auto b=a;
        b[i==7?6:i][i==7?5*N-1:4*N-1]=1;
        Counts wanted{};
        wanted[i]=1;
        auto c=changes(a,b);
        check(c==wanted,"single pixel not located");
        for (int j=0;j<3;++j) {
            bool refused=false;
            try { preserved(c,j); } catch (const std::runtime_error&) { refused=true; }
            check(refused==(j==1 || i==7 || (i==6 && j==0)),"incorrect write policy");
        }
    }
}
} // namespace
int main(int argc,char** argv) try {
    controls();
    if (argc==2 && std::string(argv[1])=="--self-test") {
        std::cout<<"PASS 8 wrong inputs, 8 one-pixel controls, 24 boundary decisions\n";
        return 0;
    }
    check(argc==2,"expected one dataset");
    const std::string path=std::string(argv[1])+"/";
    replay::PieceReader pieces;
    check(pieces.Open(path+"pieces").empty() && !pieces.Torn(),"incomplete piece store");
    const auto index=json::parse(std::ifstream(path+"dataset.json"));
    std::map<u64,json> cameras;
    std::ifstream frames(path+"frames.jsonl");
    for (std::string line;std::getline(frames,line);) {
        auto r=json::parse(line);
        if (r.value("pass","")=="gbuffer")
            check(!r.contains("given_up") && cameras.emplace(r.at("n").get<u64>(),r).second,"missing or duplicate camera");
    }
    std::map<u64,json> lighting;
    std::ifstream dispatches(path+"dispatches.jsonl");
    for (std::string line;std::getline(dispatches,line);) {
        const auto r=json::parse(line);
        if (r.at("program")!="00000000775d0654") continue;
        const auto& w=r.at("whole");
        const auto& f=index.at("whole_frames").at(w.at("frame").get<std::size_t>());
        check(!f.at("n").is_null() && lighting.emplace(f.at("n").get<u64>(),w.at("images")).second,
              "unpaired or duplicate final lighting dispatch");
    }
    json rows=json::array();
    std::array<unsigned,2> visible{};
    for (const auto& frame:index.at("whole_frames")) {
        if (frame.at("n").is_null()) continue;
        auto it=cameras.find(frame.at("n").get<u64>());
        check(it!=cameras.end(),"unpaired S16");
        const auto row=analyse(frame,it->second,lighting.at(it->first),pieces);
        lighting.erase(it->first);
        for (int i=0;i<2;++i) visible[i]+=row.at("changed").at(i*2).at(0).get<unsigned>()>0;
        rows.push_back(row);
        cameras.erase(it);
    }
    check(cameras.empty() && lighting.empty() && rows.size()==12 && visible[0] && visible[1],"missing frame or no scene colour change");
    std::cout<<json{{"frames",rows},{"visible",visible}}.dump(2)<<"\n";
    return 0;
} catch(const std::exception& e) {
    std::cerr<<"OPEN "<<e.what()<<"\n";
    return 1;
}
