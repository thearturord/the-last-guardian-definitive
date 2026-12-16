// SPDX-License-Identifier: GPL-2.0-or-later
// facts_text: a view's facts and a unit's commands as text, every float by its bits: what the running game had, to hold a replay against line by line.
#pragma once
#include <span>
#include <string>
#include "shadow_live/facts.h"
#include "shadow_scene/record.h"

namespace shadow::live {
std::string FactsText(const ViewFacts& v);
std::string CommandsText(std::span<const Command> unit);
/// The first line in which two texts differ ("" both: the same)
struct FirstDifference { std::size_t line{}; std::string ours, theirs; bool same{true}; };
FirstDifference CompareTexts(const std::string& ours, const std::string& theirs);
} // namespace shadow::live
