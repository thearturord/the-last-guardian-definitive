// SPDX-License-Identifier: GPL-2.0-or-later
// draw_tap: what the draws of one pass really bound, for a dataset: the oracle a replay is held against, never something a renderer is made from. A capture's
// client sets the sink on the thread that draws; the backend (native_vkb_graphics.cpp) fills it at every draw, which then takes its plain form (no rows, no
// batches). Without a sink: one thread-local test. The native files include this header without native/ in their path, so it names nothing of the folder.
#pragma once
#include <functional>
#include <set>
#include <string>
#include <nlohmann/json.hpp>
#include "common/types.h"

namespace Core::SceneCapture {
[[nodiscard]] bool On(); ///< (recorder.h)
struct DrawSink {
    nlohmann::json draws = nlohmann::json::array();
    nlohmann::json states = nlohmann::json::array();     ///< distinct fixed states; a draw names one by its place
    std::map<const void*, u32> state_at;
    std::map<u64, nlohmann::json> samplers;              ///< sampler object -> what it was made with
    std::set<std::pair<u64, u64>> buffers;               ///< address, bytes: read on the device
    std::set<u64> textures;                              ///< engine views
    std::function<std::string(const void*, u64)> keep;   ///< bytes as they are now, kept by their content; their name
    u32 unread{};
};
inline thread_local DrawSink* t_draws = nullptr;
/// Every plain graphics program pair the backend made in this session, with the slots it reads (a capture only). One text per pair; the place is its number
[[nodiscard]] nlohmann::json ProgramLibrary();
} // namespace Core::SceneCapture
