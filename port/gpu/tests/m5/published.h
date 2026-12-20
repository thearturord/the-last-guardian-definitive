// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdlib>
#include <cstdint>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

// The recorded-command arm exports readbacks per source interval. A missing
// file must never turn a published-scene test into a raw reference test.
namespace m5_test {
inline bool Active() { return std::getenv("TLG_M5_POST_MATCH")!=nullptr; }
inline std::vector<std::uint8_t> Read(std::uint64_t interval, const std::string& tag, std::size_t n) {
    auto root=std::getenv("TLG_M5_POST_MATCH");
    if(!root || !*root || !n)throw std::runtime_error("invalid published scene");
    const auto path=std::string(root)+"/"+tag+"-"+std::to_string(interval);
    std::ifstream in(path,std::ios::binary);
    std::vector<std::uint8_t> data(n);
    if(!in.read(reinterpret_cast<char*>(data.data()),n) || in.peek()!=EOF)
        throw std::runtime_error("missing or short matched reference "+path);
    return data;
}
inline std::string Mip(std::uint64_t program,unsigned level) {
    return "pyramid-"+std::to_string(program)+"-"+std::to_string(level);
}
}
