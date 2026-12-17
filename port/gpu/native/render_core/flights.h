// SPDX-License-Identifier: GPL-2.0-or-later
// flights: how long storage lives. A frame holds what it names from the moment it is planned until the last queue that got work of it is done, whatever happens in between: the
// resource renamed, resized or deleted, the level left, the frame given up halfway.
//   Flights  the frames in between, and the two questions their storage raises: is the plan still about the world as it is, and who still uses this memory
//   Stores   our own storage. Persistent storage goes with its last holder; scratch goes back and is given out again, which nobody can do before the last queue is done
// The same as AMD RPS (a completed frame index, resources retired behind it) and Granite (lists per frame behind timeline waits); theirs are tied to their own resource classes and frame
// loops, and neither knows storage that belongs to somebody else. Here that is the rule: the game's memory is borrowed. Nobody here can stop the game from writing it or giving it
// away: whoever carries that out for the game asks `Users` first. (The library of today answers with a delay: objects die three graphics submits after the game's delete.)
#pragma once
#include <functional>
#include <mutex>
#include "render_core/frame_plan.h"

namespace render {
/// Values count up per queue, as a timeline semaphore does. Thread safe
class Flights {
public:
    using Id = u64;
    /// Planned: from here on it holds what its passes name (a pass that does not say: everything the frame knows)
    Id Hold(std::span<const PassDecl> passes, const ResourceTable& frame);
    /// In front of the first submission: may the plan still run? What it reads may have been renamed, resized or deleted since: it keeps the version it was planned with, whose storage it
    /// holds. Other contents in the same storage, or another storage for what it writes: no. Plan again, or leave the frame to the game's own path
    [[nodiscard]] std::optional<Refusal> Current(Id, const ResourceTable& now) const;
    /// Some of it went out on this queue and is done when the queue reaches `value`
    void Submitted(Id, Lane, u64 value);
    /// Nothing more of it will go out: all of it did, or the rest was given up. What did not go out at all is let go of here
    void Close(Id);
    void Reached(Lane, u64 value);
    /// Who still uses this memory. For whoever wants to write it from the CPU, free it or use it for something else
    struct Use {
        bool any{}, writes{};
        bool open{};               ///< by a frame that is still to go out: no value says yet when it is done
        std::array<u64, 2> until{}; ///< per queue
    };
    [[nodiscard]] Use Users(u64 allocation, u64 begin, u64 end) const;
    /// Somebody wants to write it from the CPU. False: work that went out still uses it (wait, or take other storage). True: go ahead; a plan that still waits to go out and names it is told to
    /// be made again. (To compare versions later is not enough: written in place and renamed after that, the new storage says nothing about the old one)
    [[nodiscard]] bool Write(u64 allocation, u64 begin, u64 end);
    /// What a step that waits for all of `frame` on this queue has to wait for (0: nothing of it or of any frame before went there)
    [[nodiscard]] u64 Until(Lane, u64 frame) const;
    /// The newest frame that is done there together with all before it: for Carried::Finished
    [[nodiscard]] u64 Finished(Lane) const;
    [[nodiscard]] std::size_t Open() const { const std::scoped_lock l{m_}; return flights_.size(); }

private:
    struct Held { Key resource; u64 content{}; std::shared_ptr<const Backing> lease; bool reads{}, writes{}; Owner owner{}; };
    struct Flight { Id id{}; FrameStamp stamp; std::vector<Held> held; std::array<u64, 2> until{}; bool closed{}; Key written{}; };
    void Sweep(std::vector<Flight>& gone);
    mutable std::mutex m_;
    std::vector<Flight> flights_;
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
