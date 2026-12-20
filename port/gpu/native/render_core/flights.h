// SPDX-License-Identifier: GPL-2.0-or-later
// flights: how long storage lives. A frame holds what it names from the moment it is planned until the last queue that got work of it is done, whatever happens in between: the
// resource renamed, resized or deleted, the level left, the frame given up halfway.
//   Flights  the frames in between, and the two questions their storage raises: may this plan still go out, and may this memory be written or given away
//   Stores   our own storage. Persistent storage goes with its last holder; scratch goes back and is given out again, which nobody can do before the last queue is done
// The same as AMD RPS (a completed frame index, resources retired behind it) and Granite (lists per frame behind timeline waits); theirs are tied to their own resource classes and frame
// loops, and neither knows storage that belongs to somebody else. Here that is the rule: the game's memory is borrowed. Nobody here can stop the game from writing it or giving it
// away: whoever carries that out for the game takes a Claim first. (The library of today answers with a delay: objects die three graphics submits after the game's delete.)
#pragma once
#include <deque>
#include <functional>
#include <mutex>
#include <utility>
#include "render_core/frame_plan.h"

namespace render {
/// Two sides meet here, each on its own thread: frames that go out, and whoever writes memory from the CPU or gives it away. Neither may look, decide, and act later on what it saw: the other
/// acts in between. So each side takes a hold first and acts inside it; the two holds on the same memory exclude each other, in one step under one lock.
///   A frame:   Mark, read the facts, plan, Hold, Reserve, { submit, Submitted } as often as it takes, let go of the reservation
///              From Reserve on nobody gets a claim on what it names: first because it is going out, then because it is on a queue, until the last queue is done
///   A writer:  Claim, write all of it, publish the new version, let go of the claim
///              A plan that waits to go out is told by the claim to be made again; one made while the claim is open, or from facts read before its end, never goes out
/// Values count up per queue, as a timeline semaphore does, and are known before the submission. Thread safe. (What the game's own GPU work writes in place is ordered by the plans, not here)
class Flights {
public:
    using Id = u64;
    /// The right to send a planned frame. While it is there the frame counts as going out, whatever is or is not on a queue yet. To let go of it says: nothing more goes out
    class Going {
    public:
        Going(Going&& o) noexcept : of_(std::exchange(o.of_, nullptr)), id_(o.id_) {}
        Going& operator=(Going&& o) noexcept { if (this != &o) Done(), of_ = std::exchange(o.of_, nullptr), id_ = o.id_; return *this; }
        ~Going() { Done(); }
        /// Some of it goes out on this queue and is done when the queue reaches `value`. Before the submission or after it
        void Submitted(Lane lane, u64 value) { if (of_ != nullptr) of_->Sent(id_, lane, value); }
        void Done() { if (of_ != nullptr) std::exchange(of_, nullptr)->Close(id_); }

    private:
        friend class Flights;
        Going(Flights* of, Id id) : of_(of), id_(id) {}
        Flights* of_;
        Id id_;
    };
    enum class For : u8 { Writing, Giving }; ///< Giving: freeing it, or using it for something else. That also waits for frames that only hold it: they were promised the old version
    /// The right to write memory or to give it away
    class Claimed {
    public:
        Claimed(Claimed&& o) noexcept : of_(std::exchange(o.of_, nullptr)), id_(o.id_) {}
        Claimed& operator=(Claimed&& o) noexcept { if (this != &o) Done(), of_ = std::exchange(o.of_, nullptr), id_ = o.id_; return *this; }
        ~Claimed() { Done(); }
        void Done() { if (of_ != nullptr) std::exchange(of_, nullptr)->End(id_); }

