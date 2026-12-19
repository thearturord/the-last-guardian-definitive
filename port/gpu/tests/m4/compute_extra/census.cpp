// SPDX-License-Identifier: GPL-2.0-or-later
// What a recording holds of each compute program: census DATASET...
// One line per (dataset, program): dispatches, how many are kept whole (runnable again), async ones, frames, and the distinct
// binding shapes (bytes of each buffer, w = written) with their group counts. JSON lines, for compute_extra/inventory.py.
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include "scene_replay/dataset.h"
int main(int argc, char** argv) {
    using dataset::json;
    for (int a = 1; a < argc; ++a) {
        dataset::Set set;
        if (const std::string why = set.Open(argv[a]); !why.empty()) { std::printf("{\"dataset\":\"%s\",\"error\":\"%s\"}\n", argv[a], why.c_str()); continue; }
        struct Row { unsigned n{}, whole{}, async{}; std::set<unsigned long long> frames; std::map<std::string, unsigned> shapes; };
        std::map<std::string, Row> rows;
        const auto add = [&](const dataset::Dispatch& d, bool whole) {
            Row& r = rows[d.program];
            ++r.n, r.whole += whole, r.async += d.async;
            std::string shape = "groups " + std::to_string(d.groups[0]) + "x" + std::to_string(d.groups[1]) + "x" + std::to_string(d.groups[2]) + " buffers";
            for (const auto& b : d.bindings) shape += " " + std::to_string(b.bytes) + (b.written ? "w" : "");
            if (whole && d.whole.contains("images")) {
                shape += " images";
                for (const json& x : d.whole["images"]) shape += " " + x["size"][0].dump() + "x" + x["size"][1].dump() + "f" + x["format"].dump() + (x["written"].get<bool>() ? "w" : "");
            }
            ++r.shapes[shape];
            if (whole && d.whole.contains("frame")) r.frames.insert(d.whole["frame"].get<unsigned long long>());
        };
        for (const auto& d : set.dispatches) add(d, false);
        for (const auto& d : set.whole) add(d, true);
        for (const auto& [p, r] : rows) {
            json j{{"dataset", argv[a]}, {"program", p}, {"dispatches", r.n}, {"whole", r.whole}, {"async", r.async}, {"whole_frames", r.frames.size()}, {"shapes", r.shapes}};
            std::printf("%s\n", j.dump().c_str());
        }
    }
}
