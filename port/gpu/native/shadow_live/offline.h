// SPDX-License-Identifier: GPL-2.0-or-later
// offline: one view's facts -> its finished commands, from nothing but the facts: what the capture writes down and the replay must come to as well
#pragma once
#include <memory>
#include "shadow_live/facts.h"
#include "shadow_scene/record.h"

namespace shadow::live {
struct OfflineView {
    std::unique_ptr<Scene> scene; ///< made anew from the facts (Make), else not used
    Selection selection;
    Schedule schedule;
    std::vector<Command> commands;
    std::vector<u64> caster_objects; ///< by the engine's names, in our order
    /// Empty: made
    std::string Make(const ViewFacts& v);
    /// The same over a scene that is kept from frame to frame (Mirror), already brought to these facts
    std::string MakeOver(const ViewFacts& v, const Scene& scene);
    /// The finished unit of a described pass (its packets may be fewer than the view's: a diagnosis)
    std::string Finish(Pass&& pass, const Scene& scene);
};
} // namespace shadow::live