    private:
        friend class Flights;
        Claimed(Flights* of, u64 id) : of_(of), id_(id) {}
        Flights* of_;
        u64 id_;
    };
    /// To be taken before the first of the facts is read
    [[nodiscard]] u64 Mark() const { const std::scoped_lock l{m_}; return clock_; }
    /// Planned from facts read since `mark`: from here on it holds what its passes name (a pass that does not say: everything the frame knows)
    Id Hold(std::span<const PassDecl> passes, const ResourceTable& frame, u64 mark);
    /// May the plan still run? Then it goes out from here on. What it reads may have been renamed, resized or deleted since: it keeps the version it was planned with, whose storage it
    /// holds. Other contents in the same storage, or another storage for what it writes: no. Plan again, or leave the frame to the game's own path. Refused: it is let go of with Cancel
    [[nodiscard]] Result<Going> Reserve(Id, const ResourceTable& now);
    /// The same question without taking hold: to save work early. Nothing may be submitted on this answer, it can be wrong a moment later
    [[nodiscard]] std::optional<Refusal> Stale(Id, const ResourceTable& now) const;
    /// It never goes out (a frame that does is let go of by its reservation)
    void Cancel(Id);
    void Reached(Lane, u64 value);
    /// Nothing: work that is going out, or went out, uses it (wait, or take other storage)
    [[nodiscard]] std::optional<Claimed> Claim(u64 allocation, u64 begin, u64 end, For = For::Writing);
    /// Who uses this memory, to wait for them or to show it. No right to anything: that is Claim
    struct Use {
        bool any{}, writes{};
        bool open{};               ///< by a frame that is still to go out: no value says yet when it is done
        std::array<u64, 2> until{}; ///< per queue
    };
    [[nodiscard]] Use Users(u64 allocation, u64 begin, u64 end) const;
    /// What a step that waits for all of `frame` on this queue has to wait for (0: nothing of it or of any frame before went there). Nothing: one of them may still send more there
    [[nodiscard]] std::optional<u64> Until(Lane, u64 frame) const;
    /// The newest frame that is done there together with all before it: for Carried::Finished
    [[nodiscard]] u64 Finished(Lane) const;
    [[nodiscard]] std::size_t Open() const { const std::scoped_lock l{m_}; return flights_.size(); }
    static constexpr std::size_t Remembered = 4096; ///< claims that are over. A plan from facts older than the oldest of them is made again: one too many, never one too few

private:
    struct Held {
        Key resource;
        u64 content{};
        std::shared_ptr<const Backing> lease;
        bool reads{}, writes{};
        Owner owner{};
        bool image{};
        u32 width{}, height{}, format{}, mips{}, layers{};
    };
    struct Flight { Id id{}; FrameStamp stamp; std::vector<Held> held; std::array<u64, 2> until{}; bool going{}, closed{}; Key written{}; std::optional<Refusal> invalid; };
    struct Range { u64 allocation{}, begin{}, end{}, at{}; }; ///< at: an open claim's number; the clock when it was over
    static bool Meets(const Held& h, const Range& r) { return h.lease->allocation == r.allocation && h.lease->base < r.end && r.begin < h.lease->base + h.lease->bytes; }
    std::optional<Refusal> Look(const Flight&, const ResourceTable& now) const;
    void Sent(Id, Lane, u64 value);
    void Close(Id);
    void End(u64 claim);
    void Sweep(std::vector<Flight>& gone);
    mutable std::mutex m_;
    std::vector<Flight> flights_;
    std::vector<Range> claims_;     ///< open ones
    std::deque<Range> over_;        ///< the last ones, by the time of their end
    u64 clock_{1}, forgotten_{};    ///< forgotten_: up to when claims are not remembered any more
    std::array<u64, 2> reached_{}, newest_{}; ///< newest_: the last value of frames that are gone
    u64 last_frame_{};
    Id next_{1};
};
/// What storage has to be made for
struct Shape {
    bool image{};
    u64 bytes{}; ///< a buffer's
    u32 width{}, height{}, format{}, mips{1}, layers{1};
    WorkMask usage{}; ///< by all who name it
    bool operator==(const Shape&) const = default;
};
/// What the passes of a frame do with a resource: what its storage has to allow
[[nodiscard]] WorkMask UsageOf(std::span<const PassDecl> passes, const Key& resource);
class Stores {
public:
    struct Backend {
        std::function<u64(const Shape&)> make;   ///< an allocation's number, 0: there is no room
        std::function<void(u64)> destroy;
    };
    explicit Stores(Backend b);
    ~Stores(); ///< what is still held is destroyed when it is let go of
    Stores(const Stores&) = delete;
    Stores& operator=(const Stores&) = delete;
    /// New storage with nothing in it: publish it with content 0 until somebody wrote it. Null: no room, or somebody else's storage was asked for
    [[nodiscard]] std::shared_ptr<const Backing> Take(const Shape&, Owner);
    /// A frame is over: scratch that nobody took for `idle` frames goes
    void Tick(u32 idle = 8);
    struct Count { u64 made{}, reused{}, destroyed{}; std::size_t idle{}, out{}; };
    [[nodiscard]] Count Counts() const;

private:
    struct State;
    std::shared_ptr<State> s_;
};
} // namespace render
