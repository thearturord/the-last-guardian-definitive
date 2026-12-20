// SPDX-License-Identifier: GPL-2.0-or-later
// Open the real loader on miniature same-frame references. Provide an empty
// temporary directory with "pieces" linked to a completed capture.
#include "scene_replay/dataset.h"
#include <iostream>

int main(int argc,char** argv) {
    if (argc!=2) return 2;
    const std::filesystem::path root=argv[1];
    if (exists(root/"dataset.json") || exists(root/"frames.jsonl")) return 2;
    std::ofstream(root/"dataset.json") << R"({"version":1})";
    const std::string hash="ff01b5df3b7c47f28b11f7601280e596";
    using dataset::json;
    json ref={{"view",9},{"kept",true},{"piece",""},{"content",{10,11,12,true}}};
    json saved=ref;
    saved["piece"]=hash;
    saved["kept"]=false;
    auto frame=[](int f,const json& t) {
        return json{{"n",f},{"device",{{"buffers",json::array()},{"textures",json::array({t})}}}};
    };
    int cases=0;
    for (bool reverse : {true,false}) for (int fault=0;fault<9;++fault) {
        auto a=frame(1,ref), b=frame(1,saved);
        auto& t=b["device"]["textures"][0];
        if (fault==1) b["n"]=2;
        if (fault==2) t["view"]=8;
        if (fault>=3 && fault<=5) t["content"][fault-3]=99;
        if (fault==6) t["content"][3]=false;
        if (fault==7) a["device"]["textures"][0]["kept"]=false;
        if (reverse) std::swap(a,b);
        b["pass"]="second_light";
        std::ofstream file(root/"frames.jsonl");
        file<<a<<'\n'<<b<<'\n';
        if (fault==8) {
            auto c=frame(1,saved);
            c["pass"]="gbuffer";
            c["device"]["textures"][0]["piece"]="1234567890abcdef1234567890abcdef";
            file<<c<<'\n';
        }
        file.close();
        dataset::Set d;
        const auto err=d.Open(root.string());
        if (fault==8 ? err!="conflicting same-frame texture contents" :
            !err.empty() || d.twins!=(fault==0)) return 1;
        ++cases;
    }
    std::cout<<"PASS "<<cases<<" texture identity checks\n";
}
