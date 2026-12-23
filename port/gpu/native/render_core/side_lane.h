// SPDX-License-Identifier: GPL-2.0-or-later
// side_lane: a small unit of work that runs on a second queue beside the frame, and waits only for the work in front of it that it really depends on.
// To know that, the memory the lane's units touch is watched: every unit of the frame notes what it does to watched memory, and nothing else (a handful of notes a
// frame, not all of its uses). What cannot be vouched for is a dependency: memory the lane touches for the first time, a unit that did not note, a unit not known here.
//   Watch    the watched memory. Two buffers can be windows over the same memory: what is compared is the place in the memory, never the buffer
//   Touches  what one unit does to watched memory
//   SideLane the order: what a lane unit waits for, and which unit of the frame has to wait for the lane
//   LaneGate whether the lane is used at all: that the second queue exists opens nothing
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace render {
struct Touch {
    std::uint32_t place{}; ///< Watch's number
    bool write{};
    std::uint64_t begin{}, end{};
};
struct Touches {
    std::vector<Touch> list;
    std::uint32_t known{};  ///< the places watched when the unit's recording began: it noted these, and may have missed every later one
    bool open{};            ///< it recorded something
    bool unknown{};         ///< it did something it did not declare
    bool sealed{};          ///< in Seal's order
    void Open(std::uint32_t watched) {
        if (!open) open = true, known = watched;
    }
    /// Sorted, touching ranges of one kind merged
    void Seal() {
        std::sort(list.begin(), list.end(), [](const Touch& a, const Touch& b) {
            return a.place != b.place ? a.place < b.place : a.write != b.write ? b.write : a.begin < b.begin;
        });
        std::size_t out = 0;
        for (const Touch& t : list) {
            if (out != 0 && list[out - 1].place == t.place && list[out - 1].write == t.write && t.begin <= list[out - 1].end) {
                list[out - 1].end = std::max(list[out - 1].end, t.end);
            } else {
                list[out++] = t;
            }
        }
        list.resize(out);
        sealed = true;
    }
};
/// The frame's unit `frame` and the lane's unit `lane` need an order between them
[[nodiscard]] inline bool Depends(const Touches& frame, const Touches& lane) {
    if (frame.unknown || lane.unknown) return true;
    if (!frame.open) return false; // (no work at all)
    if (frame.sealed && lane.sealed) { // (both in order: place by place)
        auto l = lane.list.begin();
        auto f = frame.list.begin();
        while (l != lane.list.end()) {
            if (l->place >= frame.known) return true;
            while (f != frame.list.end() && f->place < l->place) ++f;
            if (f == frame.list.end()) return lane.list.back().place >= frame.known;
            const auto place = l->place;
            auto f_end = f;
            while (f_end != frame.list.end() && f_end->place == place) ++f_end;
            for (; l != lane.list.end() && l->place == place; ++l) {
                for (auto x = f; x != f_end; ++x) {
                    if ((x->write || l->write) && x->begin < l->end && l->begin < x->end) return true;
                }
            }
            f = f_end;
        }
        return false;
    }
    for (const Touch& l : lane.list) {
        if (l.place >= frame.known) return true;
        for (const Touch& f : frame.list) {
            if (f.place == l.place && (f.write || l.write) && f.begin < l.end && l.begin < f.end) return true;
        }
    }
    return false;
}

/// Why Depends said yes: for a report only
struct Clash {
    enum class Kind : std::uint8_t { None, Undeclared, NewPlace, FrameWrites, LaneWrites, BothWrite };
    Kind kind{};
    Touch frame{}, lane{};
};
[[nodiscard]] inline Clash Explain(const Touches& frame, const Touches& lane) {
    if (frame.unknown || lane.unknown) return {Clash::Kind::Undeclared, {}, {}};
    if (!frame.open) return {};
    for (const Touch& l : lane.list) {
        if (l.place >= frame.known) return {Clash::Kind::NewPlace, {}, l};
        for (const Touch& f : frame.list) {
            if (f.place == l.place && (f.write || l.write) && f.begin < l.end && l.begin < f.end)
                return {f.write && l.write ? Clash::Kind::BothWrite : f.write ? Clash::Kind::FrameWrites : Clash::Kind::LaneWrites, f, l};
        }
    }
    return {};
}

/// Readers (every recording thread) take no lock. Places are never given back: a buffer made later at a watched handle is compared as if it were the old one (a
/// wait too many, never one too few)
class Watch {
public:
    static constexpr std::uint32_t Slots = 16384, MostPlaces = Slots / 4, MostWindows = Slots / 4, None = ~0u;
    /// `buffer` shows `bytes` bytes of the memory `memory` from `base` on. Said before its first use
    void Window(std::uint64_t buffer, std::uint64_t memory, std::uint64_t base, std::uint64_t bytes) {
        std::scoped_lock lock{mutex_};
        if (buffer == 0) return;
        std::uint32_t s = Home(buffer);
        while (windows_[s].buffer.load(std::memory_order_relaxed) != 0 && windows_[s].buffer.load(std::memory_order_relaxed) != buffer) s = (s + 1) % Slots;
        if (windows_[s].buffer.load(std::memory_order_relaxed) == 0 && ++windows_used_ > MostWindows) {
            full_.store(true, std::memory_order_release); // (nothing is known from here on)
            return;
        }
        windows_[s].memory = memory, windows_[s].base = base, windows_[s].bytes = bytes;
        windows_[s].buffer.store(buffer, std::memory_order_release);
        any_window_.store(true, std::memory_order_release);
    }
    /// f(buffer, memory, base, bytes) for each
    template <class F>
    void Windows(F&& f) {
        std::scoped_lock lock{mutex_};
        for (const auto& w : windows_) {
            if (const std::uint64_t b = w.buffer.load(std::memory_order_relaxed); b != 0) f(b, w.memory, w.base, w.bytes);
        }
    }
    [[nodiscard]] std::uint32_t Places() const { return places_.load(std::memory_order_acquire); }
    [[nodiscard]] bool Full() const { return full_.load(std::memory_order_acquire); }
    /// A unit of the frame does this to `buffer` (`end` ~0: all of it)
    void Note(Touches& to, std::uint64_t buffer, std::uint64_t begin, std::uint64_t end, bool write) const {
        if (Full()) {
            to.unknown = true;
            return;
        }
        const std::uint64_t key = Resolve(buffer, begin, end);
        if (const std::uint32_t place = Find(key); place != None) Add(to, {place, write, begin, end});
    }
    /// A unit of the lane does it: the memory is watched from now on
    void NoteLane(Touches& to, std::uint64_t buffer, std::uint64_t begin, std::uint64_t end, bool write) {
        const std::uint64_t key = Resolve(buffer, begin, end);
        std::uint32_t place = Full() ? None : Find(key);
        if (place == None && !Full()) place = Insert(key);
        if (place == None) {
            to.unknown = true;
            return;
        }
        Add(to, {place, write, begin, end});
    }

private:
    struct WindowSlot {
        std::atomic<std::uint64_t> buffer{};
        std::uint64_t memory{}, base{}, bytes{}; ///< (written before `buffer`)
    };
    struct PlaceSlot {
        std::atomic<std::uint64_t> key{};
        std::uint32_t place{}; ///< (written before `key`)
    };
    static std::uint32_t Home(std::uint64_t key) { return static_cast<std::uint32_t>((key * 0x9E3779B97F4A7C15ull) >> 50) % Slots; }
    static void Add(Touches& to, const Touch& t) {
        to.sealed = false;
        if (!to.list.empty()) { // (the same range again and again is the usual case)
            Touch& last = to.list.back();
            if (last.place == t.place && last.write == t.write && t.begin <= last.end && last.begin <= t.end) {
                last.begin = std::min(last.begin, t.begin), last.end = std::max(last.end, t.end);
                return;
            }
        }
        to.list.push_back(t);
    }
    std::uint64_t Resolve(std::uint64_t buffer, std::uint64_t& begin, std::uint64_t& end) const {
        if (!any_window_.load(std::memory_order_acquire)) return buffer;
        for (std::uint32_t s = Home(buffer);; s = (s + 1) % Slots) {
            const std::uint64_t b = windows_[s].buffer.load(std::memory_order_acquire);
            if (b == 0) return buffer;
            if (b == buffer) {
                const WindowSlot& w = windows_[s];
                end = w.base + std::min(end, w.bytes), begin = w.base + begin;
                return w.memory | 1; // (no handle and no address of ours is odd)
            }
        }
    }
    std::uint32_t Find(std::uint64_t key) const {
        for (std::uint32_t s = Home(key);; s = (s + 1) % Slots) {
            const std::uint64_t k = slots_[s].key.load(std::memory_order_acquire);
            if (k == 0) return None;
            if (k == key) return slots_[s].place;
        }
    }
    std::uint32_t Insert(std::uint64_t key) {
        std::scoped_lock lock{mutex_};
        std::uint32_t s = Home(key);
        for (; slots_[s].key.load(std::memory_order_relaxed) != 0; s = (s + 1) % Slots) {
            if (slots_[s].key.load(std::memory_order_relaxed) == key) return slots_[s].place;
        }
        const std::uint32_t place = places_.load(std::memory_order_relaxed);
        if (place == MostPlaces) {
            full_.store(true, std::memory_order_release);
            return None;
        }
        slots_[s].place = place;
        slots_[s].key.store(key, std::memory_order_release);
        places_.store(place + 1, std::memory_order_release); // (after the key: who sees this number finds the place)
        return place;
    }
    std::mutex mutex_;
    std::array<WindowSlot, Slots> windows_{};
    std::array<PlaceSlot, Slots> slots_{};
    std::atomic<std::uint32_t> places_{};
    std::atomic<bool> any_window_{}, full_{};
    std::uint32_t windows_used_{};
};

/// Closed from the start. Opened only by a self-test that ran on this device in this run and was right, and then only while it is wanted. A fault closes it for good
class LaneGate {
public:
    enum class State : std::uint8_t { Untested, Testing, Passed, Failed };
    /// The one self-test of the run begins. False: there was one, or a fault
    [[nodiscard]] bool Begin() {
        State from = State::Untested;
        return state_.compare_exchange_strong(from, State::Testing, std::memory_order_acq_rel);
    }
    /// `ran`: it really put units on the lane (a test that was skipped proves nothing); `right`: and they did what they should
    void End(bool ran, bool right) {
        State from = State::Testing; // (a fault meanwhile stands)
        state_.compare_exchange_strong(from, ran && right ? State::Passed : State::Failed, std::memory_order_acq_rel);
    }
    void Fault() { state_.store(State::Failed, std::memory_order_release); }
    [[nodiscard]] State Now() const { return state_.load(std::memory_order_acquire); }
    /// A unit may go to the lane: the self-test's own while it runs, the program's after it passed
    [[nodiscard]] bool Takes(bool of_the_test, bool wanted) const {
        const State s = Now();
        return of_the_test ? s == State::Testing : s == State::Passed && wanted;
    }
    // Only the dedicated query path uses the physical-range watch and ordered
    // graphics ticket. Never infer safety from the absence of a busy queue.
    [[nodiscard]] bool AllowsSeal(bool dedicated, bool started, bool failed, bool generic) const {
        return dedicated && started && !failed && !generic && Now()==State::Passed;
    }
    /// The frame's units have to note what they touch
    [[nodiscard]] bool Notes(bool wanted) const { return Takes(true, wanted) || Takes(false, wanted); }

private:
    std::atomic<State> state_{State::Untested};
};

/// Used by the one thread that hands units to the device, in their order. Units carry rising numbers
class SideLane {
public:
    enum class Why : std::uint8_t { Nothing, Conflict, Unseen }; ///< what a lane unit waits for: nothing that still runs; work it depends on; work nobody described here
    struct Wait {
        std::uint64_t unit{}; ///< the newest unit to wait for (0: none was ever handed on)
        Why why{};
    };
    /// Unit `unit` of the frame goes to the device
    void Frame(std::uint64_t unit, Touches touches) { frame_.emplace_back(unit, std::move(touches)); }
    /// The lane's unit takes number `unit`; the device has finished the frame's units up to `done`. What finished is waited for too: that costs nothing and makes its
    /// writes visible to the other queue
    [[nodiscard]] Wait Before(const Touches& lane, std::uint64_t unit, std::uint64_t done) {
        while (!frame_.empty() && frame_.front().first <= done) frame_.pop_front();
        std::uint64_t expect = unit - 1;
        for (auto it = frame_.rbegin(); it != frame_.rend() && expect > done; ++it) {
            if (it->first > expect) continue;
            if (it->first != expect) return {expect, Why::Unseen};
            if (Depends(it->second, lane)) return {expect, Why::Conflict};
            --expect;
        }
        return expect > done ? Wait{expect, Why::Unseen} : Wait{std::min(done, unit - 1), Why::Nothing};
    }
    /// The lane's unit went out; it is finished at `ticket` of the lane's own count. Its number is an empty unit of the frame
    void Sent(std::uint64_t unit, std::uint64_t ticket, const Touches& touches) {
        frame_.emplace_back(unit, Touches{});
        out_.list.insert(out_.list.end(), touches.list.begin(), touches.list.end());
        out_.unknown |= touches.unknown, out_.open = true;
        out_.Seal();
        ticket_ = ticket;
    }
    [[nodiscard]] bool Out() const { return ticket_ != 0; }
    /// The lane's ticket a unit of a third queue has to wait for, 0 none (it is not the frame: nothing starts over)
    [[nodiscard]] std::uint64_t Newest(const Touches& other, std::uint64_t lane_done) const {
        return ticket_ != 0 && (ticket_ <= lane_done || Depends(other, out_)) ? ticket_ : 0;
    }
    /// (report) what unit `unit` of the frame and the lane's unit collide at
    [[nodiscard]] Clash At(std::uint64_t unit, const Touches& lane) const {
        for (const auto& [u, touches] : frame_) if (u == unit) return Explain(touches, lane);
        return {};
    }
    /// A unit of the frame is about to go out (null: nobody described it). The ticket it has to wait for, 0 none. The lane is finished up to `lane_done`: then the
    /// wait costs nothing, and the lane starts over
    [[nodiscard]] std::uint64_t Join(const Touches* frame, std::uint64_t lane_done) {
        if (ticket_ == 0 || (ticket_ > lane_done && frame != nullptr && !Depends(*frame, out_))) return 0;
        out_ = {};
        return std::exchange(ticket_, 0);
    }

private:
    std::deque<std::pair<std::uint64_t, Touches>> frame_; ///< the frame's units the device may still run
    Touches out_;                                         ///< the lane's units since the last wait of the frame for them
    std::uint64_t ticket_{};
};

/// The units of another queue, each known by itself: a unit of the frame waits for the newest one it really depends on, and what came after that goes on beside it.
/// Used by the one thread that hands units to the device
class SideUnits {
public:
    void Sent(std::uint64_t ticket, std::shared_ptr<const Touches> touches) { units_.emplace_back(ticket, std::move(touches)); }
    /// The newest ticket somebody who does `with` has to wait for (null: nobody knows what it does; the queue is finished up to `done`), 0: none. What finished is named too:
    /// waiting for it costs nothing and makes its writes visible
    [[nodiscard]] std::uint64_t Newest(const Touches* with, std::uint64_t done) {
        while (!units_.empty() && units_.front().first <= done) finished_ = units_.front().first, units_.pop_front();
        for (auto it = units_.rbegin(); it != units_.rend(); ++it) {
            if (with == nullptr || !it->second || Depends(*with, *it->second)) return it->first;
        }
        return finished_;
    }
    /// The same for a unit of the frame, whose queue waits in order: what one waited for, those behind it waited for too. `real`: it had not finished
    [[nodiscard]] std::uint64_t Join(const Touches* frame, std::uint64_t done, bool& real) {
        const std::uint64_t t = Newest(frame, done);
        real = t > done;
        if (t <= joined_) return 0;
        joined_ = t;
        return t;
    }

private:
    std::deque<std::pair<std::uint64_t, std::shared_ptr<const Touches>>> units_; ///< those that may still run
    std::uint64_t finished_{}, joined_{};
};
} // namespace render
