// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "dispatch.h"
#include <algorithm>
#include <functional>

namespace facing_members {
using dataset::Dispatch, dataset::u8, dataset::u32;
// Group append order varies across workgroups. Count, arguments,
// untouched suffix and the multiset of live indices must all be exact.
// This is a separate verdict. It cannot certify any consuming draw.
inline u32 Camera(const dataset::Set& set,const Dispatch& d) {
    const auto select=set.Bytes(d.bindings.at(0).piece);
    if(select.size()<12)throw std::runtime_error("short culling selector");
    u32 camera{};
    std::memcpy(&camera,select.data()+8,4);
    if(camera>8)throw std::runtime_error("unexpected culling camera");
    return camera;
}
// The same arguments, the same visible instances whatever their order, the same bytes behind them.
// `ascending`: and the second list holds them in the order of the input.
inline bool SameMembers(std::vector<u8> wantedArgs,std::vector<u8> wanted,const std::vector<u8>& args,std::vector<u8> actual,u32 camera,bool ascending=false) {
    if(args.size()<24*camera+24 || args!=wantedArgs)return false;
    u32 count{};
    std::memcpy(&count,args.data()+24*camera+4,4);
    if(actual.size()!=wanted.size() || count>wanted.size()/4)return false;
    auto order=[&](auto& bytes,bool check){
        std::vector<u32> ids(count);
        if(count)std::memcpy(ids.data(),bytes.data(),count*4);
        if(check && std::adjacent_find(ids.begin(),ids.end(),std::greater_equal<u32>{})!=ids.end())return false;
        std::sort(ids.begin(),ids.end());
        if(count)std::memcpy(bytes.data(),ids.data(),count*4);
        return true;
    };
    order(wanted,false);
    return order(actual,ascending) && wanted==actual;
}
inline bool Permuted(const dataset::Set& set,const Dispatch& d,const dataset::Again::Outcome& out) {
    if(d.bindings.size()<=8 || out.wrote.size()!=2 || !out.wrote.contains(7) || !out.wrote.contains(8) ||
       d.program!="00000000a3c4525b" || !out.refused.empty() || out.differ || !out.bytes_differ)return false;
    u32 count{};
    const auto args=set.Bytes(d.bindings.at(7).piece);
    if(args.size()<24*Camera(set,d)+24)return false;
    std::memcpy(&count,args.data()+24*Camera(set,d)+4,4);
    return count && SameMembers(args,set.Bytes(d.bindings.at(8).piece),out.wrote.at(7),out.wrote.at(8),Camera(set,d));
}
} // namespace facing_members
