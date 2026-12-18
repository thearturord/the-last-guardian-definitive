// SPDX-License-Identifier: GPL-2.0-or-later
// accesses: what a pass of a recorded frame touches, in memory's own terms, as a line of text: for chain.cpp. Declared: a native pass's own schedule (replay.cpp and gbuffer.cpp --uses). Looked up:
// what the built library asked the engine's tables for while it recorded that pass (live.cpp and gbuffer_live.cpp, ASKED=FILE). Nobody writes both.
#pragma once
#include <fstream>
#include <set>
#include <string>
#include <tuple>
#include <vector>
#include <nlohmann/json.hpp>
#include "render_core/graph.h"

namespace accesses {
using render::u32, render::u64;
struct Access {
    bool image{};
    u64 at{}, bytes{}; ///< a buffer's address and length; an image: the engine's view, 1
    render::Stage stage{};
    bool write{};
    auto operator<=>(const Access&) const = default;
};
struct Pass { u64 frame{}; std::string name; std::set<Access> all; };
inline void Write(std::ofstream& f, const Pass& p) {
    auto list = nlohmann::json::array();
    for (const Access& a : p.all) list.push_back({a.image, a.at, a.bytes, static_cast<u32>(a.stage), a.write});
    f << nlohmann::json{{"frame", p.frame}, {"pass", p.name}, {"all", std::move(list)}}.dump() << std::endl;
}
inline std::vector<Pass> Read(const std::string& file) {
    std::vector<Pass> all;
    std::ifstream f{file};
    for (std::string l; std::getline(f, l);) {
        const auto j = nlohmann::json::parse(l);
        Pass p{j["frame"], j["pass"], {}};
        for (const auto& a : j["all"]) p.all.insert({a[0], a[1], a[2], static_cast<render::Stage>(a[3].get<u32>()), a[4]});
        all.push_back(std::move(p));
    }
    return all;
}
} // namespace accesses
