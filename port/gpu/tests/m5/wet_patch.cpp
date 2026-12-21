// SPDX-License-Identifier: GPL-2.0-or-later
#include "native/wetness/group_guard.h"
#include <fstream>
#include <cstdio>
int main(int argc,char** argv){
 for(int i=1;i<argc;++i){
  std::ifstream in(argv[i],std::ios::binary|std::ios::ate); if(!in || in.tellg()>65536) return 1;
  std::vector<unsigned> original(in.tellg()/4); in.seekg(0);
  in.read((char*)original.data(),original.size()*4); if(!in||original.empty()) return 2;
  for(bool deferred : {false,true}){
   auto code=original;code.back()^=1;
   if(Core::WetRule::GuardLoop(code,deferred)) return 3;
   code=original;
   if(!Core::WetRule::GuardLoop(code,deferred)||Core::WetRule::GuardLoop(code,deferred))return 4;
   if(!std::ofstream(std::string(argv[i])+(deferred?".deferred":".new"),std::ios::binary).write((char*)code.data(),code.size()*4))return 5;
  }
 }
 return 0;
}
