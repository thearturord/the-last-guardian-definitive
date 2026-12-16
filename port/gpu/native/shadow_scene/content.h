// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <mutex>
#include <vector>

namespace shadow {
/// Announcing writes to what can be in a layer: Begin before the write is put into the stream (its stamp), End once it is there.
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
} // namespace shadow
