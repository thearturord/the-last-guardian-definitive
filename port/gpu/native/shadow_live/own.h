// SPDX-License-Identifier: GPL-2.0-or-later
// own: the shadow scene draws the scene's light views itself, instead of the game's spot pass (exp-shadow-scene S7 to S9; M2: the second light). Default off.
//   TLG_SHADOW_LIGHTS=2   the first two light views of the scene's chain (1, the default: the first). Each has its own state, plan thread, fallback and counters;
//     one that is refused goes back to the game's path in the same frame, the other stays ours. A view is known by its place in the chain, never by its atlas slot
//     /test_delay?shadow_lights=1|2 switches it while the game runs
//   TLG_SHADOW_OWN=1      ours replaces the pass: the game's scan, its draw descriptions and its draws do not run for the view
//   TLG_SHADOW_OWN=check  the same, part 1 included; on the frames the downstream check asks for (TLG_C8_VERIFY=downstream) the game's preparation is completed
//     behind our plan, its pass runs first, then ours over the slot as it was: what is compared is what the takeover draws
// /test_delay?shadow_own=0|1 switches it while the game runs, shadow_parts=<bits> its parts, shadow_fault=<bits> makes it fail (below). /shadow_own reports it.
// A frame:
//   scene thread, scene lock held:  Take (may the game's preparation be left out?) - Publish (the frame's facts copied) - what others need is prepared - Plan
//   planner thread:                 the whole plan, to finished commands; the pass's few values are the last pass's
//   scene thread, lock still held:  Settle: the plan stands, or the game's preparation is completed in this same frame and its own path draws the view
//   spot worker:                    Draw: the pass's values compared, groups' buffers read again, one job. Nothing in it needs the game's preparation
//   resolver:                       names to buffers, at the job's place in the stream (no handle is kept from an earlier thread)
// So a view is refused while the game can still do it. After that only these are left, each counted: other values than the last pass's (planned again from our
// own copy of the facts), a buffer that is gone (its draws are left out, as the game's path does), and, if even that fails, the slot is cleared: it never
// shows another frame's shadow.
// Part 1, the game does not prepare the view: when every object it would prepare is one we drew last frame, in the same state, Take leaves it only the
//   objects whose preparation others read (instance groups), and the render thread hands over a few values instead of copies of the context.
// Part 2, still sections that add nothing to the slot are left out (shadow_scene/hidden.h).
// Part 4, still sections are kept in an image of our own and copied (shadow_scene/still.h, layer.h). It stands in for part 2. Default off.
#pragma once
#include <optional>
#include <vector>
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::Vkb::Stream::Outcheck { struct Check; }
namespace Core::ShadowOwn {
[[nodiscard]] bool On();
/// Side-effect free. A scene with shortened light lists still needs its selected target extent.
[[nodiscard]] bool HasShortenedView(u64 first, u32 count);
[[nodiscard]] bool CheckOn();
[[nodiscard]] bool Live(); ///< On and not switched off
void SetLive(bool on);
inline constexpr u32 PartPreparation = 1, PartHidden = 2, PartStill = 4;
inline constexpr u32 MostLights = 2;
void SetLights(u32 n);
[[nodiscard]] u32 Lights(); ///< how many of the scene's light views are ours to take (0: not live)
void SetParts(u32 bits);
/// /test_delay?lamp_tiles=, TLG_LAMP_TILES (off): 1 the still layer is brought back only into the tiles the frame before drew over (gpu.h: TileMarks), 2 every texel is compared with the layer
/// afterwards (slow), 4 a tile in five is left out on purpose (the comparison must see it)
void SetTiles(u32 bits);
/// Tests only (TLG_SHADOW_FAULT): every 16th time 1 a plan is refused, 2 the pass's values count as others, 4 a buffer is gone; 8 every 64th view cannot be drawn at all; with 16 added, each every 3rd time
void SetFaults(u32 bits);
/// The scene thread, scene lock held, before the game prepares light view `view` (its record `frame_view` is set up): true: ours takes the view, and only
/// the objects in `rest` are still to be prepared.
[[nodiscard]] bool Take(u64 scene, u64 view, u64 frame_view, std::vector<u64>& rest);
/// Start one locked scene traversal. No object snapshot can be used in a later traversal.
void BeginLights();
/// The same thread: what the frame shows, copied out. Only the first light views (Lights). `taken`: Take said so; false then: the frame is not ours, prepare it whole.
bool Publish(u64 scene, u64 view, u64 frame_view, bool taken);
/// The same thread, what is to be prepared now is: the plan of what Publish copied starts on our own thread
void Plan(u32 light);
/// The same thread, before the scene lock goes: the plan is finished. True: the game's preparation is to be completed now (the plan was refused, or the check
/// wants both): every object of the view that was not in `rest`
[[nodiscard]] bool Settle(u32 light);
/// The render thread: ours draws this frame's view, the game's path must not
[[nodiscard]] bool Owns(u64 frame_view);
/// The render thread: the light whose facts of this frame are there, drawn by ours or not (its place in the chain)
[[nodiscard]] std::optional<u32> LightOf(u64 frame_view);
struct BoundVersion { u64 object, material, buffer; u32 first, count; };
struct MissingDraw { u64 object; u32 first, count; };
struct PassIn {
    u64 frame_view{};
    u64 sampler_object{};     ///< the cutout programs' sampler (context, pixel slot 5)
    float second_reference{}; ///< the pass's constants + 0x1a0
    u64 dsv_view{};           ///< the slot's depth view id
    u32 view_type{};
    // Check-only, borrowed for synchronous Draw. Null the caller's slot
    // when the secondary comparison is enqueued. Never copied into a job.
    Core::Vkb::Stream::Outcheck::Check** packed_probe{};
    u32 probe_count{1}; // caller holds this many consecutive omission checks
    u32 probe_indices{49320}; // cave rope or second light posed section
    const std::vector<MissingDraw>* missing{}; // diagnostic copy only, synchronous
    const std::vector<BoundVersion>* versions{}; // actual worker bindings on this stack, never retained
    u64 check{~u64{0}};   ///< check mode: this frame's number; the game's pass ran before ours
    bool leave_one_out{}; ///< the downstream check's control: our largest section is not drawn (it must show)
    bool only_ours{};     ///< the game's path cannot draw the view: a slot ours cannot draw is cleared
};
struct Drawn {
    u32 draws{};
    s64 triangles{};
    u32 plant_lists{}, plant_direct{};
};
/// Before the frame's culls (rest bit 4): this light's map will stay as it is in this frame, its groups need no list. Its next pass keeps the word if the light stands still
[[nodiscard]] bool PromiseRest(u32 light);
/// The spot worker, inside the pass's place in the stream. True: the slot is drawn by one job. False: it is not (only_ours: it is cleared).
[[nodiscard]] bool Draw(const PassIn& in, Drawn& out);
// A declined plan leaves the full list available for serial fallback.
[[nodiscard]] bool PublishedFor(u32 light, u64 frame_view);
[[nodiscard]] bool ObserveFallback(u32 light, const PassIn& pass);
/// The times of the same view's other parts, for the report: the game's own worker; the preparation; the render thread's hand-over
void NoteOriginal(u64 ns);
void NotePreparation(u32 light, u64 ns, bool taken);
void NoteCompletion(u32 light, u64 ns); ///< the game's preparation made whole after Settle
/// GPU time of a pass of the game's (slot 0; the second light's, which nothing here changes): from here in the stream to the end of the object
class GameTimer {
public:
    explicit GameTimer(u32 slot); ///< other slots: nothing
    ~GameTimer();
    GameTimer(const GameTimer&) = delete;
    GameTimer& operator=(const GameTimer&) = delete;

private:
    u32 place_{~0u};
    u64 number_{};
};
/// Measuring only: processor time the game's cull of slot 0's view took (`views` 1 once a frame)
void AddGameCull(u64 ns, u64 views);
void NoteHandOver(u32 light, u64 ns, bool taken);
[[nodiscard]] nlohmann::json Report();
} // namespace Core::ShadowOwn
