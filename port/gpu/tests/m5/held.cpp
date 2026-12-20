// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the real preflight on an ordinary trace. Use Work, Hold and
// earlier non-graphics grants only. Read Release solely to score the result.
// These captures do not encode query nesting or guest label addresses.
// Replay label edges separately with receipts.py and nested scopes in frame_seal.cpp.
#include "render_core/frame_seal.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <unordered_map>
#include <vector>

struct Event {
    std::uint64_t time,a,b,c;
    std::uint32_t id;
    std::uint8_t kind,thread;
    std::uint16_t pad;
};
static_assert(sizeof(Event)==40);
struct Job {
    unsigned queue{},mark{},tag{};
    bool authorized{};
};
int main() {
    using Seal=render::FrameSeal;
    std::unordered_map<unsigned,Job> jobs;
    std::vector<Event> events;
    Event e{};
    while (std::fread(&e,sizeof(e),1,stdin)==1) {
        if (e.kind==1 && e.id) jobs[e.id]={unsigned(e.a>>8&255),unsigned(e.a>>16&255)};
        if (e.kind==24 && e.id) jobs.at(e.id).tag=e.a;
        if (e.kind==4 || e.kind==5 || e.kind==12 || e.kind==28 || e.kind==65) events.push_back(e);
    }
    unsigned good=0,checked=0,controls=0;
    bool started=false,scoring=false;
    std::vector<unsigned> pending,expected,actual;
    for (auto v:events) {
        const auto i=v.id;
        if (v.kind==4 && jobs.contains(i)) pending.push_back(i);
        if (v.kind==28 && v.a && jobs.contains(i)) jobs.at(i).authorized=true;
        if (v.kind==5 && jobs.contains(i)) {
            if (scoring) actual.push_back(i);
            else std::erase(pending,i);
        }
        if (v.kind==65 && v.b==0) return 7; // independent legacy capture required
        if (v.kind!=12 || v.a>64) continue;
        if (scoring) {
            if (expected!=actual) return 2;
            ++good;
            checked+=expected.size();
            expected.clear();
            actual.clear();
            scoring=false;
        }
        if (v.a) {
            // Ordinary queue may have consumed previously granted marks.
            // Reconstruct marker edges in receipts.py, never invent a label.
            continue;
        }
        if (started) {
            Seal clean,mutated;
            bool lost=false;
            for (auto id:pending) {
                const auto j=jobs.at(id);
                if (j.mark) continue;
                expected.push_back(id);
                if (!clean.Add(j.queue,0,0,j.authorized,j.tag,0,false)) return 3;
                const bool strip=!lost && j.queue;
                lost|=strip;
                mutated.Add(j.queue,0,0,j.authorized && !strip,j.tag,0,false);
            }
            if (clean.Finish()!=Seal::Stop::Ready) return 4;
            if (lost) {
                if (mutated.Finish()!=Seal::Stop::Engine) return 5;
                ++controls;
            }
            scoring=true;
        }
        pending.clear();
        started=true;
    }
    std::printf("ordinary trace, no graphics grants supplied: %u matching cuts, %u ordered jobs, %u missing compute grants refused\n",
                good,checked,controls);
    return good>=35 && controls>=35 ? 0 : 6;
}
