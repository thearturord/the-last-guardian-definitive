// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "render_core/resources.h"

namespace render {
// Tie an actual backend owner to the version Flights will hold. The original
// backing and its deleter remain intact. Use before Hold, on a key used by
// this submission. The owner must not refer back to the table or flight.
// This protects lifetime only. Writes still need Claim or private storage.
[[nodiscard]] inline bool Retain(ResourceTable& table, Key key, std::shared_ptr<const void> owner) {
    const auto* r = table.Find(key);
    if (!owner || !r || !r->lease || r->storage != r->lease->storage) return false;
    struct Keep {
        std::shared_ptr<const Backing> backing;
        std::shared_ptr<const void> owner;
    };
    auto copy = *r;
    auto both = std::make_shared<Keep>(Keep{copy.lease, std::move(owner)});
    copy.lease = std::shared_ptr<const Backing>(both, both->backing.get());
    table.Set(std::move(copy));
    return true;
}
} // namespace render
