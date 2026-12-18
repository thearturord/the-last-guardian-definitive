// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <atomic>
#include <cstdint>

namespace Core::LightingOwn {
// One publication per shadow atlas. Workers may finish after the next atlas
// starts. Never look up the latest global counters to attribute a dispatch.
struct Producers {
    std::uint64_t id{};
    std::atomic<std::uint64_t> camera{};
    std::atomic<unsigned> mask{};
    void Shadow(unsigned light) {
        if (light<2) mask.fetch_or(1u<<light);
    }
    void Geometry(std::uint64_t view) {
        if (camera) mask.fetch_or(8); // ambiguous camera
        camera=view;
        mask.fetch_or(4);
    }
    bool Ready(std::uint64_t view) const {
        return view && mask.load()==7 && view==camera;
    }
};

// Publishing and recording can race. Whichever wins, every job in the
// interval must make the same choice. The recording thread never waits.
class Decision {
    enum class State { Pending, Armed, Game, Native };
    std::atomic<State> state{State::Pending};
public:
    bool Seal(bool complete) {
        State expected=State::Pending;
        return state.compare_exchange_strong(expected,complete?State::Armed:State::Game);
    }
    bool Record(bool ready) {
        State s=state.load();
        while (s==State::Pending || s==State::Armed) {
            const auto choice=(s==State::Armed && ready)?State::Native:State::Game;
            if (state.compare_exchange_weak(s,choice)) return choice==State::Native;
        }
        return s==State::Native;
    }
};
}
