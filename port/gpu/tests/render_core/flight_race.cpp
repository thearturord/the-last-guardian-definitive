// SPDX-License-Identifier: GPL-2.0-or-later
// The same three sides on threads of their own, with plain memory between them: a frame's submitter, a writer, and a device that reads. Nothing but Flights keeps the writer and the device
// apart, so clang's ThreadSanitizer sees every gap in it as a data race: it is the judge here, and it knows nothing of plans. flight_race [late]: reserve only behind the submission, which has
// to be caught (by the judge, or by the words read)
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <string>
#include <thread>
#include "render_core/flights.h"
using namespace render;
int main(int argc, char** argv) {
    const bool late = argc > 1 && std::string{argv[1]} == "late";
    constexpr u32 Words = 256, Pool = 6, Frames = 4000;
    static u64 memory[Pool][Words]; // plain on purpose
    const Key k{1, 1, 1, Kind::Resource};
    const std::vector<PassDecl> passes{{"reads it", {{k, Stage::Compute, false, {}}}}};
    Flights flights;
    std::mutex m; // the published facts, and the queue
    std::condition_variable more;
    u64 content = 1, storage = 1;
    u32 in = 0;
    struct Job { u64 value{}, expects{}; u32 in{}; };
    std::deque<Job> queue;
    bool over = false;
    std::atomic<u64> wrong{0}, sent{0}, refused{0}, in_place{0}, renamed{0}, held_back{0};
    for (u64& w : memory[0]) w = 1;
    const auto facts = [&](u64& expects, u32& where) {
        const std::scoped_lock l{m};
        ResourceTable t{{1, 1, 1}};
        t.Set({.resource = k, .content = content, .storage = storage, .lease = std::make_shared<Backing>(Backing{in + 1, 0, sizeof memory[0], storage}), .provenance = Provenance::EngineImport});
        expects = content, where = in;
        return t;
    };
    std::thread device{[&] {
        for (;;) {
            Job j;
            { std::unique_lock l{m}; more.wait(l, [&] { return over || !queue.empty(); }); if (queue.empty()) return; j = queue.front(), queue.pop_front(); }
            bool good = true;
            for (const u64 w : memory[j.in]) good &= w == j.expects;
            wrong += !good;
            flights.Reached(Lane::Graphics, j.value);
        }
    }};
    std::thread writer{[&] {
        u64 next = 2;
        for (;;) {
            u32 where;
            { const std::scoped_lock l{m}; if (over) return; where = in; }
            if (auto claim = flights.Claim(where + 1, 0, sizeof memory[0])) { // in place
                for (u64& w : memory[where]) w = next;
                { const std::scoped_lock l{m}; content = next; }
                ++in_place;
            } else for (u32 i = 1; i < Pool; ++i) { // other storage, once nobody is left who was promised what stands in it
                const u32 to = (where + i) % Pool;
                auto other = flights.Claim(to + 1, 0, sizeof memory[0], Flights::For::Giving);
                if (!other) { ++held_back; continue; }
                for (u64& w : memory[to]) w = next;
                { const std::scoped_lock l{m}; content = next, ++storage, in = to; }
                ++renamed;
                break;
            }
            ++next, std::this_thread::sleep_for(std::chrono::microseconds{60}); // (as busy as both outcomes need: frames that go out and frames that are refused)
        }
    }};
    u64 value = 0;
    for (u32 i = 0; i < Frames; ++i) {
        Job j;
        const u64 mark = flights.Mark();
        const auto t = facts(j.expects, j.in);
        const auto id = flights.Hold(passes, t, mark);
        u64 no;
        u32 nowhere;
        const auto submit = [&] { j.value = ++value; { const std::scoped_lock l{m}; queue.push_back(j); } more.notify_one(); ++sent; };
        if (late) {
            if (flights.Stale(id, facts(no, nowhere))) { flights.Cancel(id), ++refused; continue; }
            submit();
            auto going = flights.Reserve(id, facts(no, nowhere));
            if (auto* g = std::get_if<Flights::Going>(&going)) g->Submitted(Lane::Graphics, j.value);
            else flights.Cancel(id);
        } else {
            auto going = flights.Reserve(id, facts(no, nowhere));
            if (auto* g = std::get_if<Flights::Going>(&going)) submit(), g->Submitted(Lane::Graphics, j.value);
            else flights.Cancel(id), ++refused;
        }
        if (i % 8 == 0) std::this_thread::yield();
    }
    { const std::scoped_lock l{m}; over = true; }
    more.notify_all(), writer.join(), device.join();
    const bool good = wrong == 0 && sent > Frames / 10 && in_place > 0 && renamed > 0 && flights.Open() == 0;
    std::printf("%s three threads: %llu frames sent, %llu refused, %llu written in place, %llu into other storage, %llu times held back, %llu read what was not planned\n", good ? "PASS" : "FAIL",
                static_cast<unsigned long long>(sent), static_cast<unsigned long long>(refused), static_cast<unsigned long long>(in_place), static_cast<unsigned long long>(renamed), static_cast<unsigned long long>(held_back), static_cast<unsigned long long>(wrong));
    return good ? 0 : 1;
}
