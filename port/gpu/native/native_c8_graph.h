// SPDX-License-Identifier: GPL-2.0-or-later
// C8 revision 3 (native plan/c8-native-render-frontend.md §2, native plan/c8/c8t-rev3-interfaces.md §3, owner G): graph-controlled recording of one
// planned unit (milestone S1: a spotlight atlas view). Default off: TLG_C8_SPOT_VIEW=1.
//
//   Declare  the unit's ordered steps (draws, plus optional non-draw ops such as the slot clear) and every access it makes, before any recording. Edges come
//            from the accesses: same resource and generation, overlapping range (buffer bytes) or rectangle (image sub-rectangles: atlas slots do not
//            serialize on the whole image), at least one side writing. The existing tracker's verdict (Coord::Footprint + Coord::DependsOn, images whole)
//            is computed beside it for every pair, so the edges the rectangles remove are counted (c8b §9 census) and any edge only the native side sees
//            is flagged. A stale load epoch, an older or repeated version of the same view/slot, a missing input or a stale generation is refused.
//   Ready    every earlier unit it depends on has committed its work into the stream (stream order is GPU order on the graphics queue) and every
//            external prerequisite (Signal) has happened. A prerequisite that failed or was cancelled cancels its dependents before they start.
//   Assign   the worker is chosen when the unit becomes ready, before recording (least loaded, then lowest id); Record on another worker is refused.
//   Record   preflight of the whole unit with no side effect (CanDrawNative for each draw, each op's check, generations, declared-access audit), then
//            the steps in order through DrawNativeEx into the stream's private stage (Stream::StageBegin: every job the unit makes is kept on this thread).
//            All Recorded: the stage is committed at ONE stream position (Stream::StageCommit) -> Committed. Any drop or late rejection: the stage is
//            discarded (nothing reached the stream; ring pins released, layout transitions kept) -> FailedClean, the caller runs its fallback once.
//            Without a stage (TLG_VKB_RECORDER=0, or a nested stage) the old rule holds: a failure after a partial commit is Partial (never replayed,
//            tail not issued and reported).
//   Block    the path is blocked (later Declares refused, their fallback chosen before they start) only for real failures (DropClass::Failure): at once
//            after an unstaged Partial, or after BlockAfter consecutive staged FailedClean units. Tolerated drops (an image the backend does not know yet,
//            which the captured path skips too: typical after a load) and injected test drops fail their own unit only.
//   Retire   a committed unit's input (the shared_ptr) and its staged descriptions are released only once the GPU passed the fence of the game submit
//            that carried its work: the fence is the stream's LastValue() sampled once the flip count is FenceFlips past the commit (issue 74 releases
//            graphics work at the game's SubmitAndFlip), then CompletedValue() >= fence. The stream's own D24 ring pins are never touched.
//            Fence probe (staged units; TLG_C8_FENCE_PROBE=0 off): the last job of the stage records the timeline value its command buffer actually goes
//            out with (RecordingValueOrTicket, resolved through ResolveValue). Release then needs CompletedValue() >= max(fence, actual), and the report
//            gives the measured lags (flips until the value was known, until it completed) and fence_short (the 2-flip fence was below the actual value).
//
// Existing submission guards stay (issue 74 queue scope inside DrawNativeEx, SR2, same-frame queries, D24). The graph only logs where native readiness
// would have released the work earlier than the game's submit did (rev. 3 §5 comparison: would_release_early).
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"
#include "native/native_vkb_graphics.h"
#include "native/native_c8_view.h"

