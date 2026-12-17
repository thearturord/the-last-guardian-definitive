// SPDX-License-Identifier: GPL-2.0-or-later
// release: a frame's work is held back until its producer allows it to reach the device. It then becomes free all at once, and the device has nothing to do until the
// first part of it is recorded. Two answers, both without a change of order or content, and both without anything on the device before it is allowed:
//   RecordAhead  which work is recorded while it is still held: the head, that is everything up to the first native pass (what that pass waits for), and the native
//                passes, whose inputs are their own. The rest is recorded at the release, while the device is busy with the head
//   InTurn       what has to happen right behind a unit on the device's queue, without a thread that waits for the unit: who puts the unit there does it
//   ReleaseCuts  where to end a unit early among work that was not recorded ahead: the first is short, each next one twice as long, until the usual length is reached
#pragma once
#include <cstdint>
#include <deque>
#include <mutex>
#include <utility>

namespace render {
class RecordAhead {
public:
    enum class Place : std::uint8_t { Later, Head, Alone }; ///< at the release; ahead, with its neighbours; ahead, in a unit of its own
    static constexpr std::uint32_t MostUnits = 4;           ///< of the head. A unit also ends where something else is held in between: a long head would be many small ones
    /// The producer allowed what is held: the next frame's head begins
    void Released() { head_ = true, units_ = 0; }
    /// Work that is about to be held. `level`: 0 off, 1 the head, 2 the native passes too
    [[nodiscard]] Place Of(std::uint32_t level, bool native) {
        if (native) head_ = false;
        return level == 0 ? Place::Later : native ? (level >= 2 ? Place::Alone : Place::Later) : head_ ? Place::Head : Place::Later;
    }
    /// A unit of the head would have to be opened. False: the head ends here
    [[nodiscard]] bool MayOpen() {
        if (units_ == MostUnits) head_ = false;
        if (head_) ++units_;
        return head_;
    }

private:
    bool head_{}; ///< (nothing before the first release: a frame is recorded ahead whole or not at all)
    std::uint32_t units_{};
};
template <class Step>
class InTurn {
public:
    /// `step` belongs behind unit `unit`. True: the unit is through already, the caller does the step now. Units and steps are numbered in the same rising order
    [[nodiscard]] bool Behind(std::uint64_t unit, Step& step) {
        std::scoped_lock lock{mutex_};
        if (unit <= through_ && waiting_.empty()) return true;
        waiting_.emplace_back(unit, std::move(step));
        return false;
    }
    /// The units up to `unit` are on the queue and nothing behind them is yet: does the steps that belong here, in order. One caller at a time (the units take turns)
    template <class Do>
    void Through(std::uint64_t unit, Do&& run) {
        for (;;) {
            Step step;
            {
                std::scoped_lock lock{mutex_};
                if (waiting_.empty() || waiting_.front().first > unit) {
                    through_ = unit > through_ ? unit : through_;
                    return;
                }
                step = std::move(waiting_.front().second);
                waiting_.pop_front();
            }
            run(step);
        }
    }

private:
    std::mutex mutex_;
    std::deque<std::pair<std::uint64_t, Step>> waiting_;
    std::uint64_t through_{};
};
class ReleaseCuts {
public:
    /// Work was released: `first` the weight of the first unit (0: no early cut), `usual` the weight at which the caller ends a unit anyway
    void Released(std::uint32_t first, std::uint32_t usual) { next_ = first < usual ? first : 0, usual_ = usual; }
    /// All of it has been handed on: what comes now was not waited for
    void Through() { next_ = 0; }
    /// The open unit weighs `open` and could end here. True: end it
    [[nodiscard]] bool Cut(std::uint32_t open) {
        if (next_ == 0 || open < next_) return false;
        next_ = next_ < usual_ - next_ ? next_ * 2 : 0; // (twice as long would be the usual length or more: the caller's own rule is enough)
        return true;
    }

private:
    std::uint32_t next_{}, usual_{};
};
} // namespace render
