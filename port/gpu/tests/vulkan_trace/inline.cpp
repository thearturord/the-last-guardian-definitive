// SPDX-License-Identifier: GPL-2.0-or-later
// Compare literal bytes from vkCmdUpdateBuffer with the recorded GPU readbacks.
#include "scene_replay/pieces.h"
#include <iostream>
#include <stdexcept>
using namespace replay;
int main(int argc,char** argv) {
    if (argc!=2) return 2;
    PieceReader pieces;
    if (!pieces.Open(argv[1]).empty() || pieces.Torn()) return 2;
    size_t count=0,total=0;
    for (std::string hash; std::getline(std::cin,hash);) {
        auto key=Name::Parse(hash);
        if (!key) return 2;
        std::string err;
        auto gpu=pieces.Get(*key,err);
        if (!gpu || (gpu->size()!=16384 && gpu->size()!=94208)) return 2;
        std::vector<u8> bytes(gpu->size());
        if (!std::cin.read(reinterpret_cast<char*>(bytes.data()),bytes.size())) return 2;
        if (*gpu!=bytes) {
            std::cerr<<"different GPU readback at transfer "<<count<<"\n";
            return 1;
        }
        total+=bytes.size();
        ++count;
    }
    if (!std::cin.eof() || count!=48 || total!=12*(94208+3*16384)) return 2;
    std::cout<<"PASS "<<total<<" inline bytes across "<<count<<" transfers\n";
}