namespace Core::C8::Graph {

/// TLG_C8_SPOT_VIEW=1 (default off)
[[nodiscard]] bool On();

struct Rect {
    u32 x{}, y{}, w{}, h{}; ///< w or h 0: no rectangle (the whole resource, or a byte range)
};
/// One declared read or write of the unit (mirrors Core::C8::View::Access). For a resource a DrawDesc names (targets, views, buffers, the index view,
/// indirect arguments, an engine constant buffer) resource_id is its ObjectRef::id (the engine id, + 0x10): the preflight audit matches on it.
struct Access {
    u64 resource_id{};
    u64 generation{};
    u64 offset{}, size{}; ///< buffers: [offset, offset + size); size 0 or ~0: to the end
    Rect rect{};          ///< images: the sub-rectangle (mips and layers are not modelled: one per resource id)
    bool write{};
    u32 stage{};
};
struct Version {
    u64 load_epoch{}, frame{}, seq{};
};
/// A non-draw step of the unit (the slot's clear or load, depth finalization): `check` has no side effect and runs in the preflight; `run` is irreversible
struct Op {
    const char* name{"op"};
    std::function<bool(std::string& why)> check;
    std::function<Vkb::Graphics::DrawResult()> run;
};
struct Unit {
    Version version{};
    u32 view{}, slot{};
    std::vector<Op> pre;                          ///< before the draws (in order)
    std::vector<Vkb::Graphics::DrawDesc> draws;   ///< in the order the view requires
    std::vector<Vkb::Graphics::Site> sites;       ///< one per draw, or one for all (empty: Site{})
    std::vector<Op> post;                         ///< after the draws
    std::vector<Access> accesses;                 ///< every read and write of the whole unit
    std::vector<u64> waits;                       ///< external prerequisites (shared atlas ops), by the key their producer Signals
    u64 published_ns{};                           ///< when its input was published (trace)
    bool hold{};                                  ///< true: kept after commit until Retire (a later reader of the input); false: retired at commit
    bool audit_index{};                           ///< r3.2 A: the slot-0 spotlight unit (DeclareView, slot 0): TLG_C8_AUDIT_INDEX may apply to its audit
};
struct Ticket {
    u64 id{};
    explicit operator bool() const {
        return id != 0;
    }
};
using WorkerId = u32;
constexpr WorkerId NoWorker = ~0u;

enum class Refusal : u8 { None, Off, Blocked, NoInput, StaleEpoch, StaleVersion, StaleGeneration, Empty, Capacity, Count };
[[nodiscard]] const char* RefusalName(Refusal r);
/// r3.2 A: the declaration audit's membership predicate. A read needs any access with that id; a write needs one with write permission. Id 0 is not
/// checkable (true). Linear: the original scan. Indexed: lower_bound on an array certified nondecreasing by resource id (the caller certifies it).
[[nodiscard]] bool DeclaredLinear(const std::vector<Access>& a, u64 id, bool write);
[[nodiscard]] bool DeclaredIndexed(const std::vector<Access>& a, u64 id, bool write);
[[nodiscard]] bool AccessesSortedById(const std::vector<Access>& a);
/// Declares a unit; Ticket{} when refused (`why`). The input is kept alive until retirement.
Ticket Declare(std::shared_ptr<const void> input, Unit&& unit, Refusal* why = nullptr);
/// P's types (native_c8_view.h: SpotViewInput, ViewPlan with version / view / slot / draws[i].desc / accesses[i] {resource_id, generation, offset, size,
/// rect {x, y, w, h}, write, stage}) without a header dependency. atlas_load / depth_store are not draws: give them as `pre` / `post` ops.
template <class Input, class Plan>
Ticket DeclareView(std::shared_ptr<const Input> input, Plan&& plan, Vkb::Graphics::Site site, std::vector<Op> pre = {}, std::vector<Op> post = {},
                   std::vector<u64> waits = {}, u64 published_ns = 0, Refusal* why = nullptr) {
    Unit u;
    u.version = Version{plan.version.load_epoch, plan.version.frame, plan.version.seq};
    u.view = plan.view, u.slot = plan.slot;
    u.audit_index = plan.slot == 0; // (DeclareView's only caller is the spot view: slot 0 is the identified slot-0 spotlight unit)
    u.pre = std::move(pre), u.post = std::move(post), u.waits = std::move(waits), u.published_ns = published_ns;
    u.draws.reserve(plan.draws.size());
    for (auto& d : plan.draws) {
        u.draws.push_back(std::move(d.desc));
    }
    u.sites.push_back(site);
    u.accesses.reserve(plan.accesses.size());
    for (const auto& a : plan.accesses) {
        u.accesses.push_back(Access{a.resource_id, a.generation, a.offset, a.size, Rect{a.rect.x, a.rect.y, a.rect.w, a.rect.h}, a.write, a.stage});
    }
    return Declare(std::static_pointer_cast<const void>(std::move(input)), std::move(u), why);
}

/// Its prerequisites are met (no side effect beyond assigning a worker and cancelling it when a prerequisite failed)
[[nodiscard]] bool Ready(Ticket t);
/// The worker chosen for it (chosen now if it is ready and has none); NoWorker: not ready or finished
WorkerId Assign(Ticket t);
/// The oldest ready unit assigned (or assignable) to `w`; Ticket{} when none
Ticket Next(WorkerId w);

enum class RecordStatus : u8 { NotReady, WrongWorker, Cancelled, Refused, FailedClean, Partial, Committed, Count };
[[nodiscard]] const char* StatusName(RecordStatus s);
struct RecordResult {
    RecordStatus status{RecordStatus::NotReady};
    u32 steps{};     ///< ops + draws of the unit
    u32 recorded{};  ///< steps whose outcome was Recorded
    u32 failed_at{}; ///< the failing step (valid for FailedClean / Partial / Refused)
    u32 tail_omitted{};
    u32 discarded{};      ///< staged: steps that were Recorded into the stage and then discarded with it (nothing reached the stream)
    u32 committed_jobs{}; ///< staged and committed: the stream jobs put at one position (draw jobs, batches, the fence probe)
    bool split{};         ///< staged, but a placeholder bypassed the stage (not one position; counted, must not happen)
    Vkb::Graphics::DrawResult failure{}; ///< the failing step's result
    std::string reason;
    bool fallback{};  ///< the caller runs its fallback for the whole unit, once (nothing of the unit reached the stream)
    [[nodiscard]] bool Success() const {
        return status == RecordStatus::Committed;
    }
};
/// Preflight, record, then commit or fail closed (see the file comment). Only the assigned worker may record it; a unit is recorded at most once.
RecordResult Record(Ticket t, WorkerId w);

/// An external prerequisite happened (in stream order, on the thread that enqueued it)
void Signal(u64 key);
/// The owner is done with a `hold` unit (or gives up an unstarted one: cancelled). Released once its GPU work completed.
void Retire(Ticket t);
/// Releases what the GPU finished; returns how many units were released. Called by Declare / Record / Retire too.
u32 Poll();
/// An unstarted unit is cancelled (its fallback runs); a recording one is cancelled only before its first step
void Cancel(Ticket t);
/// Reload: units of other load epochs that have not started are cancelled; later declarations must carry this epoch (0: not checked)
void SetLoadEpoch(u64 epoch);
/// Resize: every unstarted unit is cancelled (its plan names the old targets)
void OnResize();
/// Teardown: every unstarted unit is cancelled, everything the GPU finished released; returns the units still held (call again after the device idles)
u32 Teardown();
/// r3g5 H4 callers: OnResize at the engine's main target re-creation (native_render_frame.cpp ViewScan, the resolution setting changed; before the targets
/// are released), Teardown at the orderly exit (shim/tlggpu.cpp tlggpu_flush_cache: window close, the quit fallback, LoadExec after a quit). Both only
/// with TLG_C8_SPOT_VIEW=1.
/// Test hook (/c8_resize, registered with /c8_bench): `?engine=1` (default) asks the view scan to re-create the main targets once at the current resolution
/// (the engine's own ReleaseTargets + CreateMainTargets, as a resolution change does; OnResize first); `?engine=0` only calls OnResize now.
void RequestResize(bool engine);
/// (the view scan, render thread) an engine resize request is taken once
[[nodiscard]] bool TakeResizeRequest();
[[nodiscard]] u64 ResizeRequests();
/// The path is blocked after a partial commit (fail closed) until this
void Unblock();
[[nodiscard]] bool Blocked();

/// Test seams (the self-test's fakes; null members: the real backend)
struct Backend {
    bool (*can_draw)(const Vkb::Graphics::DrawDesc&, Vkb::Graphics::NativeWhy*){};
    Vkb::Graphics::DrawResult (*draw)(const Vkb::Graphics::DrawDesc&, const Vkb::Graphics::Site&){};
    u64 (*frame)(){};      ///< Coord::CurrentFrame (flips)
    u64 (*last_value)(){}; ///< Stream::LastValue
    u64 (*completed)(){};  ///< Stream::CompletedValue
    bool (*generation_current)(const Access&){}; ///< null: generations are not checked against a live table
    /// Private staging (Stream::StageBegin / StageCommit / StageDiscard; Graphics::FlushBatch). A fake backend without stage_begin records unstaged.
    bool (*stage_begin)(){};
    u32 (*stage_commit)(bool* split){}; ///< returns the jobs committed; `split`: not one stream position
    u32 (*stage_discard)(){};
    void (*flush_batch)(){};
    /// Fence probe: enqueue (into the open stage) a job that stores the timeline value (or ticket) its recording goes out with into *slot
    void (*probe)(std::shared_ptr<std::atomic<u64>> slot){};
    u64 (*resolve)(u64 value_or_ticket){}; ///< Stream::ResolveValue (~0: not known yet)
    /// rev. 3 §5 evidence (Stream::GameReleaseSeq / GameReleaseAfter / GpuSubmitNs for the graphics queue); null: not logged
    u64 (*release_seq)(){};
    bool (*release_after)(u64 seq, u64& ns, bool& deferred){};
    bool (*gpu_submit_ns)(u64 value, u64& ns){};
};
/// Fault injection (TLG_C8_INJECT_FAIL=first|middle|last): 0 off, 1 the first draw, 2 the middle draw (n / 2), 3 the last draw fails as a drop
void SetInjectFail(u32 where);
/// The generation check for the live backend (main: the engine object table); null: not checked
void SetGenerationCheck(bool (*current)(const Access&));
void SetWorkers(u32 n);
/// (P, r3p6) The workers' load outside this graph (live: the par queue's busy worker and tasks routed to it), added to the graph's own count when a worker
/// is chosen; with it, ties rotate instead of going to the lowest id. Null (the default and the self-test): this graph's units only, lowest id on ties.
/// Called under the graph's lock: must not call back into the graph.
void SetWorkerLoad(u32 (*load)(WorkerId));

/// /coord-style report: counters, the edge census, the rev. 3 §5 release comparison and the last units' traces
[[nodiscard]] nlohmann::json Report();
/// The per-ticket trace block (publication -> declaration -> readiness -> assignment -> first recording -> commit -> submit -> retirement), text
[[nodiscard]] std::string TraceBlock();
/// /c8_graph_selftest: an isolated instance with fake draws and a fake clock (readiness, sub-rectangles, worker choice, injection first / middle / last,
/// two workers where one fails, retirement after GPU completion, cancellation, reload, resize, teardown, bounds). Text report; first line PASS or FAIL.
[[nodiscard]] std::string SelfTest();

} // namespace Core::C8::Graph

