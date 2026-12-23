// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <string>

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

/// Sensitivity test switches (skill perf-leads, 2026-12-01; causal profiling in the style of Coz). Each adds a fixed amount of work to ONE part of the frame:
/// if the frame time grows by about that amount, the part is on the critical path; if it does not move, the part has slack and making it faster gains nothing.
/// Test only: never a default; all off unless set. CPU parts busy-wait (the thread stays on its core), the GPU part spins one invocation between two full barriers.
///
///   TLG_TEST_DELAY_RENDER_US=<us>    the engine's render thread, once a frame (the flip, before it waits for the recording side)
///   TLG_TEST_DELAY_RESOLVER_US=<us>  the resolver thread (vkb:Recorder), once a frame (a job of the frame's first graphics submit after the flip)
///   TLG_TEST_DELAY_RECORD_US=<us>    the recording thread that records that submission (vkb:Record1 / 2), once a frame
///   TLG_TEST_DELAY_GPU_US=<us>       the GPU, once a frame: a serial spin in that submission (its length per step is measured with
///                                    timestamps on the machine; at most 1 s a frame, below the GPU watchdog; the report says how long it really ran)
///   TLG_TEST_DELAY_PRESENT_US=<us>   the presenter thread, before each present
///   TLG_TEST_DELAY_TASK=<name>@<us>[+<name>@<us>...]   an engine task (a span of the spans file: copy CUSA03627.spans.json.study to .spans.json), at each run's end;
///                                    <name> with or without "Task:"
/// The environment gives the start values; /test_delay on the debug server changes them live (?render=us&resolver=us&record=us&gpu=us&present=us&task=name@us,
/// ?off=1 clears all) and reports what is on and how often each ran, so one run can take base and delayed windows in turn (perf-leads tools/delay_sweep.ps1).
namespace Core::TestDelay {

void BusyWaitUs(u64 us);

/// The render thread at the engine's flip (native_vkb.cpp Flip): its own delay, and the frame's delays for the recording side armed for the next graphics submit
void AtFlip();
/// (render thread) the frame's scene is there, its passes are not prepared yet: the delay `prepare`. AtFlip's delay comes after the frame was released and mostly
/// shortens the wait for the next scene
void AtPrepare();
/// /test_delay?runs=bits (TLG_RUNS at start; off): still meshes draw only the runs of triangles the view can see (render_core/triangle_runs.h). 1 the camera's geometry, 2 the spotlights
[[nodiscard]] u32 TriangleRuns();
/// EXPERIMENT, changes the picture: /test_delay?radius=metres (TLG_RADIUS at start; 0 off): objects whose box is farther from the boy are not drawn in any view, nor are runs of
/// triangles (runs=1). The boy's place comes from a script (testdata/frame-loop/boy.lua, "--TLGLOG boyat x y z"); without one of the last second nothing is left out
void BoyAt(float x, float y, float z);
/// False: off, or no place known. Else his place and the radius
[[nodiscard]] bool NearBoy(float place[3], float& radius);      ///< for the camera
[[nodiscard]] bool NearBoyLamps(float place[3], float& radius); ///< for the views of the lamps and the sun: only with radius_lamps=1
void CountRadius(u32 pass, bool left_out);
/// EXPERIMENT, changes the picture: /test_delay?hide=word: scene objects whose name, or the name of one above them, holds the word are not drawn in any view ("-" ends it)
[[nodiscard]] bool HiddenByName(u64 component);
/// /test_delay?cull_list=1: every object the cull looks at in the next 1.2 s, once a view, with name, place and what became of it; /cull_list gives the rows (tests)
enum class CullWhy : u32 { Drawn, NotShown, Masked, NoPart, NotThisPass, SkinNotReady, Radius, OutOfView, Occluded, Name };
[[nodiscard]] bool CullListOn();
void CullListAdd(u32 pass, u32 layer, u64 view, u64 object, u64 component, CullWhy why);
/// /test_delay?rest=bits (TLG_REST at start; off): simulations made for the console's 30 frames a second rest in the frames between. 1 the fog volume runs 30 times a
/// second (the picture keeps the last one), 2 the wetness step and its water contact every second frame, with the time of both, 4 a spotlight whose light stands still draws its
/// map 30 times a second
[[nodiscard]] u32 RestBits();
/// /test_delay?skin_early=1 (TLG_SKIN_EARLY at start; off): ComputeFrame's wait for the picture's skinning ends when the poses and everything else the skinning reads of the
/// game are copied, not when its commands are recorded
[[nodiscard]] bool SkinEarly();
/// The render thread at the engine's graphics submit, before the submission job is enqueued: the armed recording side / GPU delays go into the stream
void AtGraphicsSubmit();
/// The presenter thread, before a present
void AtPresent();

/// The spans file's tasks: `id` registered with `name` (native_hooks.cpp InstallSpans); its delay is looked up once
void RegisterTask(u32 id, const char* name);
/// A task span ends (every run, capture or not)
void AtTaskEnd(u32 id);
/// A task span starts (every run): K7 gate (/test_delay?k7=1, spans file on): the render thread's RenderDev_BeginRecording waits while the frame's physics
/// step runs (Task:PhysicsUpdatePhase0 entered, Task:PhysicsEndPhase0 not yet ended), at most k7_cap_us (default 3000). Test only.
void AtTaskStart(u32 id);

/// K2 (design review 2026-12-01): /test_delay?no_capture=1 makes every engine draw return before our capture, live (TLG_VKB_TEST_NO_CAPTURE=1 does it from
/// the start); ?off=1 clears it. Kill experiment only: nothing is drawn.
[[nodiscard]] bool NoCapture();
/// Shadow bound (2026-12-12, /test_delay?skip_shadows=N, live; off): 1 the cascade shadow maps' z-passes are not drawn (CascadeShadows: clears stay, the
/// maps are empty), 2 also the spot shadow atlas z-passes (RenderFrame tail). Kill experiment only: no shadows in the picture.
[[nodiscard]] u32 SkipShadows();

/// K3 (design review 2026-12-01): /test_delay?skip_dispatch_below=N skips every non-indirect compute dispatch (device context and async) with fewer than N
/// workgroups, live; 0 / ?off=1 = none skipped. Kill experiment only: the picture and the game's GPU results are wrong.
/// NOT a valid GPU bound (2026-12-01): the skipped dispatches include producers of counters / indirect arguments, so later indirect work explodes
/// (spears: 7.7 -> 68 ms frames, GPU 63 ms busy). Kept for reference.
/// Never skipped: the physics query pass the game's CPU reads back (rays e15f3156, boxes 9369a7f3, items 950403da / b664417a, their skinning b5a91460 /
/// bdcd8c92; skipping them leaves null objects in game code), plus ?skip_keep=hex+hex.
[[nodiscard]] bool SkipDispatch(u64 groups, bool indirect, u64 hash);

/// K3b: /test_delay?no_cs_waw=1 drops the barriers whose only hazard is compute buffer write-after-write (live form of TLG_VKB_TEST_SKIP_CS_WAW, note 32):
/// the GPU does the same work with more overlap; results in that window may be wrong. Kill experiment only.
[[nodiscard]] bool NoCsWaw();

/// Task manager prototype (design review 2026-12-01 section 21, /test_delay?sched_all=1): the engine's poll (FUN_01e4b060, on its task manager thread)
/// moves every ready node to the ready list in one pass and skips its yield when it moved any (the engine's moves one node per call and yields after
/// each). Same thread, same order. Off unless set.
[[nodiscard]] bool SchedAll();
void NoteSchedPoll(u32 moved);

/// Bound for running two engine tasks side by side (design review section 24, /test_delay?drop_dep=<task vtable>:<input vtable>+...; Ghidra
/// addresses, hex): the poll treats the input task as finished as soon as the input's own inputs are finished (the two run side by side, not
/// free). Implies sched_all. The game's data may not allow it: results in that window may be wrong. Kill experiment only.
[[nodiscard]] bool DropDepsOn();
[[nodiscard]] bool DropDep(u64 task_vtable, u64 input_vtable);

/// Redesign twin bound: /test_delay?twin=1 renders each frame's scene twice (RenderScene a second time, same state). Test only.
[[nodiscard]] bool Twin();
/// Decoupling stage 2 (/test_delay?publish_ids=1, or TLG_PUBLISH_OBJECT_IDS=1): the object id buffers (A6b-a) filled from ids computed at
/// SceneDraw for that frame data, not from the engine object list the game is already rebuilding for the next tick.
[[nodiscard]] bool PublishIds();
void NoteTwin();

/// Decoupling stage 1 ids (always on, one relaxed add each): simulation ticks (the frame loop's passes), images (RenderScene calls), query
/// generations (BeginRecording B5 label submits), flips. In "/test_delay" -> "ids"; normal play must read 1 : 1 : 1 : 1.
void NoteTick();
void NoteImage();
void NoteQueryGen();

/// Decoupling stage 2 census (/test_delay?twin_census=1, implies twin): bytes the scene copies at the draw (capture-time sites) hashed per image
/// and compared between the tick's two images by (site, address, size): a key whose bytes differ = data the game rewrote while the tick rendered
/// (a live read stage 2 must publish). Image index set at the RenderScene calls (capture on the render thread and the pass workers inside it).
void TwinImage(u32 image); ///< 0 = the tick's first image, 1 = the second, ~0u = outside
void TwinRead(u32 site, u64 address, u64 size);
void TwinPass(u64 dsv, u64 rtv0);
/// Decoupling stage 2, cross-tick probe (/test_delay?xtick=1): every read TwinRead sees while frame data of generation N is rendered is kept
/// (site, address, size, hash); once SceneDraw has published N+1 and N's capture is sealed, the same ranges are hashed again: changed = what an
/// image of N rendered after N+1's publication would read differently. Generations are SceneDraw publications.
void XtickPublished(u64 fd);           ///< SceneDraw (game worker), after the snapshot of `fd`
void XtickBegin(u64 fd);               ///< RenderFrame tail, before the RenderScene call(s) of `fd`
void XtickEnd();                       ///< RenderFrame tail, after them
[[nodiscard]] u64 XtickGenNow();       ///< the generation captured on this thread (a pass worker: the one that handed the pass over)
void XtickThread(bool on, u64 gen);
void XtickScene(bool in_scene);       ///< RenderFrame tail: inside the RenderScene call(s) (per-image work) or not (per-tick work)
void XtickTag(u64 tag);
/// Decoupling stage 2, owner 2 census (/test_delay?own=1): every GPU use the stream's hazard check sees, tagged with the generation and
/// scene / tick of the call that made the job: which resources per-tick work (outside RenderScene) writes and per-image work (inside) reads,
/// and how many bytes a tick would need a copy per tick for an image rendered after the next tick.
[[nodiscard]] bool OwnCensusOn();
/// CPU census of the engine's job workers (/test_delay?job_times=1): wall time per job callback, time in the worker loop outside jobs and semaphore sleeps
[[nodiscard]] bool JobTimesOn();
/// C7e E1 (TLG_VKB_WIDE_CULL2=1 patches InstanceCull 0xeb218825 for the wide loop; live /test_delay?wide_cull2=0/1 dispatches it wide or as the game's 1x1x1)
[[nodiscard]] bool WideCull2();
/// M4 (TLG_M4_FACING=1 builds our own facing cull; live /test_delay?m4_facing=0/1 dispatches ours or the game's widened program, for a cost comparison in one launch)
[[nodiscard]] bool M4Facing();
/// Low preset: how many of the instances planted on a surface (Trico's feathers) are drawn, native_test_delay.cpp says which number means what; 0 all
[[nodiscard]] u32 Fewer();
/// M4 (TLG_M4_AO=1: the occlusion stage is ours; live /test_delay?m4_ao=0/1 hands it to the game or to us, for both arms in one launch)
[[nodiscard]] bool M4Ao();
/// M4 (TLG_M4_FOG=1: the fog stage is ours; live /test_delay?m4_fog=0/1 hands it to the game or to us)
[[nodiscard]] bool M4Fog();
void NoteLightFill(u64 ns); ///< C7e.2 E4 sizing: one material light-buffer fill (LightWrites hook), counted while job_times is on
/// Havok probe (TLG_HAVOK_PROBE=1): the runtime's per thread kind wait / yield meters (src/runtime_sema.c).
nlohmann::json HavokRuntimeJson();
/// Decoupling prototype (/test_delay?extra_frames=N): up to N extra frames of the last tick rendered and presented in the render thread's gap
[[nodiscard]] u32 ExtraFrames();
/// /test_delay?extra_always=1 (TLG_EXTRA_ALWAYS=1; off): the extra frames are drawn after every tick, also when the next one is there already, each moved on by its even share of a tick
[[nodiscard]] bool ExtraAlways();
/// /test_delay?extra_own=1 (TLG_EXTRA_OWN=1; off): our camera pass draws the extra frames too (geometry_live/own.cpp BeginExtra), so the game need not prepare it
[[nodiscard]] bool ExtraOwn();
/// /test_delay?extra_before=1 (TLG_EXTRA_BEFORE=1; off): with extra_always the one extra picture is drawn before the game's flip, not behind it
[[nodiscard]] bool ExtraBeforeFlip();
/// Extra frames test (/test_delay?extra_s10=1 or TLG_EXTRA_FRAMES_S10=1): the extra frames run RenderScene's S10 particle step too (normally skipped)
[[nodiscard]] u32 ExtraS10();
/// Extra frames test (/test_delay?extra_still=1, or TLG_EXTRA_FRAMES_STILL=1): the tick's camera (no extrapolation); =2 restore the view right after capture (old order)
[[nodiscard]] u32 ExtraStill();
/// Extra frames: the objects' constant blocks (TLG_EXTRA_FRAMES_OBJECTS, /test_delay?xobj=N; default 0): 1 made again from the extra frame's camera (the tick's
/// blocks hold the tick's camera), 2 also with each object's model matrix moved on (tick + f x (tick - previous tick))
[[nodiscard]] u32 ExtraObjects();
/// Bound test (/test_delay?gbuf_half=1): the G-buffer pass a worker takes gets only the first half of its batches (wrong picture: measures the walk's cost on the chain)
[[nodiscard]] bool GbufHalf();
/// Bound test (/test_delay?cut_after_pass=1, TLG_TEST_CUT_AFTER_PASS=1): the resolver closes its submission right after each parallel pass placeholder (the pass goes to the queue at once)
bool CutAfterPass();
/// Bound test (/test_delay?gskip=1): the G-buffer worker passes make no jobs (the walk skipped; placeholders still opened and closed; wrong picture)
[[nodiscard]] bool GSkip();
/// Run-ahead placeholders (TLG_VKB_SPLICE_AHEAD, default 1 since 2026-12-02, =0 the resolver waits at each placeholder as before; /test_delay?ahead=0|1): the resolver does not wait at a worker pass still being made
[[nodiscard]] bool SpliceAhead();
/// COORD-1212 C2 bounds (live, /test_delay?release_hold=0 / ahead_past_hold=1; ?off restores the defaults): release-at-submit on / off (default: TLG_VKB_RELEASE_AT_SUBMIT);
/// run-ahead placeholders allowed while work is held (order not kept: bound only)
[[nodiscard]] bool ReleaseHold();
[[nodiscard]] bool AheadPastHold();
/// COORD-1212 C3 (TLG_COORD_PRERECORD=1, live /test_delay?prerecord=0/1): held work recorded ahead
[[nodiscard]] bool Prerecord();
/// COORD-1212 C3b (live /test_delay?batch_submit= / no_signal_cut= / fur_early=; ?off restores TLG_COORD_BATCH_SUBMIT / _NO_SIGNAL_CUT / _FUR_EARLY):
/// one submission owner sends consecutive ready values in one vkQueueSubmit2; pre-recorded segments are not cut at signal marks; buffer copies are recorded ahead
/// unless fur tracing reads their timeline value
[[nodiscard]] bool BatchSubmit();
/// exp-shadow-scene (live /test_delay?release_cut=N, TLG_RELEASE_CUT; 0 off, the default): what the game's graphics submit releases is cut into a first submission of N jobs,
/// then 2 N, 4 N, ... up to TLG_VKB_SPLIT, so that the GPU starts while the rest is recorded (render_core/release.h)
[[nodiscard]] u32 ReleaseCut();
/// exp-shadow-scene (live /test_delay?record_ahead=N, TLG_RECORD_AHEAD; 0 off, the default): the graphics queue's held work is recorded before the game's submit, which still
/// decides when it is submitted (issue 74): 1 what is in front of the first native pass, 2 the native passes too (render_core/release.h). Not with prerecord=1 (all of it)
[[nodiscard]] u32 RecordAhead();
/// exp-shadow-scene (live /test_delay?flip_in_turn=1, TLG_FLIP_IN_TURN; 0 off, the default): the engine's thread does not wait at the flip until the frame is on the queue; the
/// recording thread that puts it there takes the picture right behind it (render_core/release.h InTurn)
[[nodiscard]] bool FlipInTurn();
/// exp-shadow-scene (live /test_delay?narrow_barriers=1, TLG_NARROW_BARRIERS; 0 off, the default): a barrier between dispatches serves dispatches and copies only; draws get
/// their own when they need one (render_core/hazards.h)
[[nodiscard]] bool NarrowBarriers();
/// exp-shadow-scene (live /test_delay?query_lane=0/1; off at every start). It takes effect only with TLG_QUERY_LANE=1 at the start (which makes the second queue and does
/// nothing else) and after /query_lane?selftest=1 passed in this run: the game's physics queries (its asynchronous compute queue 1) run on a
/// compute queue of their own beside the frame, as on the console, and wait only for work that touched their memory (render_core/side_lane.h)
u32 AsyncLane(); ///< the game's async compute on a queue of its own
bool LaneFirst(); ///< the physics question in front of the picture in one hand-over to the driver
[[nodiscard]] bool QueryLane();
/// C3: a pre-recorded segment ends at this many draws (/test_delay?seg_cap=N; 0: the submission split's 512)
[[nodiscard]] u32 SegCap();
/// C3 kill experiment (/test_delay?seg_barrier_off=1, test only): pre-recorded segments start without the full barrier
[[nodiscard]] bool SegBarrierOff();
/// Frozen-input equivalence test (/test_delay?extra_frames=1&freeze_sim=1, test only): the extra-frame loop renders the last tick again and again, its camera
/// not extrapolated, and ignores the game's next request (the game waits on it: the simulation stands still) until freeze_sim=0
[[nodiscard]] bool FreezeSim();
[[nodiscard]] bool NoSignalCut();
[[nodiscard]] bool FurEarly();
/// The G-buffer worker pass split in two chunks for both pass workers (TLG_VKB_PAR_GSPLIT, default 1; /test_delay?gsplit=0|1 for the A/B)
[[nodiscard]] bool GSplit();
/// How many chunks a split G-buffer pass gets (TLG_VKB_PAR_GCHUNKS, default 2; /test_delay?gchunks=N; capped by the pass workers)
[[nodiscard]] u32 GChunks();
/// Extra frames test (/test_delay?xshots=N): the next N extra presents and N game presents each saved as a screenshot (user/screenshots/xshot_extra_K.png,
/// xshot_real_K.png); called on the present thread right before a present, returns the path when this present is one of them
[[nodiscard]] std::string XShotPath(bool extra);
/// Extra frames census (/test_delay?xcensus=1): draws and dispatches per program (XtickTag) counted per image kind, the tick's real image (0) vs
/// the extra frames (1); kind -1 outside RenderScene
void XCensusKind(int kind);
void XCensusNote(u64 key); ///< a marker counted like a program (key in the program column) ///< 0 skip S10 in extra frames, 1 run it whole, 2 run it without the simulation dispatches
[[nodiscard]] u64 OwnJobTag();              ///< at Enqueue (capture thread): generation | scene << 63
[[nodiscard]] u64 OwnJobProgram();          ///< at Enqueue: the program of the call (XtickTag)
void OwnUse(u64 handle, u64 begin, u64 end, bool write, u64 tag, u64 program); ///< recording thread, per use              ///< the program the next reads on this thread belong to (compute: its pgm hash), 0 = none    ///< a pass worker runs a pass of generation `gen` ///< the pass of the draws captured next on this thread (its depth / first colour target): the census per pass
[[nodiscard]] bool TwinCensusOn();
[[nodiscard]] u32 TwinImageNow(); ///< 0 / 1 inside the twin's images, ~0u outside (this thread's override first)
void TwinImageThread(bool on, u32 image); ///< a pass worker runs a pass handed over by `image` (it may outlive that image)

} // namespace Core::TestDelay
