// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "transparency.h"
#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace frame_passes::transparency {
// Guest identities are opaque values. No reader, device, memory view or
// pointer to mutable scene storage is allowed on the planner thread.
struct Values {
    View view{};
    std::vector<Emitter> emitters;
    std::unordered_map<u64,u32> rank;
};
class ParticlePlan {
    std::once_flag once;
    std::shared_ptr<const Plan> result;
public:
    Values values;
    std::atomic<bool> ready{};
    std::shared_ptr<const Plan> Resolve() {
        // If the worker is busy with geometry (including waiting for the
        // scene thread), the consumer takes the work itself. Never queue a wait.
        std::call_once(once,[this] {
            auto& v=values;
            std::sort(v.emitters.begin(),v.emitters.end(),[&](const auto& a,const auto& b){
                return v.rank.at(a.id)<v.rank.at(b.id);
            });
            if(auto plan=Schedule(v.view,v.emitters)) result=std::make_shared<Plan>(std::move(*plan));
            values=Values{};
            ready.store(true,std::memory_order_release);
        });
        return result;
    }
};
}