/// r3g5 H1: the backend's own engine-object reads on the native record path, counted under the existing guard (View::NoGuestReadScope / NoteGuestRead).
/// Producer: the thread inside the guard (the unit's builder / recorder: CheckDescNative, CanDrawNativeLocked, NativeLookup, DrawNativeExImpl ->
/// DecodeFromDesc / Submit, DescribeNative and the object helpers they call). Jobs: a job enqueued inside the guard is tagged (Stream::Job::c8_guard);
/// its Prepare (resolver) and Run (resolver or recording thread) open a non-global counting scope there. Every read also goes through
/// View::NoteGuestRead (the per-thread count; the producer's reach the process counter, the jobs' do not). Outside a scope a note is one thread-local
/// test. `Reader` *Call entries count calls into readers that are not instrumented inside (native_draw.cpp, the shader translator): each is >= 1 read.
namespace Core::C8::Reads {
enum class Site : u8 { Other, CheckDesc, CanDraw, Lookup, DrawEx, Decode, Variant, Submit, Bind, Row, Lean, Describe, JobPrepare, JobRun, Resolve, Count };
enum class Reader : u8 {
    GraphicsRd,      ///< native_vkb_graphics.cpp Rd<T>: context, shader, view, resource, buffer, layout, blend/raster/depth objects
    GraphicsRaw,     ///< raw guest pointers in native_vkb_graphics.cpp (the vertex fetch table word, the constant data window)
    ObjectsBuffer,   ///< native_vkb_objects.cpp BufferOfObject: the buffer object's id, memory and bytes
    ObjectsVsharp,   ///< native_vkb_objects.cpp ViewRange: the view's and the buffer's V# words (engine-written descriptor words)
    ObjectsSampler,  ///< native_vkb_objects.cpp SamplerFor / SamplerForLookup: the sampler object's id and fields
    DrawHelperCall,  ///< a call into a native_draw.cpp reader (FetchObjectOf/For, FixedStateOf, BuildUserLayout(From), VertexElementOf/From, UsedSlotsOf)
    ObjectClassCall, ///< a call to Util::ObjectClass (the bound object's class words, variant key)
    ShaderCodeCall,  ///< a shader program's code read for translation (variant creation)
    Count
};
enum class Role : u8 { Producer, JobPrepare, JobRun, Count };
struct ThreadState {
    Site site{Site::Other};
    Role role{Role::Producer};
};
inline thread_local ThreadState t_read{};
void NoteSlow(u64 address, Reader reader);
inline void Note(u64 address, Reader reader) {
    if (View::GuestReadsForbidden()) [[unlikely]] {
        NoteSlow(address, reader);
    }
}
/// The native path function the reads below it belong to (restored at scope end)
struct SiteScope {
    explicit SiteScope(Site s) : prev(t_read.site) {
        t_read.site = s;
    }
    ~SiteScope() {
        t_read.site = prev;
    }
    SiteScope(const SiteScope&) = delete;
    SiteScope& operator=(const SiteScope&) = delete;
    Site prev;
};
/// A tagged job's Prepare / Run: a counting scope that does not reach the producer counter (no-op for an untagged job)
class JobScope {
public:
    JobScope(bool tagged, Role role);
    ~JobScope();
    JobScope(const JobScope&) = delete;
    JobScope& operator=(const JobScope&) = delete;

private:
    std::optional<View::NoGuestReadScope> guard_;
    ThreadState prev_{};
};
void NoteJobTagged();
[[nodiscard]] nlohmann::json Report();
} // namespace Core::C8::Reads

