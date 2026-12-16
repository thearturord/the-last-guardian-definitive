// SPDX-License-Identifier: GPL-2.0-or-later
// record: a pass recorded in spans, in any order and on any thread, joined in pass order and handed over once, or not at all. The schedule and the command
// type are the pass's own. A recorder sees only its schedule: the store, the frame and the resource table are out of reach.
#pragma once
#include <mutex>
#include <optional>
#include <utility>
#include <vector>
#include "render_core/core.h"

namespace render {
/// Where a whole unit goes, once. False: the sink took nothing (it must not keep a part).
template <class Command>
class Sink {
public:
    virtual ~Sink() = default;
    virtual bool Submit(std::vector<Command>&& unit) = 0;
};
/// One span's private commands. Each span binds all its state: it depends on no other span having run.
template <class Schedule, class Command>
struct SpanChunk {
    Schedule of;
    u32 span{};
    std::vector<Command> commands;
};
/// State is sent only when it differs from what this span sent last
template <class T>
[[nodiscard]] bool Changes(std::optional<T>& last, const T& now) {
    if (last == now) return false;
    last = now;
    return true;
}
/// Spans in, one commit or nothing. Keeps the schedule (and the storage it holds) until Completed(). Thread safe. `Schedule`: a shared pointer.
template <class Schedule, class Command>
class SpanUnit {
public:
    using Chunk = SpanChunk<Schedule, Command>;
    SpanUnit(Schedule s, std::size_t spans) : schedule_(std::move(s)), chunks_(spans) {}
    std::optional<Refusal> Deliver(Chunk c) {
        const std::scoped_lock lock{m_};
        if (state_ == State::Cancelled) return Refusal{Code::Cancelled, {}, "late span of a cancelled unit"};
        if (state_ != State::Open) return Refusal{Code::AlreadyCommitted, {}, {}};
        if (c.of != schedule_ || c.span >= chunks_.size()) return Refusal{Code::Stale, {}, "span of another schedule"};
        if (chunks_[c.span]) return Refusal{Code::AlreadyCommitted, {}, "span delivered twice"};
        const u32 at = c.span;
        chunks_[at] = std::move(c);
        return std::nullopt;
    }
    void Cancel() {
        const std::scoped_lock lock{m_};
        if (state_ != State::Open) return; // (a committed unit is the GPU's: it completes)
        state_ = State::Cancelled;
        chunks_.clear(), schedule_.reset();
    }
    /// The GPU finished the unit (or it was never submitted): the storage it held may go
    void Completed() {
        const std::scoped_lock lock{m_};
        if (state_ == State::Committed) schedule_.reset();
    }

protected:
    /// `still_valid(schedule)`: a refusal if the world moved on since the plan. `head` and `tail` (schedule, commands): what the pass puts around its spans
    template <class Valid, class Head, class Tail>
    std::optional<Refusal> Join(Sink<Command>& sink, Valid&& still_valid, Head&& head, Tail&& tail) {
        const std::scoped_lock lock{m_};
        if (state_ == State::Cancelled) return Refusal{Code::Cancelled, {}, {}};
        if (state_ != State::Open) return Refusal{Code::AlreadyCommitted, {}, "one commit, no retry"};
        for (const auto& c : chunks_) {
            if (!c) return Refusal{Code::NotRecorded, {}, "a span is missing"}; // (still open: it may arrive)
        }
        if (std::optional<Refusal> bad = still_valid(*schedule_)) {
            state_ = State::Cancelled;
            chunks_.clear(), schedule_.reset();
            return bad;
        }
        std::vector<Command> all;
        std::size_t n = schedule_->uses.size() + schedule_->waits.size() + 16;
        for (const auto& c : chunks_) n += c->commands.size();
        all.reserve(n);
        head(*schedule_, all);
        for (auto& c : chunks_) all.insert(all.end(), std::make_move_iterator(c->commands.begin()), std::make_move_iterator(c->commands.end()));
        tail(*schedule_, all);
        chunks_.clear();
        const bool taken = sink.Submit(std::move(all));
        state_ = taken ? State::Committed : State::Failed;
        if (!taken) {
            schedule_.reset();
            return Refusal{Code::SinkRefused, {}, "the sink took nothing"};
        }
        return std::nullopt;
    }

private:
    enum class State : u8 { Open, Cancelled, Committed, Failed };
    std::mutex m_;
    State state_{State::Open};
    Schedule schedule_;
    std::vector<std::optional<Chunk>> chunks_;
};
} // namespace render
