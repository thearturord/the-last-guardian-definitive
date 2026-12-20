// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>

namespace render {
// Local to one accepted list. A normal boundary (packet, query cut, split)
// consumes the opportunity too. Never adjust later batches or a handback.
class FirstBatch {
    std::uint32_t limit;
public:
    explicit FirstBatch(std::uint32_t weight, bool empty) : limit(empty ? weight : 0) {}
    bool After(bool open, std::uint32_t weight, bool protected_scope, bool more) {
        if (!open || !more) limit=0;
        if (!limit || protected_scope || weight<limit) return false;
        limit=0;
        return true;
    }
};
}
