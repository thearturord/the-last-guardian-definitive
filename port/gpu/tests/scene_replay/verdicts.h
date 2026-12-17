// SPDX-License-Identifier: GPL-2.0-or-later
// verdicts: what the offline replay (replay.cpp) has shown about each recorded frame's picture, for another test of the same frames to be held against. Written anew by every run of the gate,
// never kept: an explanation counts only as long as it can be made again.
#pragma once
#include <fstream>
#include <map>
#include <span>
#include <sstream>
#include <string>
#include "common/types.h"

namespace verdicts {
enum class Kind : u8 { Equal, Mix, Unexplained }; ///< the game's bit for bit; exactly the game's once what it leaves to chance is taken from it (later draws with the next material version; the G-buffer: bodies at one distance too); neither
struct One { Kind kind{Kind::Unexplained}; u64 ours{}, game{}, differing{}; }; ///< the two pictures' content, and how many texels differ as they are
constexpr u64 Start = 0xcbf29ce484222325ull; // (FNV-1a over the bytes; a picture of several targets goes on from one to the next)
inline u64 Print(std::span<const u8> bytes, u64 h) {
    for (const u8 b : bytes) h = (h ^ b) * 0x100000001b3ull;
    return h;
}
inline u64 Print(std::span<const float> picture) { return Print({reinterpret_cast<const u8*>(picture.data()), picture.size_bytes()}, Start); }
inline std::string Line(u64 frame, const One& v) {
    std::ostringstream o;
    o << frame << ' ' << (v.kind == Kind::Equal ? "equal" : v.kind == Kind::Mix ? "mix" : "unexplained") << ' ' << v.ours << ' ' << v.game << ' ' << v.differing;
    return o.str();
}
inline std::map<u64, One> Read(const std::string& file) {
    std::map<u64, One> all;
    std::ifstream f{file};
    for (std::string l, kind; std::getline(f, l);) {
        std::istringstream i{l};
        u64 frame = 0;
        One v;
        if (i >> frame >> kind >> v.ours >> v.game >> v.differing) v.kind = kind == "equal" ? Kind::Equal : kind == "mix" ? Kind::Mix : Kind::Unexplained, all[frame] = v;
    }
    return all;
}
/// Empty: this picture is right. `known`: the replay's word on this very frame (none: there is none). Nothing is allowed for by its size
inline std::string Wrong(u64 differing, u64 ours, u64 game, const One* known) {
    if (differing == 0) return {};
    const std::string n = std::to_string(differing) + " texels are not the game's, ";
    if (known == nullptr) return n + "and the replay says nothing about this frame";
    if (known->game != game) return n + "and the replay was held against another picture of the game's";
    if (known->kind == Kind::Equal) return n + "where the replay's are all";
    if (known->kind != Kind::Mix) return n + "and the replay cannot explain its own either";
    if (known->ours != ours) return n + "and they are not those the replay explains";
    return {};
}
} // namespace verdicts
