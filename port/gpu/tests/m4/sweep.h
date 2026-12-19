// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "scene_replay/dataset.h"
#include <stdexcept>

namespace m4_test {
// Sparse reads of aligned fields from recorded CPU sweeps. Consult newest
// runs first, preserving any earlier pages that a delta did not replace.
class SweepReader {
    using u64=replay::u64;
    const dataset::Set& set;
    std::vector<std::vector<replay::Run>> layers;
    std::map<replay::Name,std::vector<replay::u8>> cache;
public:
    explicit SweepReader(const dataset::Set& s):set(s) { add(set.about.at("base").at("runs")); }
    void add(const std::string& name) { layers.push_back(set.Runs(name)); }
    template<class T> T read(u64 address) {
        if(address%replay::PageBytes+sizeof(T)>replay::PageBytes)
            throw std::runtime_error("field spans two pages");
        for(auto layer=layers.rbegin();layer!=layers.rend();++layer) {
            auto it=std::upper_bound(layer->begin(),layer->end(),address,
                [](u64 a,const replay::Run& r){return a<r.address;});
            if(it==layer->begin())continue;
            --it;
            const auto offset=address-it->address;
            if(offset>=replay::RunBytes)continue;
            const auto size=set.pieces.Bytes(it->name);
            if(!size || *size%replay::PageBytes)throw std::runtime_error("invalid sweep run");
            if(offset>=*size)continue;
            auto& bytes=cache[it->name];
            if(bytes.empty())bytes=set.Bytes(it->name);
            T value;
            std::memcpy(&value,bytes.data()+offset,sizeof value);
            return value;
        }
        throw std::runtime_error("missing sweep page");
    }
};
} // namespace m4_test
