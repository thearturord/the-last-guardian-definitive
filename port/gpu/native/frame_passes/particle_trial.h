// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <string_view>

namespace frame_passes::transparency {
// Values are latched when the scene publishes, before either layer is read.
// Never let the experiment override explicit older controls, recovery or a
// comparison. 0 is normal, 1 fuses the probe, 2 plans early, 3 combines both.
constexpr bool TrialEnabled(std::string_view profile, std::string_view opt,
                            bool own, bool legacy) {
    return profile=="low" && opt=="1" && own && !legacy;
}
constexpr unsigned TrialArm(std::string_view text, unsigned previous) {
    return text.size()==1 && text[0]>='0' && text[0]<='3' ? unsigned(text[0]-'0') : previous;
}
constexpr unsigned PublishArm(unsigned arm, bool full, bool reduced) {
    return full && reduced && arm<=3 ? arm : 0u;
}
}
