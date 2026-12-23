// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include <initializer_list>

#include <array>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <atomic>
#include <vector>
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_common.h"

namespace VkbVulkan {
class Instance;
}

/// V3b of the engine-to-Vulkan backend: the frame's command stream. The engine's work calls record into one command buffer (in the order the game makes them); a graphics submit
/// submits it to the graphics queue with the next value of our timeline. What must wait for the GPU (the queue's fences and interrupts, the flip) runs on the submitting thread
/// once the timeline has passed the frame's value.
namespace Core::Vkb {
/// Issue 74: the game queue of the jobs this thread makes now (native_vkb.h: QueueScope)
[[nodiscard]] u8 CurrentQueue();
} // namespace Core::Vkb

namespace Core::Vkb::Stream {

void Init(const VkbVulkan::Instance& instance);
[[nodiscard]] bool Ready();

/// What a recording does, for the GPU time per kind of work (diagnostic: a timestamp where the kind changes)
enum class Work : u8 { Draw, Dispatch, Copy, Clear, Other, Upload, CopyBuffer, CopyGds, Fill, UploadInitial, UploadCpuWritten, Count };
/// R5 itemized copies: Copy = the engine's texture copies, CopyBuffer / CopyGds / Fill = its buffer copies, GDS reads and pattern fills; Upload = our device copy at a static
/// buffer's first bind, UploadInitial = a new buffer's initial data, UploadCpuWritten = the Unmap / UpdateSubresource copies.
/// The bytes each kind moves (CPU side, counted where the job is made).
void NoteBytes(Work work, u64 bytes); ///< Upload (R5 meter): our own copies of engine data into our buffers (first bind, initial data, Unmap / UpdateSubresource)

/// V4g: an image's move to the general layout, decided where the engine's call is resolved and recorded in front of the next job of that thread
struct Transition {
    vk::Image image{};
    vk::ImageLayout old_layout{};
    vk::ImageAspectFlags aspect{};
};
void PendTransition(vk::Image image, vk::ImageLayout old_layout, vk::ImageAspectFlags aspect);

struct Use;
/// COORD-1212-bazzite C5c: where a job publishes its uses (Job::Publish)
struct UseSink {
    virtual void Add(const Use& use) = 0;
};
/// V4d: what a command reads or writes, for the barriers: a range of a buffer, or a whole image (by handle)
struct Use {
    u64 handle{};
    u64 begin{}, end{};
    bool write{};
    bool image{}; ///< COORD-1212-bazzite C5b: the handle is an image (ownership transfers must never treat it as a buffer)
};
[[nodiscard]] inline Use BufferUse(vk::Buffer buffer, u64 offset, u64 size, bool write) {
    return {reinterpret_cast<u64>(static_cast<VkBuffer>(buffer)), offset, size == VK_WHOLE_SIZE ? ~0ull : offset + size, write};
}
[[nodiscard]] inline Use ImageUse(vk::Image image, bool write) {
    return {reinterpret_cast<u64>(static_cast<VkImage>(image)), 0, ~0ull, write, true};
}
/// V4g: the recording thread. An engine call is resolved where it is made (its engine state read, our objects found) into a job; the job's Vulkan commands are recorded on
/// our recording thread, in the order the jobs were made (the stream lock held, the command buffer begun; a job that is not a draw ends an open pass). An unlocked job (a submit)
/// runs without the lock and gets no command buffer. `TLG_VKB_RECORDER=0` (or `TLG_VKB_OVERLAP=0`) runs every job at once on the calling thread.
/// COORD-1212-bazzite C6a (D24): the host ring sections (1 MiB each, a bit each) whose data an owner (a job until it is recorded, then the recording until its
/// submission) still needs. A section is reused only once no owner pins it and the value its owners were submitted with is done. Released (unpinned) when an
/// owner goes away without its data having been recorded; handed to the current recording when that happens during recording.
struct RingPins {
    u64 mask{};
    u64 guest{}; ///< C8 guest ring (TLG_C8_GUEST_RING=1): its sections the owner's work reads by address (resolved into the port's guest-addressable ring)
    RingPins() = default;
    RingPins(const RingPins&) = delete;
    RingPins& operator=(const RingPins&) = delete;
    ~RingPins();
};
struct Job {
    virtual ~Job() = default;
    RingPins ring_pins; ///< D24: the host ring data it was made with (texture uploads), until it is recorded
    virtual void Run(vk::CommandBuffer cmd) = 0;
    /// R4a (note 65): run in stream order on the resolver before the job goes to a recording thread (a draw's late buffers)
    virtual void Prepare() {}
    /// COORD-1212-bazzite C5c: publishes everything its recording will touch (after Prepare, before recording) into `sink`; false: it cannot (then it is an
    /// ordering boundary). Default: what its producer declared (`declared`). Draws and draw batches publish their own resolved uses (no copy). Only with
    /// /coord?declare=1. The stream adds the buffer copies Prepare put in front of it (copies_first). Audited per value against the recording.
    virtual bool Publish(UseSink& sink) const;
    /// COORD-1212-bazzite C5g: its logical recording workload (Coord::Graph::Pass: 0 shadow, 1 G-buffer, 2 compute, 3 other). Draws and batches from their pass.
    [[nodiscard]] virtual u8 PassKind() const {
        return work == Work::Dispatch || work == Work::CopyGds ? 2 : 3;
    }
    /// C6b (D19): a draw's pass shape (colour targets << 1 | depth), 0xffff outside a pass
    [[nodiscard]] virtual u16 PassShape() const {
        return 0xffff;
    }
    Work work{Work::Other};
    bool locked{true};
    s8 query{}; ///< R4a: +1 opens an occlusion query, -1 ends it (our splits never cut a submission inside one; an engine submit inside one carries it on, D4-10)
    u64 query_address{}; ///< D4-10: the query's block (for the continuation in the next submission)
    u32 weight{1}; ///< G2: the jobs it stands for in the submission split (a batch: its draws)
    bool splice{false}; ///< P1 (parallel passes): a Splice placeholder (the resolver waits for its jobs and handles them in its place)
    /// issue 74: the game queue the job belongs to: the one of the hook it is made in (Core::Vkb::CurrentQueue(); a draw batch: its first draw's). 0xff NoQueue: none.
    /// Uploads and unlocked jobs are set to NoQueue where they are enqueued.
    u8 queue{Core::Vkb::CurrentQueue()};
    u8 mark{}; ///< issue 74: 0 work; 1 the queue signals a label here, 2 the queue waits for a label here (NoteSignal / NoteWait: no GPU work)
    std::vector<Transition> transitions;
    /// issue 111: buffer copies its Prepare asked for (CopyInStream): recorded in the stream in front of the job
    struct Copy {
        vk::Buffer source{}; ///< none: the destination is filled with zeros
        u64 source_offset{};
        vk::Buffer destination{};
        u64 bytes{};
    };
    std::vector<Copy> copies_first;
    std::atomic<Job*> queue_next{nullptr}; ///< note 60: the lock-free hand-over queue's link
    u64 census_tag{0}, census_program{0}; ///< decoupling stage 2 owner-2 census (/test_delay?own=1): generation | scene, program
    u8 g0_class{0xff}; ///< G0 census (TLG_G0_CENSUS=1): the pass class of the draw it was made for (0xff: none)
    u32 coord_id{0};   ///< COORD-1212 trace (armed /coord_trace): the job's id (0: not traced)
    bool no_prerecord{false}; ///< COORD-1212 C3: never recorded ahead of its release (its recording reads the submission's timeline value: readbacks, AA, dumps)
    u8 slack{};               ///< a dispatch that is worth a queue of its own beside the picture (SlackNext): 1 its readers come late, 2 early in the next frame
    bool order_only{false};   ///< exp-shadow-scene: no_prerecord by policy alone: its recording does not read that value and nobody waits for it by it
    u8 native{};              ///< exp-shadow-scene: a native pass (1 the shadow slot, 2 the G-buffer): its inputs are its own from the moment it is made
    bool token{false};        ///< COORD-1212 C3: a held job's stand-in whose real job is recorded ahead (resolver internal)
    bool c8_guard{false};     ///< C8 rev3 r3g5 H1: enqueued inside a guarded unit (View::NoGuestReadScope): its Prepare / Run count guest reads (Reads::JobScope)
    u32 coord_frame{0};       ///< COORD-1212-bazzite C4: the frame (flips so far) it was made in; with queue, its batch and coord_index its stable identity
    u32 coord_index{0};       ///< C4: its place in its batch (a pre-recorded segment)
    /// COORD-1212-bazzite C5a: the uses its producer published before it is recorded (null: not declared; observed while recording only). image: begin/end ~0.
    std::unique_ptr<std::vector<Use>> declared;
    std::unique_ptr<std::vector<bool>> declared_image; ///< C5a: per declared use, an image
    /// C5a: its producer authorized it earlier than the game's submit of its queue (proved its inputs final); honoured only with /coord?sched=2
    bool producer_authorized{false};
};
/// A2 (note 46; TLG_VKB_JOB_POOL, default on, =0 off): the memory of jobs of one size is reused (a job is made on the engine's thread and freed on the recording thread,
/// thousands a frame; each was a heap block of several KB)
bool JobPoolOn();
/// note 60: changes whenever the recorder begins a command buffer (the draw state cache is per recording)
u64 RecordingGeneration();
template <size_t Size>
struct JobBlocks {
    static inline std::atomic_flag lock = ATOMIC_FLAG_INIT;
    static inline std::vector<void*> free_blocks;
    static void* Get() {
        if (JobPoolOn()) {
            void* p = nullptr;
            while (lock.test_and_set(std::memory_order_acquire)) {
            }
            if (!free_blocks.empty()) {
                p = free_blocks.back();
                free_blocks.pop_back();
            }
            lock.clear(std::memory_order_release);
            if (p != nullptr) {
                return p;
            }
        }
        return ::operator new(Size);
    }
    static void Put(void* p) {
        if (JobPoolOn()) {
            while (lock.test_and_set(std::memory_order_acquire)) {
            }
            const bool kept = free_blocks.size() < 16384;
            if (kept) {
                free_blocks.push_back(p);
            }
            lock.clear(std::memory_order_release);
            if (kept) {
                return;
            }
        }
        ::operator delete(p);
    }
};
template <class F>
struct FnJob final : Job {
    explicit FnJob(F&& f_) : f(std::move(f_)) {}
    static void* operator new(size_t) {
        return JobBlocks<sizeof(FnJob)>::Get();
    }
    static void operator delete(void* p) {
        JobBlocks<sizeof(FnJob)>::Put(p);
    }
    void Run(vk::CommandBuffer cmd) override {
        f(cmd);
    }
    F f;
};
void Enqueue(std::unique_ptr<Job> job);
/// P1 (parallel passes, TLG_VKB_PAR_ZPASS): a placeholder the engine's thread puts into the stream where a pass belongs; another thread makes the pass's jobs into it
/// (SinkTo), then Close. The resolver waits at the placeholder until it is closed and handles its jobs there, so the GPU order stays the API order.
struct Splice final : Job {
    Splice() {
        splice = true;
    }
    void Run(vk::CommandBuffer) override {}
    std::mutex m;
    std::vector<std::unique_ptr<Job>> jobs; ///< (under m) the filling thread appends; the resolver takes them in order as they come (P2: streamed, not at Close)
    std::atomic<u32> pushed{0};             ///< jobs appended so far (+ (1 << 31) once closed); the resolver waits on it
    std::atomic<u32> closed{0};
    std::atomic<u32> refs{2}; ///< the resolver and the filling thread: the last one done deletes it
    u64 open_serial{};        ///< OrderSerial() when the engine's thread put it into the stream (move census)
    u32 label{0};             ///< census: what the placeholder holds (parallel passes: the view, 15 = a G-buffer chunk), for the wait by label
    // pass trace (TLG_PASS_TRACE=1, capture only): steady-clock ns of each step of this placeholder's life
    u64 t_frame{}, t_open{}, t_pick{}, t_first{}, t_wend{}, t_close{}, t_reach{}, t_leave{}, wait_ns{}, cpu_cycles{};
    u32 q_reach{}, q_leave{}, jobs_total{};
};
bool PassTraceOn();
/// pass trace: the worker took the placeholder's task / finished it (thread cycles it used in between)
void PassTracePick(Splice* splice);
void PassTraceWorkerEnd(Splice* splice);
/// Issue 130 (api-contract.md W5, 2026-11-27): the engine's heap mover (GpuHeap_MoveOneResource / GpuHeap_DropTopMipsOverBudget, on a game worker) copies a resource
/// to new memory and swaps the engine's pointers only once the copy has run on the GPU (on the PS4 the async copy runs ahead of the frame's graphics work). A pass drawn
/// on one of our workers sits in the stream at its placeholder but reads the engine's pointers later, so a draw made after the swap must find the copy done in front
/// of it: while the mover runs, each job it makes goes into the oldest placeholder not yet closed (behind the draws already in it, ahead of every later one), or into
/// the stream when none is open. Nothing waits (a placeholder closing first is skipped). TLG_LEGACY_MOVER_IN_STREAM=1: always the stream (the old order).
bool MoverSinkBegin();
void MoverSinkEnd(bool begun);
bool MoverIntoSplice(); ///< (move census) this thread runs the mover and a placeholder is open
/// Move census (debug, TLG_VKB_MOVE_CENSUS): a serial that orders stream events across threads; the placeholder this thread fills (its open serial, 0: none);
/// placeholders not yet closed
u64 OrderSerial();
u64 SinkOpenSerial();
u32 OpenSplices();
/// Run-ahead placeholders (2026-12-02): a worker pass still being made gets a submission of its own, prepared and recorded by a runner thread, while the
/// resolver goes on with what follows. AheadSeqNow: on the resolver while a runner prepares, the newest runner's number (0: none); RunnerSeq: on a runner, its
/// number (0: not a runner). A device copy the resolver makes while runner N prepares is in a later submission than runner N's: runner N reads in place.
u64 AheadSeqNow();
u64 RunnerSeq();
/// The engine's thread: a new placeholder, enqueued now (the caller's open batch goes first). The pointer stays valid until Close.
Splice* OpenSplice();
/// The filling thread: its jobs go into `splice` (nullptr: into the stream again)
void SinkTo(Splice* splice);
/// The filling thread, after its last job (its open batch flushed): the resolver may handle the placeholder
void CloseSplice(Splice* splice);
/// R3b: called (on the enqueuing thread) before any job is enqueued or a submission is made: the caller's open batch of draws goes first (API order)
void SetBeforeEnqueue(void (*hook)(u32 work)); ///< (`work`: the job's Work kind, ~0u at a submission)
/// R3b: enqueue without calling the hook (the batch itself)
void EnqueueNoHook(std::unique_ptr<Job> job);
template <class F>
void Defer(Work work, F&& f) {
    auto job = std::make_unique<FnJob<std::decay_t<F>>>(std::decay_t<F>(std::forward<F>(f)));
    job->work = work;
    Enqueue(std::move(job));
}
/// C5c: `uses` when declarations are on (/coord?declare=1), else nothing (no allocation)
std::vector<Use> DeclareIf(std::initializer_list<Use> uses);
/// C6 (D5): a job that publishes its uses before recording (they must cover everything its recording touches; audited per value)
template <class F>
void DeferDeclared(Work work, std::vector<Use> declared, F&& f) {
    auto job = std::make_unique<FnJob<std::decay_t<F>>>(std::decay_t<F>(std::forward<F>(f)));
    job->work = work;
    if (!declared.empty()) {
        job->declared = std::make_unique<std::vector<Use>>(std::move(declared));
    }
    Enqueue(std::move(job));
}
/// Issue 111: a job with its own Prepare (run in stream order on the resolver, R4a; not run with the single recorder or without the recording thread)
template <class P, class F>
struct FnPrepJob final : Job {
    FnPrepJob(P&& p_, F&& f_) : p(std::move(p_)), f(std::move(f_)) {}
    static void* operator new(size_t) {
        return JobBlocks<sizeof(FnPrepJob)>::Get();
    }
    static void operator delete(void* ptr) {
        JobBlocks<sizeof(FnPrepJob)>::Put(ptr);
    }
    void Prepare() override {
        p();
    }
    void Run(vk::CommandBuffer cmd) override {
        f(cmd);
    }
    P p;
    F f;
};
template <class P, class F>
void DeferPrepared(Work work, P&& prepare, F&& f) {
    auto job = std::make_unique<FnPrepJob<std::decay_t<P>, std::decay_t<F>>>(std::decay_t<P>(std::forward<P>(prepare)), std::decay_t<F>(std::forward<F>(f)));
    job->work = work;
    Enqueue(std::move(job));
}
/// R4a: a job that begins (+1) or ends (-1) an occlusion query
template <class F>
void DeferQuery(s8 query, u64 address, F&& f) {
    auto job = std::make_unique<FnJob<std::decay_t<F>>>(std::decay_t<F>(std::forward<F>(f)));
    job->work = Work::Other;
    job->query = query;
    job->query_address = address;
    Enqueue(std::move(job));
}
template <class F>
void DeferUnlocked(F&& f) {
    auto job = std::make_unique<FnJob<std::decay_t<F>>>(std::decay_t<F>(std::forward<F>(f)));
    job->locked = false;
    Enqueue(std::move(job));
}
/// Issue 111: a buffer copy that must run in the stream in front of the job being resolved or recorded on our recording side now (a buffer's device copy made at
/// a first bind found there): from a job's Prepare (the resolver) it goes with that job, from a job's Run it is recorded at once. `source` none: zeros.
/// Elsewhere (not on the recording side) it is a job of its own (Defer).
void CopyInStream(vk::Buffer source, u64 source_offset, vk::Buffer destination, u64 bytes);
/// V4h (TLG_VKB_STAGE=1): a range of engine memory a command reads in place (guest memory over the bus) is copied, once per submission, into our device ring by a command
/// buffer that runs in front of the submission's; `buffer` / `offset` then name the copy. Not for a range our GPU work wrote earlier in the same submission. Lock held (a job).
/// False: left in place.
bool StageRead(vk::Buffer& buffer, u64& offset, u64 size);
/// U1 (TLG_VKB_HOIST_UPLOADS, default off while tested): a copy of CPU-written data into one of our buffers, from a job (lock held). When no command of the current
/// command buffer touched `dst` yet, the copy goes into the command buffer that runs in front of it (with the V4h copies, behind its one barrier; the current command
/// buffer's first barrier orders it before everything in it) and true is returned; else false (the caller records it in place, with its hazard check).
bool HoistCopy(vk::Buffer src, u64 src_offset, vk::Buffer dst, u64 dst_offset, u64 size);
/// V4i: our GPU work that writes engine memory in place says so: those ranges stay in place for the rest of the frame (a copy in front of a later submission would
/// miss the write). Lock held (a job). NewFrame: at the engine's graphics submit.
void NoteInPlaceWrite(vk::Buffer buffer, u64 offset, u64 size);
void NewFrame();

/// V5b: occlusion queries. The engine begins and ends counting for a result block (`address`: per counter pair a begin word and an end word, 16 bytes apart, bit 63
/// valid). Begin / End run in jobs (lock held, outside a pass): a Vulkan occlusion query counts the draws in between, in one command buffer (no split while it is open;
/// a submit in between ends it there). The answer (seen or not) is written into the block once the GPU has finished; a block never answered reads "visible".
void FirstAnswer(u64 address, u32 pairs);
void QueryBegin(vk::CommandBuffer cmd, u64 address, bool chained = false);
/// D4-10: ends this recording's open query at a submission's end; its interval goes on in a chained QueryBegin in the next submission
void QueryCut(vk::CommandBuffer cmd);
void QueryEnd(vk::CommandBuffer cmd, u64 address);
/// Writes the answers of the queries the GPU has finished (the recording thread, at a submit)
void PollQueries();

/// Waits until every job made so far has run
void Drain();
[[nodiscard]] bool RecorderOn();
/// True on the recording thread (or wherever jobs run at once)
[[nodiscard]] bool OnRecorder();
/// The value the GPU has passed on our timeline
[[nodiscard]] u64 CompletedValue();
u64 PictureDoneValue(); ///< the same for the graphics queue alone: the game's async compute in front of it may still run on its own queue. Not for lifetimes

/// The stream's command buffer, locked for the caller while it records
struct Recording {
    std::unique_lock<std::mutex> lock;
    vk::CommandBuffer cmd;
};
[[nodiscard]] Recording Record(Work work = Work::Other);
/// V4: the same for a draw: an open render pass stays open (Record ends it: every other command runs outside a pass)
[[nodiscard]] Recording RecordDraw();

/// V4d: before a command is recorded (lock held: the recording's): one full memory barrier when the command touches a range an earlier command wrote since the last barrier,
/// or writes a range one read since then (an open pass ends first); then the command's uses are noted. True: a barrier was recorded.
/// `TLG_LEGACY_VKB_BARRIERS=1` brings back the old rule (a barrier before every command but a draw, and at every pass change).
/// V4h: the barrier waits only for the kinds of GPU work (graphics, compute, transfer) that wrote what the command touches (or read what it writes); `agent` is the command's
/// kind (Current: the job's). `TLG_VKB_FULL_BARRIERS=1`: every barrier waits for all earlier work (V4d).
enum class Agent : u8 { Current = 0, Graphics = 1, Compute = 2, Transfer = 4 };
bool Hazard(vk::CommandBuffer cmd, std::span<const Use> uses, Agent agent = Agent::Current);
/// exp-shadow-scene S9: `seen(handle)` is called on the recording thread for every declared write to one of these buffers or images (`handles` sorted). The check
/// behind the announcements of ContentFacts: a write that was not announced must not stay unseen. Empty: off. One watcher.
void WatchWrites(std::vector<u64> handles, void (*seen)(u64 handle));
// ---- exp-shadow-scene: the query lane (TLG_QUERY_LANE=1 at start; render_core/side_lane.h). The game's submits of its asynchronous compute queue 1 (the physics queries)
// go to a compute queue of their own and wait only for submissions that touched their memory
/// `buffer` shows `bytes` bytes of `memory` from `base` on: said when it is made (two windows can show the same bytes)
void NoteWindow(vk::Buffer buffer, u64 memory, u64 base, u64 bytes);
/// (inside a job's Run) it found nothing to do and recorded nothing: it needs no declaration
void RecordedNothing();
/// (inside a job's Run) an occlusion query is open in this recording
[[nodiscard]] bool InQuery();
/// (inside a job's Run) it recorded something, but only to memory no command of the game and no unit of the query lane can reach: a timer's queries and its own
/// host buffer, a marker of the CPU. Never for a job that reads or writes a buffer of the game
void OwnMemoryOnly();
/// (inside a job's Run) what a job that does its own barriers uses: said to the query lane's watch only, no barrier comes of it
void SayUses(std::span<const Use> uses);
/// `value` is a submission on the lane: waits until it is done there (and not for the graphics queue's work before it) and returns true. False at once: it is not
bool WaitLane(u64 value);
[[nodiscard]] bool OnLane(u64 value);
[[nodiscard]] bool AsyncUsed(); ///< some of the game's async compute went to a queue of its own
/// The lane's newest submission, for GPU work that is submitted beside the stream (the upload batches): it waits for it. False: there is none, or it is done
[[nodiscard]] bool LaneStillRuns(vk::Semaphore& semaphore, u64& value);
/// R5 census TLG_VKB_HAZARD_LOG=1: the shader hash the next Hazard calls belong to (recording thread), for log/vkb_hazards.txt
void SetHazardTag(u64 tag);
/// census (TLG_VKB_OVERLAP_CENSUS=1): the job being recorded is a dispatch of the engine's async compute context
void SetJobAsync(bool async);
/// Lantern waits, exact rule (our change to tabnul's #98): what one lantern particle dispatch writes, read by the CPU from the engine's own emitter records before it
/// runs: the emitter records it processes ([record_begin, record_end), its per-record output) and the particle slots they name (record dword 6; slot 0 left out: the
/// game's own throwaway slot, written by many emitters at once on the console too). `known` false: not readable (the dispatch keeps its wait).
struct LanternFootprint {
    bool known{false};
    u32 record_begin{}, record_end{};
    u32 slot_count{};
    std::array<u32, 16> slots{};
};
/// Set around the Hazard call of a lantern dispatch (null otherwise)
void SetLanternFootprint(const LanternFootprint* footprint);
/// One of the four lantern particle shaders (by program hash)
[[nodiscard]] bool IsLanternShader(u64 hash);
[[nodiscard]] bool LegacyBarriersOn();
inline bool Hazard(vk::CommandBuffer cmd, std::initializer_list<Use> uses, Agent agent = Agent::Current) {
    return Hazard(cmd, std::span<const Use>{uses.begin(), uses.size()}, agent);
}

/// V4: a render pass (dynamic rendering) of our attachments, in the general layout
struct Pass {
    std::array<vk::ImageView, 8> colors{};
    u32 color_count{};
    vk::ImageView depth{};
    bool depth_has_stencil{};
    vk::Extent2D extent{};
    u32 layers{1};
    bool operator==(const Pass&) const = default;
};
/// Makes `pass` the open pass of the recording (lock held): the same pass stays open; another ends the open one and begins, after a barrier when its attachments (`attachments`,
/// written) need one (V4d). Returns true when a new pass began.
bool UsePass(vk::CommandBuffer cmd, const Pass& pass, std::span<const Use> attachments);
/// R5 meter: what a draw in the open pass tests (bits: 1 depth attachment, 2 stencil attachment, 4 depth test, 8 stencil test, 16 depth bounds, 32 depth write), its pixel
/// shader and first color format (lock held, after UsePass). TLG_VKB_PASS_DUMP=1 writes one frame's passes with these to log/vkb_pass_dump.txt.
void NotePassDraw(u32 flags, u64 ps_hash, u32 format, const vk::Viewport& viewport, const vk::Rect2D& scissor);
/// Ends the open pass, if any (lock held): before a barrier or any command that is not a draw
void BreakPass(vk::CommandBuffer cmd);

/// Submits what was recorded since the last submit; returns the timeline value that is reached when it is done (the last value when nothing was recorded).
/// Issue 74: `queue` is the game queue whose submit this is (0 graphics, 1..64 a compute queue): its held jobs are released into the submission first, in stream order;
/// held jobs of other queues stay held (0xff: none released).
u64 Submit(u32 queue = 0xff);
/// Issue 74: the game's submit of `queue` (0 graphics, 1..64 a compute queue). Its held work is released (Submit(queue)); `done` runs with the timeline value after which
/// all of it is done: at once (on this thread), or, while part of it still waits behind another queue's signal the game has not submitted yet (NoteWait), at the later
/// submit that sends the last of it (on that submit's thread). `done`s run in the order of their submits.
void SubmitQueue(u32 queue, std::function<void(u64)> done);
/// Issue 74: the game's GPU waits between its queues, at their place in the stream: `queue`'s work signals `label` (a fence it writes) / waits until `label` is
/// signalled. A held job of a queue behind a wait for a label whose signal is still held stays held until that signal goes (the console's queue stops at the wait).
/// Nothing when TLG_VKB_RELEASE_AT_SUBMIT=0.
void NoteSignal(u32 queue, u64 label);
void NoteWait(u32 queue, u64 label);
/// The last value handed out by Submit
[[nodiscard]] u64 LastValue();
/// R4a: the timeline value the command buffer being recorded on this thread goes out with (inside a job; LastValue() + 1 on the single recorder)
u64 RecordingValue();
/// COORD-1212 C3 (TLG_COORD_PRERECORD=1, off): held work of the game's queues is recorded ahead of the game's submit, submitted only at it.
/// While a held job is recorded ahead its submission's value is not known: RecordingValueOrTicket gives a ticket (a value >= 2^62) that ResolveValue maps to
/// the real value once the work is released (~0 until then). Use it only where the value is a lifetime (compared with CompletedValue through ResolveValue).
[[nodiscard]] bool PrerecordOn();
u64 RecordingValueOrTicket();
[[nodiscard]] u64 ResolveValue(u64 value);
/// The calling engine thread does not wait (Drain) until everything it made is on the queue: `then` runs right behind that work and in front of any later submission, on the
/// thread that submits. False: not possible on this path, the caller waits as before. WaitInTurn: until every `then` asked for has run (for who reads what Drain guaranteed)
[[nodiscard]] bool InTurn(std::function<void()> then);
void WaitInTurn();
/// From a job's recording: `then(value)` with the timeline value the recording goes out with: now when it is known, otherwise (recorded ahead) after the release and
/// before anything of it is submitted. For records that say when a copy is there: until then they say it is not
void WhenValue(std::function<void(u64)> then);
/// Hold an allocation with the current command buffer until its actual
/// completion, including held and partially submitted recordings. Call
/// from Job::Run. An unrecorded Job retains its own cancellation semantics.
void KeepForCommand(std::shared_ptr<const void> owner);
/// The next job this thread enqueues is never recorded ahead (its recording reads the exact timeline value; false: it does not, only its place is kept)
void NoPrerecordNext(bool reads_value = true);
void SlackNext(u8 slack); ///< for the next job this thread makes (Job::slack)
/// Waits until the GPU has passed `value`
void Wait(u64 value);
void WaitFor(u64 value, bool picture_only); ///< picture_only: not for the game's async compute on its own queue (the console's graphics queue does not wait for the others either)

/// A slice of the host ring (mapped, coherent; reused after the frames that use it are done)
struct Slice {
    vk::Buffer buffer{};
    u64 offset{};
    void* data{};
};
[[nodiscard]] Slice HostRing(u64 size, u64 alignment);
/// For prepared jobs that may be enqueued after other work. Attach the
/// allocation directly to that job, independent of the next enqueue.
[[nodiscard]] Slice HostRingFor(RingPins& owner, u64 size, u64 alignment);
/// Scene on the GPU R1: the host ring's buffer (the record-mode row table)
vk::Buffer HostRingBuffer();
/// R3c: changes when the host ring wraps or skips a section (a per-thread chunk taken before is not used further)
u64 HostRingGeneration();
/// C6a (D24): the current owner (the recording on a recording thread, else the next job this thread enqueues) pins the ring sections of a slice of a chunk taken
/// at `generation`; false: the ring moved on since (the chunk must be taken again)
[[nodiscard]] bool PinRing(u64 offset, u64 size, u64 generation);
/// C8 guest ring (native_vkb_objects.h GuestRing): the D24 rule for its sections. A resolution of an address inside the ring pins sections [first, last] on
/// the current owner (the job whose Prepare runs, the recording, else the next job this thread enqueues), released into the value it is submitted with.
void PinGuestRing(u32 first, u32 last);
/// May guest ring section `s` be entered again: nothing pins it and the value its readers were submitted with is done (waited for when it is on the queue;
/// false while it is not on the queue yet)
[[nodiscard]] bool GuestSectionFree(u32 s);
/// Guest ring section `s` is entered (its old data is done with)
void GuestSectionEntered(u32 s);
[[nodiscard]] nlohmann::json GuestPinReport();
/// C8 rev. 3 (native_c8_graph): private staging of one unit's jobs on this thread. Between StageBegin and StageCommit / StageDiscard every job this thread
/// enqueues gets its stream identity as usual (pending ring pins merged into it (D24), pending layout transitions, issue 74 queue tag, coord frame, trace id)
/// and is then kept in a private list instead of entering the stream. StageCommit puts the whole list at ONE stream position: into this thread's placeholder
/// under its lock in one push (a worker pass, P1), else as one pre-filled, already closed placeholder (a Splice the resolver handles in place, job by job,
/// with issue 74 holds per job; never handed to a run-ahead runner, never registered as open, so the heap mover cannot push into it). No other thread's job
/// can land between two of the unit's jobs. StageDiscard destroys the list: each job's ring pins are released by its RingPins (D24: never recorded), and the
/// layout transitions the jobs carried go back to this thread's pending list (they still happen, ahead of the next job). Not available (false) with
/// TLG_VKB_RECORDER=0 (jobs run at once) or when already staging. A placeholder opened while staging (OpenSplice) goes to the stream directly and marks the
/// stage `split` (StageCommit still commits; the graph treats a split stage as not atomic).
[[nodiscard]] bool StageBegin();
[[nodiscard]] bool Staging();
[[nodiscard]] u32 StagedJobs();
/// One draw or dispatch on the expected game queue, still private and unsplit.
/// Resource preparation alone is insufficient. A batch must contain only this draw.
[[nodiscard]] bool StagedCommand(Work expected, u32 queue);
struct StageResult {
    u32 jobs{};
    bool split{};   ///< a placeholder bypassed the stage (the commit is not one position)
    bool into_sink{}; ///< pushed into this thread's open placeholder (else its own closed placeholder)
};
StageResult StageCommit();
u32 StageDiscard(); ///< returns the jobs dropped
[[nodiscard]] nlohmann::json StageReport();
/// C8 rev. 3 §5 (evidence only; nothing here changes a release): the game's releases of its queues (issue 74: SubmitQueue, the graphics queue's at
/// SubmitAndFlip, a compute queue's at its kick) and when submission values reached the GPU queue
struct ReleaseMark {
    u64 seq{};   ///< per queue, 1, 2, ...
    u64 ns{};    ///< steady clock at the game's submit call (the release decision)
    u64 value{}; ///< the timeline value the release handed out
    u32 queue{};
    bool deferred{}; ///< part of the released work still waited behind another queue's label (released later, at that queue's submit)
};
[[nodiscard]] u64 GameReleaseSeq(u32 queue);
/// The first release of `queue` after its release number `seq` still in the ring (the last 256 releases of all queues)
[[nodiscard]] bool GameReleaseAfter(u32 queue, u64 seq, ReleaseMark& out);
/// When the submission carrying `value` went to vkQueueSubmit2 (the first submitted value >= `value` in the last 1024)
[[nodiscard]] bool GpuSubmitNs(u64 value, u64& ns);
/// The GDS stand-in (64 KiB, device local), a 64 KiB zero-initialised buffer for empty buffer slots, and a 1x1 image view in the general layout for empty image slots
[[nodiscard]] vk::Buffer GdsBuffer();
/// Kill-experiment TLG_VKB_HOST_SCRATCH=1 (wrong picture, fps bound only): a 256 MiB zeroed device-local buffer that stands in for every engine buffer read in place
/// (guest memory over the bus); null when the switch is off
[[nodiscard]] vk::Buffer HostScratch();
/// Decoupling stage 2 bound (test only, TLG_VKB_TEST_TICK_COPY_MB=N): once a tick, before the scene, N MB copied between two halves of a device buffer, as a copy
/// per tick of the tick outputs images read would cost (nothing reads the copy)
void TestTickCopy();
constexpr u64 HostScratchBytes = 256ull << 20;
/// Kill-experiment TLG_VKB_HOST_CACHE=1 (fps bound; the data is a snapshot of the first use, stale after): a 2 GiB device-local arena that holds a copy of every engine buffer
/// range read in place; null when the switch is off
[[nodiscard]] vk::Buffer HostCacheArena();
[[nodiscard]] bool HostCacheOn();
constexpr u64 HostCacheBytes = 2048ull << 20;
/// Kill-experiment TLG_VKB_NO_PASS_BARRIER=1: no full barrier when a render pass changes
[[nodiscard]] vk::Buffer NullBuffer();
[[nodiscard]] vk::ImageView NullImageView(bool storage);

/// GPU timestamps (diagnostic): a timestamp written into `cmd` (the recording's, lock held), its index in the current command buffer, or ~0u when there is no room
u32 Stamp(vk::CommandBuffer cmd);
/// exp-shadow-scene (native_gpu_costs.h): the armed level of the current command buffer (0: none), a timestamp that says what ran up to it, and the same said of the last one
[[nodiscard]] u32 Costing();
void CostStamp(vk::CommandBuffer cmd, u8 what, u64 a, u64 b = 0, u32 count = 0);
void CostLabel(u8 what, u64 a, u64 b = 0, u32 count = 0);
/// The bytes under a buffer range when the CPU can see them, else null
[[nodiscard]] const u8* HostBytes(vk::Buffer buffer, u64 offset, u64 size);
/// R5: one timestamp at each submission's start and end only (the default); TLG_VKB_STAMPS=1 adds the per-kind, per-pass and per-dispatch ones
bool StampsLean();
/// The current command buffer's generation (lock held: the recording's)
[[nodiscard]] u64 Generation();
/// The timestamps (nanoseconds) of every submission the GPU has finished since the last call, with its generation
struct Stamps {
    u64 generation{};
    std::vector<u64> ns;
};
[[nodiscard]] std::vector<Stamps> FinishedStamps();

[[nodiscard]] nlohmann::json Report();
/// note 87: debugger mode's GPU submissions with their slowest passes (the slowest since debugger mode started, the newest); the frame walk freeze writes it (gpu_passes.json).
[[nodiscard]] nlohmann::json GpuPassReport();
/// note 90: debugger mode: a pass of 20 ms or more arms its pixel shader; the next draw with it dumps everything it uses (once per shader per recording). True once.
[[nodiscard]] bool TakeSlowPsArm(u64 ps_hash);
/// note 91: the one-frame capture of the frame walk freeze (debugger mode). The render thread turns it on for one frame (SetFrameCapture); each draw made then is
/// counted (CaptureDrawQueued) and, when recorded, noted with its row and buffers (NoteCapturedDraw, recording lock held); its pass's attachments and those buffers are
/// copied at the pass end. CaptureReport: the draw table (with per-draw GPU times).
void SetFrameCapture(bool on);
[[nodiscard]] bool FrameCaptureOn();
void CaptureDrawQueued();
[[nodiscard]] u64 CaptureJobsLeft();
u32 NoteCapturedDraw(nlohmann::json row, std::span<const vk::DescriptorBufferInfo> buffers);
[[nodiscard]] nlohmann::json CaptureReport();
/// note 91: debugger mode: a timestamp right after a draw (recording lock held), for the per-draw GPU times of gpu_passes.json and the capture
void StampDraw(u64 id, u64 vs, u64 ps, u32 count, u32 instances);

/// C8b output proof (TLG_C8_MODE=outcheck): the targets of one pass instance are saved into shadow images of ours (S0) before the original pass, copied after it
/// into a host buffer (R) and restored from S0; after the native pass they are copied again (N). R and N are compared on a worker thread once the GPU has passed
/// the last copy (never on the engine's thread); the targets keep N. Every copy is a job of the frame stream, made where it is called (in the order of the passes'
/// draws), on the pass's queue (issue 74: Meta::queue, the graphics queue unless an async family sets it), with its uses declared (C5c) and its barriers from Hazard. Engine's thread; a check is used by one thread only.
namespace Outcheck {
struct Target {
    u64 view_id{}; ///< the engine view (+ 0x10)
    bool depth{};  ///< a depth stencil view (both aspects are copied when the image has stencil)
    /// C8f (F6): a buffer range instead of an image (view_id 0): the engine buffer object `buffer`, bytes [offset, offset + size) (resolved with BufferOfObject;
    /// a range the CPU sees in place is refused: buffer_in_place). Saved into the check's own readback buffer; compared exactly, as dwords.
    u64 buffer{};
    u64 offset{}, size{};
    /// C8f: a range of the GDS stand-in instead (`offset`, `size` inside its 64 KiB; a pass's own append counter range only: other ranges may belong to
    /// work of other threads between the steps)
    bool gds{};
    /// C8f: a buffer target compared in aligned segments of this many dwords, each as a sorted multiset (0: exact). For lists a pass appends to with atomics
    /// (their order is not deterministic); the report's buffer diagnostics name the segment size at which a difference is a permutation only.
    u32 multiset_dwords{};
    /// C8f: a buffer target compared exactly but for the dwords [multiset_first, multiset_first + multiset_count), compared as one sorted multiset (an
    /// unordered append list inside the range); takes precedence over multiset_dwords. 0: none.
    u32 multiset_first{}, multiset_count{};
    /// C8f: with Meta::poison, the dwords [poison_first, poison_first + poison_count) of this buffer target start both compared passes as Meta::poison_value;
    /// the rest of the target starts both from the true pre-state (S1). 0: this target is not poisoned.
    u32 poison_first{}, poison_count{};
    u32 label{}; ///< C8f: the caller's name for the target (reported with its differences; the tile cull: its UAV index)
};
/// C8 rev. 3 verification (native_c8_verify): one image plane of a compared check, handed to Meta::tolerant on the compare thread (pointers valid during the call)
struct Meta;
struct PlaneView {
    const Meta* meta{};
    u64 view_id{};
    u32 format{};   ///< VkFormat of the plane's image (a depth-stencil image: the depth plane carries it, the stencil plane has `stencil`)
    bool stencil{}; ///< the stencil plane (one byte per texel)
    u32 width{}, height{}, layers{}, texel{};
    const u8* ref{};    ///< R (the reference run's output)
    const u8* native{}; ///< N
    const u8* before{}; ///< S0 (the targets before the first run)
    bool exact_equal{}; ///< R == N bytewise (the check's own exact verdict for this plane)
};
struct Meta {
    u64 frame{};     ///< presents so far
    u64 view{};      ///< the pass instance's view (list kind)
    u64 seq{};       ///< the instance's number in its family
    bool control{};  ///< a positive control: the native pass was changed on purpose (a difference is expected and counted apart)
    /// C8f: poisoned pre-state (engine buffer targets only; Begin refuses image and GDS targets with it). After the save (S1) each target's poison range
    /// (Target::poison_first / poison_count; none: the target is not poisoned) is filled with `poison_value` (in the S0 region too: the "changed"
    /// classification then counts the range's dwords the original wrote), the original pass runs; Reference puts S1 back and fills the ranges again before
    /// the native pass; Finish (after N) and Abort put S1 back: the caller then runs the pass once more from the true pre-state (its output is the frame's).
    /// Both compared passes start from the same state: S1 outside the ranges, the poison inside, so a range dword one side writes and the other does not
    /// differs, whatever the pre-state held.
    bool poison{};
    u32 poison_value{0xdeadbeefu};
    /// C8 async: the game queue the check's copies belong to (issue 74): the queue of the pass's dispatches, so that its held copies are released with them, in
    /// stream order (0 graphics; 1..64 an async compute queue, as AsyncQueueOf reads it). A copy on another queue than the pass's would be released at the other
    /// queue's submit, out of order with the pass.
    u32 queue{0};
    /// C8 rev. 3 verification: also hand every image plane to this function after the exact compare (compare thread; raw verdict unchanged)
    void (*tolerant)(const PlaneView&){};
    u64 tag{}; ///< the caller's sample id (passed through to `tolerant`)
    /// C8 rev. 3: Finish copies N and then puts S0 back into the targets (a pure side run: the targets are as before the check; the real pass runs after)
    bool restore_after{};
    /// C8 rev. 3: Finish copies N and then puts R back into the targets (the frame keeps the reference run's output, e.g. the legacy slot contents)
    bool keep_reference{};
    // Image-only fallback audit. On Abort, read the restored engine output
    // for the observer. Never promote an abort to a native match.
    bool verify_restored{};
};
struct Check;
/// Resolves `targets` and saves them (S0). Null: skipped, `why` set (static storage, counted).
[[nodiscard]] Check* Begin(std::span<const Target> targets, const Meta& meta, const char*& why);
/// After the original pass: the targets to R, then S0 back into them.
void Reference(Check* check);
/// After the native pass: the targets to N; the check goes to the compare (it is not used by the caller after this).
void Finish(Check* check);
/// The native pass failed after Reference: the targets get R back (the original pass's output); the check is dropped (`why`, counted).
void Abort(Check* check, const char* why);
/// A sampled instance skipped before Begin (`why` static storage, counted)
void Skip(const char* why);
[[nodiscard]] nlohmann::json Report();

/// C8 rev. 3 verification: private GPU copies of an engine view's image (its mip / layers as Begin resolves a target), from the shadow pool. Every copy is a
/// job of the frame stream made where it is called (stream order), on `queue` (issue 74). A snapshot is kept until Drop and then until the GPU passed the
/// last job that used it. Engine's thread or a worker; a handle is used by one thread at a time.
/// Take: the view's image now (in stream order) -> handle (0: refused, `why`)
[[nodiscard]] u64 SnapshotTake(u64 view_id, bool depth, u32 queue, const char*& why);
/// main r3.1: a reserved snapshot filled by the check's own verified copy job, from its first (image) target: at the Reference step (R, the original
/// pass's output) or at the Finish step (N, the native output), in that job's stream position. False (why): refused; the reservation stays untaken.
[[nodiscard]] bool AttachSnapshot(Check* c, bool at_finish, u64 handle, const char*& why);
/// main r3.1: the S1 slot check's R and N depth-plane hashes by (Meta.view, Meta.seq), once compared (false: not yet / evicted)
[[nodiscard]] bool OutcheckPlaneHashes(u32 view, u64 seq, u64& r, u64& n);
/// r3m3: the same check's S0 depth-plane hash (the target before the pass, after its clear)
[[nodiscard]] bool OutcheckS0Hash(u32 view, u64 seq, u64& s0);
/// Put: the snapshot into `view_id`'s image (same format, extent and layers, else false), shifted by (dx, dy) texels (a control: the uncovered strip keeps what the
/// image held). Both aspects of a depth-stencil image.
[[nodiscard]] bool SnapshotPut(u64 handle, u64 view_id, bool depth, s32 dx, s32 dy, u32 queue, const char*& why);
/// r3g13: a Put into the destination's rectangle only (its source shifted by dx / dy, clipped); the rest of the image is untouched (rw / rh 0: SnapshotPut)
[[nodiscard]] bool SnapshotPutRect(u64 handle, u64 view_id, bool depth, s32 dx, s32 dy, u32 rx, u32 ry, u32 rw, u32 rh, u32 queue, const char*& why);
/// r3g13: the depth of the rectangle set to `depth` (the slot-only clear controls), on `queue`
[[nodiscard]] bool ImageFillDepthRect(u64 view_id, float depth, u32 rx, u32 ry, u32 rw, u32 rh, u32 queue, const char*& why);
/// r3g10: a Put of this snapshot ran (on the GPU timeline's recording) before its Take was made: it copied nothing (the reader saw what the image held)
[[nodiscard]] bool SnapshotPutRanUntaken(u64 handle);
/// The snapshot was taken from the image `view_id` resolves to now (same Vulkan image, mip and first layer)
[[nodiscard]] bool SnapshotSameImage(u64 handle, u64 view_id, bool depth);
void SnapshotDrop(u64 handle);
/// A snapshot entry reserved now (no copy yet) for a Take another thread makes later (SnapshotTakeInto). A Put from it before its Take was made (in stream
/// order the Take must come first: the taking thread's placeholder sits ahead of the putting thread's jobs) copies nothing (counted put_untaken).
[[nodiscard]] u64 SnapshotReserve(u64 view_id, bool depth, const char*& why);
[[nodiscard]] bool SnapshotTakeInto(u64 handle, u64 view_id, bool depth, u32 queue, const char*& why);
/// The depth aspect of `view_id`'s image cleared to `depth` (a verification control; a stream job on `queue`)
[[nodiscard]] bool ImageClearDepth(u64 view_id, float depth, u32 queue, const char*& why);
/// (P, r3p8) A one-texel probe of an engine depth view's image: a stream job (here, on `queue`) copies one texel of its depth plane into a host buffer;
/// (fx, fy): its position as fractions of the extent in 1/65536 (32768, 32768: the centre).
/// The verification's self-check that a Put / clear reached the image the consumer reads. 0: refused (`why`).
[[nodiscard]] u64 ImageProbeTexel(u64 view_id, u32 fx, u32 fy, u32 queue, const char*& why);
/// r3g13: the same at texel (x, y) (clamped to the image)
[[nodiscard]] u64 ImageProbeTexelXY(u64 view_id, u32 x, u32 y, u32 queue, const char*& why);
enum class ProbeState : u8 { Pending, Ready, Lost };
/// The probe's 32 bits once the GPU passed its copy (Ready); Lost: the slot was reused (more than 256 probes in flight) or the handle is unknown
[[nodiscard]] ProbeState ImageProbeResult(u64 handle, u32& bits);
/// r3g12: the two snapshots' contents compared on the host (the S1 slot as the legacy and the native runs left it): copied into a readback buffer by a
/// job in stream order (after both Takes; `queue` the caller's), read once the GPU passed it. Depth planes only (D16 / D32). At most 8 outstanding.
struct SnapDiff {
    u64 hash_a{}, hash_b{}; ///< main r3.1: content hashes of the two images' depth (the stream outcheck's R / N readbacks hash the same way)
    bool a_untaken{};                ///< `a`'s Take had not run when the copy ran (its contents are not the legacy slot's)
    u32 width{}, height{}, layers{};
    u64 texels{}, differing{};
    u32 x0{}, y0{}, x1{}, y1{};      ///< the differing texels' box (valid when differing != 0)
    u64 a_clear_b_drawn{}, b_clear_a_drawn{}, both_drawn{}; ///< by the clear values 0.0 / 1.0: a caster in one only, or both drew different depths
    float max_abs{};
    u64 outside{}; ///< r3g13: differing texels outside the rectangle (not counted above); their box
    u32 ox0{~0u}, oy0{~0u}, ox1{}, oy1{};
};
[[nodiscard]] u64 SnapshotDiff(u64 a, u64 b, u32 queue, const char*& why);
/// r3g13: the same with the slot's rectangle: `differing` and the classes count inside it, `outside` the rest
[[nodiscard]] u64 SnapshotDiffRect(u64 a, u64 b, u32 rx, u32 ry, u32 rw, u32 rh, u32 queue, const char*& why);
[[nodiscard]] ProbeState SnapshotDiffResult(u64 id, SnapDiff& out); ///< Ready: `out` filled and the readback freed
[[nodiscard]] nlohmann::json SnapshotReport();
} // namespace Outcheck

} // namespace Core::Vkb::Stream
