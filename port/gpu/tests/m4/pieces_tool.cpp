// SPDX-License-Identifier: GPL-2.0-or-later
// For ties.py: read a piece of a recording by name, or write raw files as pieces of a new piece file.
//   pieces_tool get PIECEFILE NAME OUT
//   pieces_tool put NEWFILE RAW...      (prints "RAW NAME" per input)
#include "scene_replay/pieces.h"
#include <fstream>
#include <iostream>
#include <iterator>
int main(int argc, char** argv) {
    const std::string cmd = argc > 1 ? argv[1] : "";
    if (cmd == "get" && argc == 5) {
        replay::PieceReader r;
        if (auto why = r.Open(argv[2]); !why.empty()) return std::cerr << why << "\n", 1;
        const auto n = replay::Name::Parse(argv[3]);
        std::string why;
        if (!n) return std::cerr << "bad name\n", 1;
        auto b = r.Get(*n, why);
        if (!b) return std::cerr << why << "\n", 1;
        std::ofstream(argv[4], std::ios::binary).write(reinterpret_cast<const char*>(b->data()), b->size());
        return 0;
    }
    if (cmd == "put" && argc >= 4) {
        replay::PieceWriter w;
        if (!w.Open(argv[2], 1)) return std::cerr << "cannot create " << argv[2] << "\n", 1;
        for (int i = 3; i < argc; ++i) {
            std::ifstream f(argv[i], std::ios::binary);
            std::vector<replay::u8> bytes((std::istreambuf_iterator<char>(f)), {});
            std::cout << argv[i] << " " << w.Put(std::move(bytes)).Text() << "\n";
        }
        return w.Close() ? 0 : 1;
    }
    return std::cerr << "usage\n", 2;
}
