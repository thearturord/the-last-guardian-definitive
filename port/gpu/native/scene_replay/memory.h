// SPDX-License-Identifier: GPL-2.0-or-later
// memory: the game's memory in a dataset. Two ways in: TracedMemory, through which the live readers read while every page they touch is kept as they saw it, and
// Sweep, which names every page of the memory and keeps those that changed. One way out: Mapped, the same bytes at the same addresses in another process.
#pragma once
#include <algorithm>
#include <cstring>
#include <functional>
#include <memory>
#include <unordered_set>
#include "scene_replay/pieces.h"

namespace replay {
constexpr u64 PageBytes = 4096, RunBytes = 65536;
/// Bytes at an address
struct Run {
    u64 address{};
    Name name{};
    bool operator==(const Run&) const = default;
};
/// A list of runs as a piece of its own (24 bytes each, sorted by address)
std::vector<u8> Pack(std::vector<Run> runs);
std::optional<std::vector<Run>> Unpack(std::span<const u8> bytes);

/// What one moment's readers saw. The first touch of a page copies it; every read is answered from the copy, so a replay of the same reader over the kept
/// pages sees the same bytes, whatever other threads wrote meanwhile. One thread. A page that cannot be read faults in the caller's guard, as a direct read would.
class TracedMemory {
public:
    void Read(u64 address, void* to, std::size_t bytes) {
        auto* out = static_cast<u8*>(to);
        while (bytes != 0) {
            const u64 page = address & ~(PageBytes - 1), in = address - page, n = std::min<u64>(bytes, PageBytes - in);
            std::memcpy(out, Page(page) + in, n);
            address += n, out += n, bytes -= n;
        }
    }
    [[nodiscard]] std::size_t Pages() const { return pages_.size(); }
    /// The pages into the store; empty again afterwards
    std::vector<Run> Keep(PieceWriter& to);

private:
    const u8* Page(u64 page) {
        if (page == last_) return last_bytes_;
        auto& p = pages_[page];
        if (p == nullptr) {
            auto fresh = std::make_unique<u8[]>(PageBytes);
            std::memcpy(fresh.get(), reinterpret_cast<const void*>(page), PageBytes); // (may fault: then the page stays unknown)
            p = std::move(fresh);
        }
        last_ = page, last_bytes_ = p.get();
        return last_bytes_;
    }
    std::unordered_map<u64, std::unique_ptr<u8[]>> pages_;
    u64 last_{~0ull};
    const u8* last_bytes_{};
};

struct Range { u64 from{}, to{}; };
/// All of some ranges, again and again: the first time everything, then what differs. Pages the kernel does not hold are zero and are not touched (a read
/// would make them). `threads` share the work.
class Sweep {
public:
    /// Runs of RunBytes where most of it is new, of PageBytes where single pages changed. Zero pages are named only once they were something else.
    /// Never faults: what cannot be read is counted. What it returns must be kept even when its frame is not: the next call builds on it.
    std::vector<Run> Take(std::span<const Range> ranges, PieceWriter& to, u32 threads);
    struct Counts { u64 pages{}, held{}, changed{}, unreadable{}; };
    [[nodiscard]] const Counts& Last() const { return n_; }
    /// For pages the kernel does not copy for us (a driver's memory mapped into the game's): reads them in place; false: a fault. Not set: such pages are `unreadable`
    std::function<bool(u64 address, u64 bytes, u8* to)> in_place;

private:
    std::unordered_map<u64, u64> seen_; ///< page -> its hash (0 is never one)
    Counts n_;
};
/// The process's own readable ranges inside [from, to), from /proc/self/maps
std::vector<Range> ReadableRanges(u64 from, u64 to);

/// The kept bytes at their own addresses. Pages nobody put are not readable: a fault there is an answer (Missing).
class Mapped {
public:
    Mapped() = default;
    Mapped(const Mapped&) = delete;
    Mapped& operator=(const Mapped&) = delete;
    ~Mapped();
    /// The address space they may lie in. Empty: reserved
    std::string Reserve(std::span<const Range> ranges);
    /// Later runs lie over earlier ones. Empty: done
    std::string Put(std::span<const Run> runs, const PieceReader& from);
    /// The same, until Lift: what a moment's readers saw lies over the frame's state and is taken off again
    std::string Overlay(std::span<const Run> runs, const PieceReader& from);
    void Lift();
    /// Everything unreadable and forgotten again
    void Clear();
    [[nodiscard]] bool Holds(u64 address, u64 bytes) const;
    [[nodiscard]] std::size_t Pages() const { return held_.size(); }
    /// Runs `fn`. Nothing: done. Else the address it wanted and the dataset does not have
    std::optional<u64> Guarded(const std::function<void()>& fn) const;

private:
    std::string Write(std::span<const Run> runs, const PieceReader& from, bool keep_old);
    void Protect(std::vector<u64>& pages, bool writable) const;
    std::vector<Range> ranges_;
    std::unordered_set<u64> held_;
    struct Old { u64 page{}; std::vector<u8> bytes; }; ///< no bytes: it was not there
    std::vector<Old> under_;
};
} // namespace replay
