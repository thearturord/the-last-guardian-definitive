// SPDX-License-Identifier: GPL-2.0-or-later
// dataset: a cave capture opened for any replay (native/scene_replay/recorder.h wrote it). It knows frames, memory, device resources and dispatches, and no pass.
#pragma once
#include <filesystem>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
#include "scene_replay/memory.h"

namespace dataset {
using json = nlohmann::json;
using namespace replay;
struct BufferCopy { u64 address{}, bytes{}; Name piece; bool on_device{}; u64 id{}, stamp{}, handle{}, offset{}; bool watchable{}; };
struct TextureCopy { u64 view{}; Name piece; u32 format{}, view_format{}; std::array<u32, 4> channels{}; u32 width{}, height{}, mips{}, layers{}; json parts; u64 id{}, stamp{}, handle{}; bool watchable{}, kept{}; };
struct Frame {
    json line;
    u64 dispatches_before{}; ///< the number of the last kept dispatch ahead of its copies in the stream
    std::map<std::pair<u64, u64>, BufferCopy> buffers; ///< address, bytes
    std::map<u64, TextureCopy> textures;               ///< engine view
    [[nodiscard]] u64 Number() const { return line["n"]; }
};
struct Dispatch {
    u64 order{};
    std::string program;
    std::array<u32, 3> groups{};
    bool async{};
    struct Binding { u64 address{}, bytes{}; bool written{}; Name piece; };
    std::vector<Binding> bindings;
    json whole; ///< all it takes to run it again (recorder.h TapWhole); null: only its buffers
};
class Set {
public:
    json about;
    std::vector<Frame> frames; ///< the whole ones, in order
    std::vector<Frame> passes; ///< further passes of those frames ("pass" in their line), in order
    std::vector<std::string> given_up;
    u64 twins{}; ///< textures found under the frame's other pass (Open)
    std::map<u64, std::string> memory; ///< every change of the whole memory, the given-up frames' too, by Order: each builds on those before
    std::vector<Dispatch> dispatches;
    std::vector<Dispatch> whole; ///< those with `whole`, apart: their orders count among the others'
    PieceReader pieces;
    /// Empty: open
    std::string Open(const std::string& folder) {
        std::ifstream a{folder + "/dataset.json"};
        if (!a) return folder + " has no dataset.json: the capture did not end";
        about = json::parse(a);
        if (about.value("version", 0) != 1 || about.contains("failed")) return "another version, or a capture that failed";
        if (std::string why = pieces.Open(folder + "/pieces"); !why.empty()) return why;
        if (pieces.Torn()) return "the piece file is cut off";
        std::ifstream f{folder + "/frames.jsonl"};
        for (std::string l; std::getline(f, l);) {
            json j = json::parse(l);
            if (j.contains("given_up")) {
                given_up.push_back(j["given_up"]);
                Note(j);
                continue;
            }
            Note(j);
            Frame x;
            for (const json& b : j["device"]["buffers"]) x.buffers[{b[0], b[1]}] = {b[0], b[1], Of(b[2]), b[3], b[4], b[5], b[6], b[7], b[8]};
            for (const json& t : j["device"]["textures"]) {
                TextureCopy c{.view = t["view"], .piece = Of(t["piece"]), .id = t["content"][0], .stamp = t["content"][1], .handle = t["content"][2], .watchable = t["content"][3], .kept = t.value("kept", false)};
                if (t.contains("format")) c.format = t["format"], c.view_format = t["view_format"], c.channels = t["channels"], c.width = t["size"][0], c.height = t["size"][1], c.mips = t["size"][2], c.layers = t["size"][3], c.parts = t["parts"];
                x.textures[c.view] = std::move(c);
            }
            x.dispatches_before = j["device"].value("dispatches_before", 0ull);
            j.erase("device");
            x.line = std::move(j);
            (x.line.contains("pass") ? passes : frames).push_back(std::move(x));
        }
        // A kept texture may have arrived through any pass in this frame.
        // Index original captures only. Never infer contents from a later frame.
        using Identity=std::array<u64,5>;
        std::map<Identity,const TextureCopy*> saved;
        const auto key=[](u64 n,const TextureCopy& t) {
            return Identity{n,t.view,t.id,t.stamp,t.handle};
        };
        for (const auto* list : {&frames,&passes}) for (const Frame& x : *list)
            for (const auto& [view,t] : x.textures) {
                if (!t.piece.valid() || !t.watchable || !t.id || !t.handle) continue;
                auto [it,first]=saved.emplace(key(x.Number(),t),&t);
                if (!first && it->second->piece!=t.piece) return "conflicting same-frame texture contents";
            }
        for (auto* list : {&frames,&passes}) for (Frame& x : *list)
            for (auto& [view,t] : x.textures) {
                if (t.piece.valid() || !t.kept || !t.watchable) continue;
                auto it=saved.find(key(x.Number(),t));
                if (it==saved.end()) continue;
                t=*it->second;
                t.kept=true;
                ++twins;
            }
        for (auto* list : {&frames, &passes}) std::sort(list->begin(), list->end(), [](const Frame& p, const Frame& q) { return p.Number() < q.Number(); });
        std::ifstream d{folder + "/dispatches.jsonl"};
        for (std::string l; std::getline(d, l);) {
            const json j = json::parse(l);
            Dispatch x{j["order"], j["program"], j["groups"], j["async"], {}};
            for (const json& b : j["bindings"]) x.bindings.push_back({b[0], b[1], b[2], Of(b[3])});
            if (j.contains("whole")) x.whole = j["whole"];
            (x.whole.is_null() ? dispatches : whole).push_back(std::move(x));
        }
        for (auto* list : {&dispatches, &whole}) std::sort(list->begin(), list->end(), [](const Dispatch& p, const Dispatch& q) { return p.order < q.order; });
        return {};
    }
    /// The place of a frame's look at the whole memory among all of them ("memory", "memory_batches", "memory_pass"; older captures: one a frame, by its number)
    static u64 Order(const json& line, const char* which = "memory") {
        return line[which].contains("order") ? line[which]["order"].get<u64>() : line["n"].get<u64>();
    }
    static Name Of(const std::string& text) { return Name::Parse(text).value_or(Name{}); }
    /// A missing or damaged piece ends the replay: nothing is made up for it
    [[nodiscard]] std::vector<u8> Bytes(const Name& n) const {
        std::string why;
        auto b = pieces.Get(n, why);
        if (!b) std::printf("FAIL dataset: %s\n", why.c_str()), std::exit(1);
        return std::move(*b);
    }
    [[nodiscard]] std::string Text(const Frame& f, const char* name) const {
        if (!f.line["texts"].contains(name)) return {};
        const auto b = Bytes(Of(f.line["texts"][name]));
        return {b.begin(), b.end()};
    }
    [[nodiscard]] std::vector<Run> Runs(const std::string& name) const {
        auto r = Unpack(Bytes(Of(name)));
        if (!r) std::puts("FAIL dataset: a list of runs is damaged"), std::exit(1);
        return std::move(*r);
    }
    [[nodiscard]] std::vector<Run> Moment(const Frame& f, const char* name) const {
        for (const json& m : f.line["moments"]) if (m["name"] == name) return Runs(m["runs"]);
        std::printf("FAIL dataset: frame %llu has no moment %s\n", static_cast<unsigned long long>(f.Number()), name), std::exit(1);
    }

private:
    void Note(const json& line) {
        for (const char* which : {"memory", "memory_batches", "memory_pass"}) if (line.contains(which)) memory[Order(line, which)] = line[which]["runs"];
    }
};
} // namespace dataset
