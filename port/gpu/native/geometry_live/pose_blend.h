// SPDX-License-Identifier: GPL-2.0-or-later
// The poses of skinned models in the picture between two game steps (/test_delay?extra_frames=1&xobj=3; default off). Two vertex buffers of a skinned model
// matter here: the step's pose in the model's own space, and the pose of the step before in the world's (read for the motion). For the extra picture the first is moved
// on in place, so every pass that draws the model sees one pose, and the second becomes the step's own place, so its motion is right. Afterwards the step's pose is put
// back from a copy. The older pose is lost: the next step writes over it.
#pragma once
#include <array>
#include <span>
#include <utility>
#include <vector>
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"
namespace Core::PoseBlend {
struct Pair {
    u64 now{}, before{}, bytes{}; ///< guest addresses of the two vertex buffers
    std::array<float, 16> world{}, previous_world{}; ///< as the object has them, row vectors: p' = p * world
    bool skip{}, feathers{};
    auto operator<=>(const Pair&) const = default;
};
[[nodiscard]] bool On();
/// xobj=4: no guess. The step's first picture stands half way between the step before and this one (camera, places and poses), the second is the step itself.
/// Half a step later on the screen, and never past where a thing really went
[[nodiscard]] bool Between();
/// The picture being drawn is the half-way one (render thread)
[[nodiscard]] bool HalfWay();
void SetHalfWay(bool on);
/// A dispatch as it is made, in game order; `buffers` its bound (address, bytes), `written` one bit each. Who writes a pose last is known from here
void NoteDispatch(u64 program, std::span<const std::pair<u64, u64>> buffers, u64 written);
/// The render thread, in front of the moved picture and behind it. `part`: +0.5 half a step ahead, -0.5 half a step back
void MoveOn(std::vector<Pair> pairs, float part);
void PutBack();
[[nodiscard]] nlohmann::json Report();
} // namespace Core::PoseBlend