/// C8 rev. 3 §4 benchmark block (/c8_bench): what actually ran on the measured path, read once per window outside the timing (cumulative; the harness takes
/// before/after differences). Always on (a few steady-clock reads per unit); no switch of its own.
namespace Core::C8::Bench {
enum class Phase : u8 {
    KickScan,      ///< render thread, ParKick: the spot view's scan (P)
    KickPublish,   ///< render thread, ParKick: PublishSpot (P)
    KickBuild,     ///< render thread, ParKick: BuildSpotPlan (P)
    KickDeclare,   ///< render thread, ParKick: Graph::Declare (P)
    Preflight,     ///< worker: the graph's preflight of a unit
    Record,        ///< worker: the unit's steps (DrawNativeEx into the stage)
    Commit,        ///< worker: flush + probe + StageCommit
    // r3g7: inside a unit (Graphics::UnitValidation open), per native draw: where the worker's time goes (sub-phases of Preflight / Record)
    PreflightCanDraw, ///< the per-draw backend preflight (CanDrawNative; 0 with the merged preflight)
    DrawLookup,       ///< DrawNativeEx: CanDrawNativeLocked (checks, freshness, variant key and find; the mutex wait apart)
    DrawDecode,       ///< DrawNativeEx: DecodeFromDesc
    DrawSubmit,       ///< DrawNativeEx: Submit (BindStage included)
    DrawBind,         ///< Submit's BindStage calls (part of DrawSubmit)
    DrawLock,         ///< DrawNativeEx: the graphics mutex wait
    // r3g11: PortResolver::Resolve, per description
    ResolveVariant,   ///< the description's checks and its variant (CheckDescNative with the unit memo, the per-thread variant cache; the mutex on a miss)
    ResolveCopy,      ///< the object copies (the process-wide object cache: validated, or copied when new or changed)
    ResolveRest,      ///< flat layouts, input elements, the PortDraw
    PreflightAudit,   ///< r3.2 A: the whole declared-access audit loop of a unit's preflight (sortedness check included)
    Count
};
void Add(Phase p, u64 ns);
/// RAII timer for one phase
struct Scope {
    explicit Scope(Phase p);
    ~Scope();
    Phase phase;
    u64 t0;
};
/// Another module's compact section (name: static storage; called at each /c8_bench read)
void AddSection(const char* name, nlohmann::json (*fn)());
void RegisterEndpoint();
[[nodiscard]] nlohmann::json Report();
} // namespace Core::C8::Bench
