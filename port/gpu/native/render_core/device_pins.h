// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <memory>
#include <vector>
#include "core.h"

namespace render {
// The caller serializes lookup, Pin and Busy under the same object registry
// lock. Releasing a ticket takes no such lock (including on cancellation).
class DevicePins {
public:
    enum class Type { Buffer, Image, View };
    struct Object {
        Type type;
        u64 handle{};
        bool operator==(const Object&) const = default;
    };
    using List = std::vector<Object>;
    [[nodiscard]] std::shared_ptr<const void> Pin(List objects) {
        if (objects.empty() || std::any_of(objects.begin(), objects.end(), [](Object o){return !o.handle;}))
            return {};
        Sweep();
        auto ticket = std::make_shared<const List>(std::move(objects));
        active_.push_back(ticket);
        return ticket;
    }
    [[nodiscard]] bool Busy(Object o) const {
        for (const auto& weak : active_) {
            if (const auto batch = weak.lock())
                if (std::find(batch->begin(),batch->end(),o)!=batch->end()) return true;
        }
        return false;
    }
    void Sweep() { std::erase_if(active_, [](const auto& w){return w.expired();}); }
    bool Empty() const { return active_.empty(); }
private:
    std::vector<std::weak_ptr<const List>> active_;
};
} // namespace render
