// SPDX-License-Identifier: GPL-2.0-or-later
// content: has what a retained result was made from been written since? Writers announce themselves; the holder asks at its place in the stream.
#pragma once
#include <cstdint>
#include <mutex>
#include <vector>
#include "core.h" // (beside this file: the engine side includes this header without native/ in its path)

namespace render {
/// Announcing writes to what can be behind a retained image: Begin before the write is put into the stream (its stamp), End once it is there.
/// A job behind the write sees the stamp. A label covers no write that is still on its way: that one may yet land behind the job that takes the label.
class ContentClock {
public:
    std::uint64_t Begin() {
        const std::scoped_lock lock{m_};
        open_.push_back(++now_);
        return now_;
    }
    void End(std::uint64_t stamp) {
        const std::scoped_lock lock{m_};
        std::erase(open_, stamp);
    }
    [[nodiscard]] std::uint64_t Label() const {
        const std::scoped_lock lock{m_};
        return open_.empty() ? now_ : open_.front() - 1; // (begun in order: the first is the oldest)
    }

private:
    mutable std::mutex m_;
    std::vector<std::uint64_t> open_;
    std::uint64_t now_{};
};

/// What a retained image (a layer) holds. Asked once per job, in the order of the stream. `label`: ContentClock::Label taken before the job's place in the stream was
/// opened: every write it covers is in front of the job.
class RetainedBook {
public:
    enum class Use : u8 {
        Copy, ///< the image holds the layer and nothing behind it was written since
        Make, ///< draw the layer's sections, then keep them in the image
        Draw, ///< draw them, keep nothing
    };
    /// `unchanged(label)`: no write to anything the layer read has been announced since `label`. `watched()`: everything can be watched (asked only if needed)
    template <class Unchanged, class Watched>
    Use Decide(u64 serial, u64 layer, u64 label, Unchanged&& unchanged, Watched&& watched) {
        if (serial <= serial_) return Use::Draw; // (out of order: the image belongs to the later job)
        serial_ = serial;
        if (holds_ == layer && layer != 0 && unchanged(label_)) return Use::Copy;
        rewritten_ += holds_ == layer && layer != 0;
        if (!watched()) {
            holds_ = 0;
            return Use::Draw;
        }
        holds_ = layer, label_ = label;
        return Use::Make;
    }
    void Forget() { holds_ = 0; }
    [[nodiscard]] u64 Holds() const { return holds_; }
    [[nodiscard]] u64 Rewritten() const { return rewritten_; } ///< times the same layer was drawn again because of its contents

private:
    u64 serial_{}, holds_{}, label_{}, rewritten_{};
};
} // namespace render
