// SPDX-License-Identifier: GPL-2.0-or-later
// C8 revision 3 · graph-controlled recording of one planned unit (see native_c8_graph.h)
#include "native/native_vkb_graphics.h"
#include "native/native_c8_graph.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <tuple>
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include "common/logging/log.h"
#include "native/native_coord.h"
#include "native/native_debug_server.h"
#include "native/native_vkb.h"
#include "native/native_vkb_stream.h"
#include "native/native_vkb_objects.h" // r3g9: GuestRing::SetHold

namespace Core::C8::Graph {
namespace {
namespace G = Core::Vkb::Graphics;
namespace Coord = Core::Vkb::Coord;

constexpr u32 MaxLive = 64;      ///< live units (declared, recording or awaiting retirement): beyond it Declare refuses (bounded memory)
constexpr u32 TraceKeep = 32;    ///< finished units' traces kept for the report
constexpr u64 FenceFlips = 2;    ///< flips after the commit before the fence is sampled (the game submit that carried the work has handed out its value)
constexpr u32 BlockAfter = 3;    ///< consecutive staged units failed by a real (DropClass::Failure) drop before the path is blocked
constexpr u64 LoadWindowFlips = 120; ///< a tolerated drop within this many flips after SetLoadEpoch counts as "during load"
constexpr u64 ProbeLostFlips = 64;   ///< a fence probe not resolved this many flips after the commit: given up (the fence alone decides)
constexpr u64 TicketBase = 1ull << 62; ///< Stream::RecordingValueOrTicket: values >= this are tickets (ResolveValue maps them)

u64 NowNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// ------------------------------------------------------------------------------------------------ the live backend
bool LiveCanDraw(const G::DrawDesc& d, G::NativeWhy* why) {
    return G::CanDrawNative(d, why);
}
G::DrawResult LiveDraw(const G::DrawDesc& d, const G::Site& s) {
    return G::DrawNativeEx(d, s);
}
u64 LiveFrame() {
    return Coord::CurrentFrame();
}
u64 LiveLastValue() {
    return Core::Vkb::Stream::LastValue();
}
u64 LiveCompleted() {
    return Core::Vkb::Stream::CompletedValue();
}
bool LiveStageBegin() {
    return Core::Vkb::Stream::StageBegin();
}
u32 LiveStageCommit(bool* split) {
    const Core::Vkb::Stream::StageResult r = Core::Vkb::Stream::StageCommit();
    *split = r.split;
    return r.jobs;
}
u32 LiveStageDiscard() {
    return Core::Vkb::Stream::StageDiscard();
}
void LiveFlushBatch() {
    G::FlushBatch();
}
void LiveProbe(std::shared_ptr<std::atomic<u64>> slot) {
    const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: held with the unit's draws, released at the game's graphics submit
    Core::Vkb::Stream::Defer(Core::Vkb::Stream::Work::Other, [slot = std::move(slot)](vk::CommandBuffer) {
        Core::Vkb::Stream::RecordedNothing();
        slot->store(Core::Vkb::Stream::RecordingValueOrTicket(), std::memory_order_release);
    });
}
u64 LiveResolve(u64 v) {
    return Core::Vkb::Stream::ResolveValue(v);
}

enum class St : u8 { Declared, Recording, Committed, Partial, FailedClean, Refused, Cancelled };
constexpr const char* StNames[] = {"declared", "recording", "committed", "partial", "failed_clean", "refused", "cancelled"};
bool Started(St s) {
    return s != St::Declared;
}
bool Failed(St s) {
    return s == St::Partial || s == St::FailedClean || s == St::Refused || s == St::Cancelled;
}

struct Trace {
    u64 id{};
    u32 view{}, slot{};
    Version version{};
    u64 published_ns{}, declared_ns{}, ready_ns{}, assigned_ns{}, first_record_ns{}, commit_ns{}, submit_ns{}, released_ns{};
    u64 commit_frame{}, submit_frame{}, fence{};
    u64 actual{};              ///< fence probe: the timeline value the unit's work actually went out with (0: unknown)
    u64 actual_frame{}, complete_frame{}, complete_ns{};
    // rev. 3 §5: the named release decision (issue 74: the game's graphics submit, SubmitAndFlip) against native readiness (the commit)
    u64 release_seq0{};      ///< the graphics queue's game releases before the commit
    u64 game_release_ns{};   ///< the first game graphics release after the commit (the call's time)
    u64 game_release_frame{};
    bool game_release_deferred{}; ///< that release's work waited behind another queue's label
    u64 gpu_submit_ns{};     ///< the vkQueueSubmit2 of the value the unit went out with (fence probe)
    u8 category{};           ///< 0 steady, 1 within the load window, 2 right after a failed unit
    bool staged{};
    u32 worker{NoWorker}, steps{}, recorded{}, deps{}, waits{};
    St final{St::Declared};
    std::string reason;
};

struct Rec {
    u64 id{};
    std::shared_ptr<const void> input;
    Unit unit;
    Coord::Footprint fp; ///< the existing tracker's view of the same accesses (images whole)
    std::vector<u64> deps;
    St st{St::Declared};
    WorkerId worker{NoWorker};
    std::atomic<bool> cancel{false};
    bool retire{};     ///< the owner is done with it (or it never had GPU work)
    bool fenced{};
    bool probe_done{};
    bool slack_noted{};
    bool release_lost{};
    u32 recorded{};
    u64 declared_frame{}; ///< r3g9: be.frame() at Declare (the guest ring hold: its publication's blocks stay until it recorded)
    std::shared_ptr<std::atomic<u64>> probe; ///< staged units: the value (or ticket) the probe job recorded; 0 until it ran
    Trace tr;
};

bool HasRect(const Rect& r) {
    return r.w != 0 && r.h != 0;
}
u64 EndOf(const Access& a) {
    return a.size == 0 || a.size == ~0ull ? ~0ull : a.offset + a.size;
}
/// The native verdict: same resource and generation, overlapping bytes or rectangles (a rectangle against a whole or byte use overlaps)
bool Overlap(const Access& a, const Access& b) {
    if (a.resource_id != b.resource_id || a.generation != b.generation) {
        return false;
    }
    const bool ra = HasRect(a.rect), rb = HasRect(b.rect);
    if (ra && rb) {
        return a.rect.x < b.rect.x + b.rect.w && b.rect.x < a.rect.x + a.rect.w && a.rect.y < b.rect.y + b.rect.h && b.rect.y < a.rect.y + a.rect.h;
    }
    if (ra || rb) {
        return true;
    }
    const u64 ab = a.size == 0 ? 0 : a.offset, bb = b.size == 0 ? 0 : b.offset;
    return ab < EndOf(b) && bb < EndOf(a);
}
bool Conflict(const std::vector<Access>& later, const std::vector<Access>& earlier) {
    for (const Access& l : later) {
        for (const Access& e : earlier) {
            if ((l.write || e.write) && Overlap(l, e)) {
                return true;
            }
        }
    }
    return false;
}
bool VersionLess(const Version& a, const Version& b) {
    return std::tie(a.load_epoch, a.frame, a.seq) < std::tie(b.load_epoch, b.frame, b.seq);
}

u64 OldestUnrecordedFrame();
class Instance {
public:
    explicit Instance(const Backend* fake) {
        if (fake != nullptr) {
            be = *fake;
        }
        be.can_draw = be.can_draw ? be.can_draw : LiveCanDraw;
        be.draw = be.draw ? be.draw : LiveDraw;
        be.frame = be.frame ? be.frame : LiveFrame;
        be.last_value = be.last_value ? be.last_value : LiveLastValue;
        be.completed = be.completed ? be.completed : LiveCompleted;
        live = fake == nullptr;
        if (live) {
            be.stage_begin = LiveStageBegin, be.stage_commit = LiveStageCommit, be.stage_discard = LiveStageDiscard, be.flush_batch = LiveFlushBatch;
            be.resolve = LiveResolve;
            be.release_seq = [] { return Core::Vkb::Stream::GameReleaseSeq(0); };
            be.release_after = [](u64 seq, u64& ns, bool& deferred) {
                Core::Vkb::Stream::ReleaseMark m;
                if (!Core::Vkb::Stream::GameReleaseAfter(0, seq, m)) {
                    return false;
                }
                ns = m.ns, deferred = m.deferred;
                return true;
            };
            be.gpu_submit_ns = [](u64 value, u64& ns) { return Core::Vkb::Stream::GpuSubmitNs(value, ns); };
            const char* fp = std::getenv("TLG_C8_FENCE_PROBE");
            be.probe = fp != nullptr && fp[0] == '0' ? nullptr : LiveProbe;
            const char* e = std::getenv("TLG_C8_INJECT_FAIL");
            inject = e == nullptr ? 0 : !std::strcmp(e, "first") ? 1 : !std::strcmp(e, "middle") ? 2 : !std::strcmp(e, "last") ? 3 : 0;
            const char* a = std::getenv("TLG_C8_GRAPH_AUDIT");
            audit = a == nullptr ? 2 : static_cast<u32>(std::clamp(std::atoi(a), 0, 2));
            const char* ai = std::getenv("TLG_C8_AUDIT_INDEX"); // r3.2 A: 0 off, 1 differential (both predicates, the original's result), 2 indexed
            audit_index = ai == nullptr ? 0 : static_cast<u32>(std::clamp(std::atoi(ai), 0, 2));
            const char* mp = std::getenv("TLG_C8_MERGED_PREFLIGHT");
            merged = mp == nullptr || mp[0] != '0';
            // r3g9: the guest ring (TLG_C8_GUEST_RING=1) keeps every section written since the oldest unit not yet recorded was declared: a unit's
            // publication (the group publish renames into the ring before the kick) is read when the unit records, which may be frames later (staged,
            // late or delayed records); once recorded its jobs pin what they resolved (D24)
            Core::Vkb::GuestRing::SetHold(&OldestUnrecordedFrame);
            const char* w = std::getenv("TLG_C8_WORKERS");
            workers = w == nullptr ? 2 : static_cast<u32>(std::clamp(std::atoi(w), 1, 16));
        }
    }
    Backend be{};
    bool live{};
    u32 inject{};
    u32 audit{2}; ///< 0 off, 1 count undeclared uses, 2 refuse the unit in its preflight
    u32 audit_index{0}; ///< r3.2 A (TLG_C8_AUDIT_INDEX): 0 the original scan, 1 differential, 2 indexed (eligible sorted units only)
    u32 workers{2};
    u32 (*external_load)(WorkerId){}; ///< (P, r3p6) the workers' own queue occupancy (the par queue: busy + tasks routed to it); null: units of this graph only
    u32 rr{0};                         ///< with external_load: ties go round-robin instead of to the lowest id

    std::mutex m;
    std::map<u64, std::unique_ptr<Rec>> recs; ///< live units by id (declaration order)
    std::map<std::pair<u32, u32>, Version> latest; ///< (view, slot): the newest version declared
    std::vector<u64> signalled;
    u64 next_id{1}, epoch{}, load_frame{};
    u32 consecutive_failures{};
    bool last_unit_failed{};
    // rev. 3 §5 (evidence only): per category (0 steady, 1 load window, 2 after a failure)
    struct ReleaseStats {
        u64 units{}, native_earlier{}, earlier_sum_ns{}, earlier_max_ns{}, game_waited_for_unit{}, waited_sum_ns{}, waited_max_ns{}, deferred{}, lost{};
        std::array<u64, 4> lag_flips{}; ///< game release frame - commit frame: 0, 1, 2, more
        u64 gpu_n{}, release_to_gpu_sum_ns{}, commit_to_gpu_sum_ns{}, commit_to_gpu_max_ns{};
    };
    std::array<ReleaseStats, 3> release_stats{};
    bool blocked{};
    std::string block_reason;
    std::deque<Trace> done;
    std::array<u64, static_cast<size_t>(Refusal::Count)> refused{};
    std::array<u64, static_cast<size_t>(RecordStatus::Count)> status{};
    std::atomic<u64> undeclared_uses{0}; ///< (counted in the preflight, outside the lock)
    std::atomic<u64> ai_units_indexed{0}, ai_units_unsorted{0}, ai_units_ineligible{0}, ai_probes{0}, ai_uncheckable_zero{0}, ai_disagreements{0};
    u64 declared_n{}, released{}, cancelled{}, edges_native{}, edges_coord{}, edges_rect_split{}, edges_native_only{},
        tail_omitted{}, wrong_worker{}, cascade_cancels{}, early_n{}, early_sum_ns{}, early_max_ns{}, max_live{};
    // drop classes (per failed unit) and staging
    u64 fail_tolerated_load{}, fail_tolerated_steady{}, fail_injected{}, fail_real{}, fail_rejected_late{}, staged_commits{}, staged_discards{},
        discarded_jobs{}, unstaged{}, stage_split{};
    // r3g5 H4: the resize / teardown calls the backend made (OnResize at the engine's main target re-creation, Teardown at the orderly exit)
    u64 resizes{}, resize_cancelled{}, teardowns{}, teardown_cancelled{}, teardown_held{};
    // r3g7: merged preflight (TLG_C8_MERGED_PREFLIGHT, default on, live only): a staged unit's draws are validated once, by the record itself (DrawNativeEx);
    // a draw it rejects discards the stage (FailedClean, the fallback once), as a preflight refusal did. Unstaged: the per-draw preflight as before.
    bool merged{false};
    u64 merged_units{}, merged_rejects{}, merged_unstaged_preflights{};
    // fence probe (rev. 3 §2 retirement margin)
    std::array<u64, 8> lag_known_flips{}, lag_complete_flips{}; ///< flips from the commit until the actual value was known / completed (7: 7 or more)
    u64 probes{}, probes_resolved{}, probes_lost{}, fence_short{}, fence_slack_sum{}, complete_ns_sum{}, complete_ns_max{};
    s64 fence_slack_min{INT64_MAX};

    Rec* Find(u64 id) {
        const auto it = recs.find(id);
        return it == recs.end() ? nullptr : it->second.get();
    }
    bool IsSignalled(u64 key) const {
        return std::find(signalled.begin(), signalled.end(), key) != signalled.end();
    }

    Ticket Declare(std::shared_ptr<const void> input, Unit&& unit, Refusal* why_out) {
        Poll();
        const auto refuse = [&](Refusal r) {
            std::scoped_lock lock{m};
            ++refused[static_cast<size_t>(r)];
            if (why_out != nullptr) {
                *why_out = r;
            }
            return Ticket{};
        };
        if (live && !On()) {
            return refuse(Refusal::Off);
        }
        if (input == nullptr) {
            return refuse(Refusal::NoInput);
        }
        if (unit.draws.empty() && unit.pre.empty() && unit.post.empty()) {
            return refuse(Refusal::Empty);
        }
        if (be.generation_current != nullptr) {
            for (const Access& a : unit.accesses) {
                if (!be.generation_current(a)) {
                    return refuse(Refusal::StaleGeneration);
                }
            }
        }
        auto rec = std::make_unique<Rec>();
        rec->declared_frame = be.frame();
        for (const Access& a : unit.accesses) { // the existing tracker's model: buffers by bytes, images whole
            const bool image = HasRect(a.rect);
            rec->fp.Add(a.resource_id, image ? 0 : (a.size == 0 ? 0 : a.offset), image ? ~0ull : EndOf(a), a.write, Coord::AgentGraphics, image);
        }
        rec->fp.declared = true;
        rec->fp.Seal();
        std::scoped_lock lock{m};
        const auto refuse_locked = [&](Refusal r) {
            ++refused[static_cast<size_t>(r)];
            if (why_out != nullptr) {
                *why_out = r;
            }
            return Ticket{};
        };
        if (blocked) {
            return refuse_locked(Refusal::Blocked);
        }
        if (epoch != 0 && unit.version.load_epoch != epoch) {
            return refuse_locked(Refusal::StaleEpoch);
        }
        const auto key = std::make_pair(unit.view, unit.slot);
        if (const auto it = latest.find(key); it != latest.end() && !VersionLess(it->second, unit.version)) {
            return refuse_locked(Refusal::StaleVersion); // older than, or the same as, a version already declared for this view and slot
        }
        if (recs.size() >= MaxLive) {
            return refuse_locked(Refusal::Capacity);
        }
        latest[key] = unit.version;
        rec->id = next_id++;
        rec->input = std::move(input);
        rec->unit = std::move(unit);
        // edges: every live earlier unit not yet failed whose accesses conflict (the existing tracker's verdict beside it, for the census)
        for (const auto& [id, e] : recs) {
            if (e->st == St::Cancelled || e->st == St::Refused || e->st == St::FailedClean) {
                continue;
            }
            const bool native = Conflict(rec->unit.accesses, e->unit.accesses);
            const bool coord = Coord::DependsOn(rec->fp, e->fp) != Coord::Dep::None;
            edges_native += native ? 1 : 0;
            edges_coord += coord ? 1 : 0;
            edges_rect_split += coord && !native ? 1 : 0;
            edges_native_only += native && !coord ? 1 : 0;
            if (native) {
                rec->deps.push_back(id);
            }
        }
        Trace& tr = rec->tr;
        tr.id = rec->id, tr.view = rec->unit.view, tr.slot = rec->unit.slot, tr.version = rec->unit.version;
        tr.published_ns = rec->unit.published_ns, tr.declared_ns = NowNs();
        tr.steps = static_cast<u32>(rec->unit.pre.size() + rec->unit.draws.size() + rec->unit.post.size());
        tr.deps = static_cast<u32>(rec->deps.size()), tr.waits = static_cast<u32>(rec->unit.waits.size());
        const Ticket t{rec->id};
        recs.emplace(rec->id, std::move(rec));
        ++declared_n;
        max_live = std::max<u64>(max_live, recs.size());
        if (why_out != nullptr) {
            *why_out = Refusal::None;
        }
        return t;
    }

    /// (lock held) A not-started unit whose prerequisite failed is cancelled, and its own dependents with it
    void CancelLocked(Rec& r, const char* reason) {
        if (Started(r.st)) {
            return;
        }
        r.st = St::Cancelled;
        r.retire = true;
        r.tr.reason = reason;
        ++cancelled;
        CascadeLocked(r.id);
    }
    void CascadeLocked(u64 failed) {
        for (auto& [id, d] : recs) {
            if (id > failed && !Started(d->st) && std::find(d->deps.begin(), d->deps.end(), failed) != d->deps.end()) {
                ++cascade_cancels;
                CancelLocked(*d, "prerequisite_failed");
            }
        }
    }
    /// (lock held) prerequisites met; a failed prerequisite cancels the unit
    bool ReadyLocked(Rec& r) {
        if (r.st != St::Declared) {
            return false;
        }
        for (const u64 d : r.deps) {
            const Rec* p = Find(d);
            if (p == nullptr) {
                continue; // released: it committed (a failed one cancelled its dependents when it failed)
            }
            if (Failed(p->st)) {
                CancelLocked(r, "prerequisite_failed");
                return false;
            }
            if (p->st != St::Committed) {
                return false;
            }
        }
        for (const u64 k : r.unit.waits) {
            if (!IsSignalled(k)) {
                return false;
            }
        }
        if (r.tr.ready_ns == 0) {
            r.tr.ready_ns = NowNs();
        }
        return true;
    }
    WorkerId AssignLocked(Rec& r) {
        if (r.worker != NoWorker) {
            return r.worker;
        }
        if (!ReadyLocked(r)) {
            return NoWorker;
        }
        std::vector<u32> load(workers, 0);
        for (const auto& [id, o] : recs) {
            if (o->worker != NoWorker && o->worker < workers && (o->st == St::Declared || o->st == St::Recording)) {
                ++load[o->worker];
            }
        }
        if (external_load != nullptr) {
            // live: the work the workers already hold outside this graph (G-buffer chunks, other passes) counts too, and equal loads rotate, so that an
            // idle set of workers does not send every unit to worker 0 (sv4inj: every slot-0 unit on vkb:Pass1)
            for (u32 w = 0; w < workers; ++w) {
                load[w] += external_load(w);
            }
            const u32 start = rr++ % std::max<u32>(workers, 1);
            u32 best = start;
            for (u32 k = 1; k < workers; ++k) {
                const u32 w = (start + k) % workers;
                if (load[w] < load[best]) {
                    best = w;
                }
            }
            r.worker = static_cast<WorkerId>(best);
        } else {
            r.worker = static_cast<WorkerId>(std::min_element(load.begin(), load.end()) - load.begin());
        }
        r.tr.worker = r.worker, r.tr.assigned_ns = NowNs();
        return r.worker;
    }
    bool Ready(Ticket t) {
        std::scoped_lock lock{m};
        Rec* r = Find(t.id);
        return r != nullptr && ReadyLocked(*r);
    }
    WorkerId Assign(Ticket t) {
        std::scoped_lock lock{m};
        Rec* r = Find(t.id);
        return r == nullptr || r->st != St::Declared ? NoWorker : AssignLocked(*r);
    }
    Ticket Next(WorkerId w) {
        std::scoped_lock lock{m};
        for (auto& [id, r] : recs) {
            if (r->st == St::Declared && (r->worker == NoWorker || r->worker == w) && AssignLocked(*r) == w) {
                return Ticket{id};
            }
        }
        return Ticket{};
    }

    /// The preflight's audit: every object a draw names is a declared access, its targets declared writes (no side effect)
    /// index: 0 the original scan, 1 differential (both; the original's result; the first disagreement logged), 2 indexed (the unit's accesses are
    /// certified sorted by the caller)
    bool AuditDraw(const Rec& r, const G::DrawDesc& d, std::string& why, u32 index = 0) {
        if (audit == 0) {
            return true;
        }
        const auto declared = [&](u64 id, bool write) {
            if (index == 2) {
                return DeclaredIndexed(r.unit.accesses, id, write);
            }
            const bool linear = DeclaredLinear(r.unit.accesses, id, write);
            if (index == 1) {
                ai_probes.fetch_add(1, std::memory_order_relaxed);
                ai_uncheckable_zero.fetch_add(id == 0 ? 1 : 0, std::memory_order_relaxed);
                if (DeclaredIndexed(r.unit.accesses, id, write) != linear && ai_disagreements.fetch_add(1, std::memory_order_relaxed) == 0) {
                    LOG_WARNING(Render_Vulkan, "c8 audit index: first disagreement unit {} id {:#x} write {} linear {}", r.id, id, write, linear);
                }
            }
            return linear;
        };
        const auto miss = [&](const char* what, u64 id) {
            ++undeclared_uses;
            why = fmt::format("undeclared_{}:{:#x}", what, id);
            return audit < 2;
        };
        for (u32 i = 0; i < d.rtv_count && i < d.rtv.size(); ++i) {
            if (!declared(d.rtv[i].id, true)) {
                return miss("rtv", d.rtv[i].id);
            }
        }
        if (!declared(d.dsv.id, d.fixed != nullptr && G::WritesDepthStencil(*d.fixed))) {
            return miss("dsv", d.dsv.id);
        }
        for (const G::SlotBinding& s : G::SlotsOf(d)) {
            if (s.kind == 1 && !declared(s.object.id, false)) {
                return miss("srv", s.object.id);
            }
            if (s.kind == 3 && s.cb.kind == G::ConstRange::Kind::Engine && !declared(s.cb.buffer.id, false)) {
                return miss("engine_cb", s.cb.buffer.id);
            }
        }
        for (u32 i = 0; i < d.vertex_count && i < d.vertex.size(); ++i) {
            if (!declared(d.vertex[i].buffer.id, false)) {
                return miss("vertex", d.vertex[i].buffer.id);
            }
        }
        if ((d.kind == 0 || d.kind == 2) && !declared(d.index.view.id, false)) {
            return miss("index", d.index.view.id);
        }
        if (d.kind == 2 && !declared(d.args.id, false)) {
            return miss("args", d.args.id);
        }
        return true;
    }

    RecordResult Record(Ticket t, WorkerId w) {
        RecordResult out{};
        Rec* r = nullptr;
        {
            std::scoped_lock lock{m};
            r = Find(t.id);
            if (r == nullptr) { // released already: a recent unit's final state (a cancelled one still owes its fallback), never a second recording
                const auto it = std::find_if(done.rbegin(), done.rend(), [&](const Trace& tr) { return tr.id == t.id; });
                const bool cancelled_unit = it != done.rend() && it->final == St::Cancelled;
                out.status = cancelled_unit ? RecordStatus::Cancelled : RecordStatus::NotReady;
                out.fallback = cancelled_unit;
                out.reason = it == done.rend() ? std::string{"unknown_or_released"} : it->reason.empty() ? std::string{StNames[static_cast<size_t>(it->final)]} : it->reason;
                ++status[static_cast<size_t>(out.status)];
                return out;
            }
            if (r->st != St::Declared) {
                out.status = r->st == St::Cancelled ? RecordStatus::Cancelled : RecordStatus::NotReady;
                out.reason = r->st == St::Cancelled ? r->tr.reason : std::string{StNames[static_cast<size_t>(r->st)]}; // (never recorded twice: no replay)
                out.fallback = r->st == St::Cancelled;
                ++status[static_cast<size_t>(out.status)];
                return out;
            }
            if (!ReadyLocked(*r)) {
                out.status = r->st == St::Cancelled ? RecordStatus::Cancelled : RecordStatus::NotReady;
                out.fallback = r->st == St::Cancelled;
                out.reason = r->st == St::Cancelled ? r->tr.reason : "prerequisite_pending";
                ++status[static_cast<size_t>(out.status)];
                return out;
            }
            if (AssignLocked(*r) != w) {
                ++wrong_worker;
                out.status = RecordStatus::WrongWorker;
                out.reason = fmt::format("assigned_worker_{}", r->worker);
                ++status[static_cast<size_t>(out.status)];
                return out;
            }
            r->st = St::Recording; // (from here only this thread touches the unit's steps; Cancel only raises the flag)
        }
        const Unit& u = r->unit;
        const u32 n_pre = static_cast<u32>(u.pre.size()), n_draw = static_cast<u32>(u.draws.size());
        out.steps = n_pre + n_draw + static_cast<u32>(u.post.size());
        // ---- preflight: the whole unit, no irreversible effect
        std::string why;
        bool staged = false;
        std::shared_ptr<std::atomic<u64>> probe;
        const auto finish = [&](St st, RecordStatus s) {
            std::scoped_lock lock{m};
            r->st = st;
            r->recorded = out.recorded;
            r->tr.final = st, r->tr.recorded = out.recorded, r->tr.reason = out.reason;
            if (st == St::Committed || st == St::Partial) {
                r->tr.commit_ns = NowNs();
                r->tr.commit_frame = be.frame();
                r->tr.release_seq0 = be.release_seq != nullptr ? be.release_seq() : 0;
                r->tr.category = r->tr.commit_frame <= load_frame + LoadWindowFlips ? 1 : last_unit_failed ? 2 : 0;
            }
            r->retire = r->retire || !u.hold || Failed(st);
            if (Failed(st)) {
                CascadeLocked(r->id);
            }
            if (st != St::Cancelled) {
                last_unit_failed = st != St::Committed;
            }
            if (st == St::Committed || st == St::Partial) {
                r->tr.staged = staged;
                if (staged && be.probe != nullptr && st == St::Committed) {
                    r->probe = probe;
                    ++probes;
                }
            }
            // the blocking policy: real failures only (a tolerated or injected drop, a late rejection: this unit's fallback, nothing more)
            const G::DropClass cls = out.failure.Class();
            if (s == RecordStatus::Committed) {
                consecutive_failures = 0;
            } else if (s == RecordStatus::Partial || s == RecordStatus::FailedClean) {
                const bool load = be.frame() <= load_frame + LoadWindowFlips;
                switch (cls) {
                case G::DropClass::Tolerated: ++(load ? fail_tolerated_load : fail_tolerated_steady); break;
                case G::DropClass::Injected: ++fail_injected; break;
                case G::DropClass::Failure: ++fail_real; break;
                default: ++fail_rejected_late; break;
                }
                if (cls == G::DropClass::Failure) {
                    ++consecutive_failures;
                    const bool block = s == RecordStatus::Partial || consecutive_failures >= BlockAfter;
                    if (block && !blocked) {
                        blocked = true;
                        block_reason = fmt::format("unit {} view {} slot {}: {} ({}; {} real failures in a row)", r->id, u.view, u.slot, out.reason,
                                                   s == RecordStatus::Partial ? "partial commit" : "staged, discarded", consecutive_failures);
                    }
                }
            }
            ++status[static_cast<size_t>(s)];
            out.status = s;
            return out;
        };
        if (r->cancel.load(std::memory_order_acquire)) {
            out.reason = "cancelled", out.fallback = true;
            return finish(St::Cancelled, RecordStatus::Cancelled);
        }
        const u64 t_pre = NowNs();
        // r3g6: one validation window on this thread for the unit's preflight and record: each distinct object's id is read once, later uses compare
        // the pointer generation only (still per draw), the shader checks, fetch gate and variant key are computed once per distinct description
        std::optional<G::UnitValidation> unit_validation;
        if (live) {
            unit_validation.emplace();
        }
        bool pre_ok = !(live && epoch != 0 && u.version.load_epoch != epoch);
        if (!pre_ok) {
            why = "stale_epoch";
        }
        if (pre_ok && be.generation_current != nullptr) {
            for (const Access& a : u.accesses) {
                if (!be.generation_current(a)) {
                    pre_ok = false, why = fmt::format("stale_generation:{:#x}", a.resource_id);
                    break;
                }
            }
        }
        for (u32 i = 0; pre_ok && i < n_pre; ++i) {
            if (u.pre[i].check && !u.pre[i].check(why)) {
                pre_ok = false, out.failed_at = i, why = fmt::format("{}:{}", u.pre[i].name, why);
            }
        }
        const bool merge = merged && be.stage_begin != nullptr; // (the draws' backend check moves into the staged record; confirmed once the stage opened)
        const auto draw_preflight = [&]() {
            const u64 t0 = live ? NowNs() : 0;
            struct Done {
                bool live;
                u64 t0;
                ~Done() {
                    if (live) {
                        Bench::Add(Bench::Phase::PreflightCanDraw, NowNs() - t0);
                    }
                }
            } done{live, t0};
            for (u32 i = 0; pre_ok && i < n_draw; ++i) {
                G::NativeWhy nw{};
                if (!be.can_draw(u.draws[i], &nw)) {
                    pre_ok = false, out.failed_at = n_pre + i, why = fmt::format("can_draw:{}", static_cast<u32>(nw));
                }
            }
        };
        {
            const u64 t_audit = live ? NowNs() : 0;
            // r3.2 A: the indexed membership check only for the identified slot-0 spotlight unit whose final accesses are nondecreasing by id (certified
            // once here, on the immutable array); otherwise the original scan. No sort, no change to the graph's order.
            u32 index = 0;
            if (audit != 0 && audit_index != 0) {
                if (!u.audit_index) {
                    ai_units_ineligible.fetch_add(1, std::memory_order_relaxed);
                } else if (AccessesSortedById(u.accesses)) {
                    index = audit_index;
                    ai_units_indexed.fetch_add(1, std::memory_order_relaxed);
                } else {
                    ai_units_unsorted.fetch_add(1, std::memory_order_relaxed);
                }
            }
            for (u32 i = 0; pre_ok && i < n_draw; ++i) {
                if (!AuditDraw(*r, u.draws[i], why, index)) { // (the declared-access audit stays here: no engine read)
                    pre_ok = false, out.failed_at = n_pre + i;
                }
            }
            if (live) {
                Bench::Add(Bench::Phase::PreflightAudit, NowNs() - t_audit);
            }
        }
        if (!merge) {
            draw_preflight();
        }
        for (u32 i = 0; pre_ok && i < u.post.size(); ++i) {
            if (u.post[i].check && !u.post[i].check(why)) {
                pre_ok = false, out.failed_at = n_pre + n_draw + i, why = fmt::format("{}:{}", u.post[i].name, why);
            }
        }
        if (!pre_ok) {
            out.reason = "preflight:" + why, out.fallback = true;
            return finish(St::Refused, RecordStatus::Refused);
        }
        if (r->cancel.load(std::memory_order_acquire)) {
            out.reason = "cancelled", out.fallback = true;
            return finish(St::Cancelled, RecordStatus::Cancelled);
        }
        const u64 t_steps = NowNs();
        if (live) {
            Bench::Add(Bench::Phase::Preflight, t_steps - t_pre);
        }
        // ---- the steps, in order, into the private stage; commit at one stream position or discard
        const u32 inject_at = inject == 0 || n_draw == 0 ? ~0u : n_pre + (inject == 1 ? 0 : inject == 2 ? n_draw / 2 : n_draw - 1);
        if (be.stage_begin != nullptr) {
            if (be.flush_batch != nullptr) {
                be.flush_batch(); // (this thread's open batch from before the unit goes to the stream now, not into the unit's stage)
            }
            staged = be.stage_begin();
        }
        if (merge && !staged) { // r3g7: no private stage (nested, recorder off): a late rejection could not be discarded, so the per-draw preflight runs now
            draw_preflight();
            {
                std::scoped_lock lock{m};
                ++merged_unstaged_preflights;
            }
            if (!pre_ok) {
                out.reason = "preflight:" + why, out.fallback = true;
                return finish(St::Refused, RecordStatus::Refused);
            }
        }
        const bool merged_now = merge && staged;
        {
            std::scoped_lock lock{m};
            merged_units += merged_now ? 1 : 0;
            r->tr.first_record_ns = NowNs();
            ++(staged ? staged_commits : unstaged); // (staged_commits is corrected below on a discard)
        }
        for (u32 s = 0; s < out.steps; ++s) {
            G::DrawResult res{};
            if (s == inject_at) {
                res.outcome = G::DrawOutcome::Dropped, res.injected = true, res.drop = G::NativeDrop::Other;
            } else if (s < n_pre) {
                res = u.pre[s].run ? u.pre[s].run() : G::DrawResult{G::DrawOutcome::Recorded};
            } else if (s < n_pre + n_draw) {
                const u32 i = s - n_pre;
                const G::Site site = u.sites.empty() ? G::Site{} : u.sites[std::min<size_t>(i, u.sites.size() - 1)];
                res = be.draw(u.draws[i], site);
            } else {
                const Op& op = u.post[s - n_pre - n_draw];
                res = op.run ? op.run() : G::DrawResult{G::DrawOutcome::Recorded};
            }
            if (res.outcome == G::DrawOutcome::Recorded) {
                ++out.recorded;
                continue;
            }
            out.failed_at = s, out.failure = res;
            out.tail_omitted = out.steps - s - 1;
            if (merged_now && res.outcome == G::DrawOutcome::Rejected) {
                std::scoped_lock lock{m};
                ++merged_rejects; // (r3g7: what the separate preflight refused before; discarded below, the fallback once)
            }
            out.reason = fmt::format("step {} {}{}", s, res.outcome == G::DrawOutcome::Rejected ? "rejected" : "dropped", res.injected ? " (injected)" : "");
            if (staged) {
                // nothing of the unit reached the stream: its open batch rows go into the stage, then all of it is dropped (ring pins released, layout
                // transitions back to this thread); the caller's fallback runs once for the whole unit
                if (be.flush_batch != nullptr) {
                    be.flush_batch();
                }
                const u32 dropped = be.stage_discard != nullptr ? be.stage_discard() : 0;
                {
                    std::scoped_lock lock{m};
                    --staged_commits, ++staged_discards, discarded_jobs += dropped;
                }
                out.reason += fmt::format(", staged: {} jobs discarded", dropped);
                out.discarded = out.recorded;
                out.recorded = 0, out.tail_omitted = 0, out.fallback = true;
                return finish(St::FailedClean, RecordStatus::FailedClean);
            }
            if (out.recorded == 0) {
                // unstaged, a failure at the first step: nothing was enqueued (ring slices it took stay pinned by the stream until released); fallback once
                out.fallback = true;
                return finish(St::FailedClean, RecordStatus::FailedClean);
            }
            // unstaged partial commit: never replayed, the tail is not issued (reported)
            {
                std::scoped_lock lock{m};
                tail_omitted += out.tail_omitted;
            }
            static std::atomic<u32> logged{0};
            if (live && logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                LOG_ERROR(Render_Vulkan, "C8 graph: unit {} (view {} slot {}) failed after {} of {} steps, unstaged ({}); tail of {} not issued", r->id,
                          u.view, u.slot, out.recorded, out.steps, out.reason, out.tail_omitted);
            }
            return finish(St::Partial, RecordStatus::Partial);
        }
        const u64 t_commit = NowNs();
        if (live) {
            Bench::Add(Bench::Phase::Record, t_commit - t_steps);
        }
        if (staged) {
            if (be.flush_batch != nullptr) {
                be.flush_batch(); // (the unit's last lean rows into the stage)
            }
            if (be.probe != nullptr) {
                probe = std::make_shared<std::atomic<u64>>(0);
                be.probe(probe); // (the stage's last job: records the value the unit's command buffer goes out with)
            }
            bool split = false;
            out.committed_jobs = be.stage_commit != nullptr ? be.stage_commit(&split) : 0;
            out.split = split;
            if (split) {
                std::scoped_lock lock{m};
                ++stage_split; // (a placeholder bypassed the stage: committed, but not at one position; counted, must be 0)
            }
        }
        if (live) {
            Bench::Add(Bench::Phase::Commit, NowNs() - t_commit);
        }
        return finish(St::Committed, RecordStatus::Committed);
    }

    void Signal(u64 key) {
        std::scoped_lock lock{m};
        if (!IsSignalled(key)) {
            signalled.push_back(key);
        }
        if (signalled.size() > 4096) { // (bounded: the oldest keys go; their waiters were declared long before)
            signalled.erase(signalled.begin(), signalled.begin() + 2048);
        }
    }
    void Retire(Ticket t) {
        {
            std::scoped_lock lock{m};
            if (Rec* r = Find(t.id); r != nullptr) {
                if (!Started(r->st)) {
                    CancelLocked(*r, "retired_unstarted");
                }
                r->retire = true;
            }
        }
        Poll();
    }
    void Cancel(Ticket t) {
        std::scoped_lock lock{m};
        if (Rec* r = Find(t.id); r != nullptr) {
            r->cancel.store(true, std::memory_order_release);
            CancelLocked(*r, "cancelled");
        }
    }
    u64 CancelWhere(bool (*pred)(const Rec&, u64), u64 arg, const char* reason) {
        std::scoped_lock lock{m};
        const u64 before = cancelled;
        for (auto& [id, r] : recs) {
            if (pred(*r, arg)) {
                r->cancel.store(true, std::memory_order_release);
                CancelLocked(*r, reason);
            }
        }
        return cancelled - before; // (cascades included)
    }
    void SetLoadEpoch(u64 e) {
        {
            std::scoped_lock lock{m};
            epoch = e;
            load_frame = be.frame();
            latest.clear();
        }
        CancelWhere([](const Rec& r, u64 e) { return r.unit.version.load_epoch != e; }, e, "reload");
        Poll();
    }
    void OnResize() {
        const u64 n = CancelWhere([](const Rec&, u64) { return true; }, 0, "resize");
        {
            std::scoped_lock lock{m};
            ++resizes, resize_cancelled += n;
        }
        Poll();
    }
    u32 Teardown() {
        const u64 n = CancelWhere([](const Rec&, u64) { return true; }, 0, "teardown");
        {
            std::scoped_lock lock{m};
            for (auto& [id, r] : recs) {
                r->retire = true;
            }
        }
        Poll();
        std::scoped_lock lock{m};
        ++teardowns, teardown_cancelled += n, teardown_held = recs.size();
        return static_cast<u32>(recs.size());
    }

    /// Releases the units whose work the GPU finished (a unit with no recorded step as soon as it is retired)
    u32 Poll() {
        std::vector<std::shared_ptr<const void>> drop; // (released outside the lock: an input's destructor may be heavy)
        u32 n = 0;
        {
            std::scoped_lock lock{m};
            const u64 frame = be.frame();
            for (auto it = recs.begin(); it != recs.end();) {
                Rec& r = *it->second;
                if (r.st == St::Recording || r.st == St::Declared) {
                    ++it;
                    continue;
                }
                bool release = false;
                if (r.recorded == 0) {
                    release = r.retire;
                } else {
                    if (be.release_after != nullptr && r.tr.game_release_ns == 0 && !r.release_lost) { // the named decision's time (issue 74 graphics release)
                        u64 ns = 0;
                        bool deferred = false;
                        if (be.release_after(r.tr.release_seq0, ns, deferred)) {
                            r.tr.game_release_ns = ns, r.tr.game_release_frame = frame, r.tr.game_release_deferred = deferred;
                            ReleaseStats& rs = release_stats[r.tr.category];
                            ++rs.units;
                            rs.deferred += deferred ? 1 : 0;
                            ++rs.lag_flips[std::min<u64>(frame - r.tr.commit_frame, 3)];
                            if (ns >= r.tr.commit_ns) { // native readiness (the commit) came first: the release decision held the unit this long
                                const u64 d = ns - r.tr.commit_ns;
                                ++rs.native_earlier, rs.earlier_sum_ns += d, rs.earlier_max_ns = std::max(rs.earlier_max_ns, d);
                            } else { // the game's submit came first: the stream waited at the unit's placeholder (the unit was on the release's path)
                                const u64 d = r.tr.commit_ns - ns;
                                ++rs.game_waited_for_unit, rs.waited_sum_ns += d, rs.waited_max_ns = std::max(rs.waited_max_ns, d);
                            }
                        } else if (frame > r.tr.commit_frame + 32) {
                            r.release_lost = true; // (out of the release ring: counted)
                            ++release_stats[r.tr.category].lost;
                        }
                    }
                    if (be.gpu_submit_ns != nullptr && r.tr.gpu_submit_ns == 0 && r.tr.actual != 0) {
                        u64 ns = 0;
                        if (be.gpu_submit_ns(r.tr.actual, ns)) {
                            r.tr.gpu_submit_ns = ns;
                            ReleaseStats& rs = release_stats[r.tr.category];
                            ++rs.gpu_n;
                            rs.release_to_gpu_sum_ns += r.tr.game_release_ns != 0 && ns > r.tr.game_release_ns ? ns - r.tr.game_release_ns : 0;
                            const u64 c2g = ns > r.tr.commit_ns ? ns - r.tr.commit_ns : 0;
                            rs.commit_to_gpu_sum_ns += c2g, rs.commit_to_gpu_max_ns = std::max(rs.commit_to_gpu_max_ns, c2g);
                        }
                    }
                    if (r.tr.submit_frame == 0 && frame > r.tr.commit_frame) { // the game's submit that released the work went (issue 74)
                        r.tr.submit_frame = frame, r.tr.submit_ns = NowNs();
                        const u64 early = r.tr.submit_ns > r.tr.commit_ns ? r.tr.submit_ns - r.tr.commit_ns : 0;
                        ++early_n, early_sum_ns += early, early_max_ns = std::max(early_max_ns, early);
                    }
                    if (!r.fenced && frame >= r.tr.commit_frame + FenceFlips) {
                        r.fenced = true;
                        r.tr.fence = be.last_value();
                    }
                    const u64 completed = be.completed();
                    if (r.probe != nullptr && !r.probe_done) { // the value the unit's command buffer actually went out with
                        const u64 v = r.probe->load(std::memory_order_acquire);
                        const u64 actual = v == 0 ? ~0ull : v >= TicketBase ? (be.resolve != nullptr ? be.resolve(v) : ~0ull) : v;
                        if (actual != ~0ull && actual != 0) {
                            r.probe_done = true;
                            r.tr.actual = actual, r.tr.actual_frame = frame;
                            ++probes_resolved;
                            ++lag_known_flips[std::min<u64>(frame - r.tr.commit_frame, 7)];
                        } else if (frame > r.tr.commit_frame + ProbeLostFlips) {
                            r.probe_done = true; // (given up: the fence alone decides; counted)
                            ++probes_lost;
                        }
                    }
                    if (r.tr.actual != 0 && r.fenced && !r.slack_noted) { // was the 2-flip fence at or past the actual value?
                        r.slack_noted = true;
                        const s64 slack = static_cast<s64>(r.tr.fence) - static_cast<s64>(r.tr.actual);
                        fence_short += slack < 0 ? 1 : 0;
                        fence_slack_min = std::min(fence_slack_min, slack);
                        fence_slack_sum += slack > 0 ? static_cast<u64>(slack) : 0;
                    }
                    if (r.tr.actual != 0 && r.tr.complete_frame == 0 && completed >= r.tr.actual) {
                        r.tr.complete_frame = frame, r.tr.complete_ns = NowNs();
                        ++lag_complete_flips[std::min<u64>(frame - r.tr.commit_frame, 7)];
                        const u64 ns = r.tr.complete_ns > r.tr.commit_ns ? r.tr.complete_ns - r.tr.commit_ns : 0;
                        complete_ns_sum += ns, complete_ns_max = std::max(complete_ns_max, ns);
                    }
                    // released once the GPU passed the fence and, when measured, the actual value too (whichever is later)
                    release = r.retire && r.fenced && (r.probe == nullptr || r.probe_done) && completed >= std::max(r.tr.fence, r.tr.actual);
                }
                if (!release) {
                    ++it;
                    continue;
                }
                r.tr.released_ns = NowNs();
                r.tr.final = r.st;
                done.push_back(std::move(r.tr));
                if (done.size() > TraceKeep) {
                    done.pop_front();
                }
                drop.push_back(std::move(r.input));
                it = recs.erase(it);
                ++released, ++n;
            }
        }
        drop.clear();
        return n;
    }

    nlohmann::json Report() {
        std::scoped_lock lock{m};
        nlohmann::json j;
        j["on"] = live ? On() : true;
        j["blocked"] = blocked;
        j["block_reason"] = block_reason;
        j["inject_fail"] = inject == 0 ? "off" : inject == 1 ? "first" : inject == 2 ? "middle" : "last";
        j["audit"] = audit;
        j["workers"] = workers;
        j["live"] = recs.size();
        j["max_live"] = max_live;
        j["declared"] = declared_n;
        j["released"] = released;
        j["cancelled"] = cancelled;
        j["cascade_cancels"] = cascade_cancels;
        j["merged_preflight"] = {{"on", merged}, {"units", merged_units}, {"rejected_in_record", merged_rejects}, {"unstaged_preflights", merged_unstaged_preflights}};
        j["resize"] = {{"calls", resizes}, {"cancelled", resize_cancelled}, {"requests", ResizeRequests()}};
        j["teardown"] = {{"calls", teardowns}, {"cancelled", teardown_cancelled}, {"held_after", teardown_held}};
        j["wrong_worker"] = wrong_worker;
        j["undeclared_uses"] = undeclared_uses.load();
        j["audit_index"] = {{"mode", audit_index}, {"units_indexed", ai_units_indexed.load()}, {"units_unsorted_original_scan", ai_units_unsorted.load()},
                            {"units_ineligible_original_scan", ai_units_ineligible.load()}, {"differential_probes", ai_probes.load()},
                            {"differential_uncheckable_zero", ai_uncheckable_zero.load()}, {"differential_disagreements_must_be_0", ai_disagreements.load()}};
        j["tail_omitted"] = tail_omitted;
        nlohmann::json rf, st;
        for (size_t i = 0; i < refused.size(); ++i) {
            if (refused[i] != 0) {
                rf[RefusalName(static_cast<Refusal>(i))] = refused[i];
            }
        }
        for (size_t i = 0; i < status.size(); ++i) {
            if (status[i] != 0) {
                st[StatusName(static_cast<RecordStatus>(i))] = status[i];
            }
        }
        j["refused"] = rf;
        j["record"] = st;
        j["edges"] = {{"native", edges_native}, {"coord", edges_coord}, {"split_by_rect", edges_rect_split}, {"native_only_must_be_0", edges_native_only}};
        j["drop_classes"] = {{"tolerated_during_load", fail_tolerated_load}, {"tolerated_steady", fail_tolerated_steady}, {"injected", fail_injected},
                             {"real_failure", fail_real}, {"rejected_after_preflight", fail_rejected_late}, {"consecutive_real", consecutive_failures}};
        j["staging"] = {{"staged_commits", staged_commits}, {"staged_discards", staged_discards}, {"discarded_jobs", discarded_jobs},
                        {"unstaged_units", unstaged}, {"split_must_be_0", stage_split}};
        if (live) {
            j["staging"]["stream"] = Core::Vkb::Stream::StageReport();
        }
        j["fence_probe"] = {{"probes", probes}, {"resolved", probes_resolved}, {"lost", probes_lost}, {"fence_flips", FenceFlips},
                            {"fence_short_must_be_0", fence_short}, {"fence_minus_actual_min", fence_slack_min == INT64_MAX ? 0 : fence_slack_min},
                            {"fence_minus_actual_mean", probes_resolved ? fence_slack_sum / probes_resolved : 0},
                            {"value_known_after_flips", lag_known_flips}, {"completed_after_flips", lag_complete_flips},
                            {"complete_after_commit_mean_us", probes_resolved ? complete_ns_sum / probes_resolved / 1000 : 0},
                            {"complete_after_commit_max_us", complete_ns_max / 1000}};
        {
            nlohmann::json rel = nlohmann::json::object();
            constexpr const char* names[] = {"steady", "load_window", "after_failure"};
            for (u32 i = 0; i < 3; ++i) {
                const ReleaseStats& rs = release_stats[i];
                rel[names[i]] = {{"units", rs.units},
                                 {"native_ready_first", rs.native_earlier},
                                 {"held_by_release_mean_us", rs.native_earlier ? rs.earlier_sum_ns / rs.native_earlier / 1000 : 0},
                                 {"held_by_release_max_us", rs.earlier_max_ns / 1000},
                                 {"release_waited_for_unit", rs.game_waited_for_unit},
                                 {"waited_mean_us", rs.game_waited_for_unit ? rs.waited_sum_ns / rs.game_waited_for_unit / 1000 : 0},
                                 {"waited_max_us", rs.waited_max_ns / 1000},
                                 {"release_deferred_by_label", rs.deferred},
                                 {"release_frame_minus_commit_frame", {{"0", rs.lag_flips[0]}, {"1", rs.lag_flips[1]}, {"2", rs.lag_flips[2]}, {"more", rs.lag_flips[3]}}},
                                 {"lost", rs.lost},
                                 {"gpu_submits", rs.gpu_n},
                                 {"release_to_gpu_submit_mean_us", rs.gpu_n ? rs.release_to_gpu_sum_ns / rs.gpu_n / 1000 : 0},
                                 {"commit_to_gpu_submit_mean_us", rs.gpu_n ? rs.commit_to_gpu_sum_ns / rs.gpu_n / 1000 : 0},
                                 {"commit_to_gpu_submit_max_us", rs.commit_to_gpu_max_ns / 1000}};
            }
            j["release_decision"] = {{"decision", "issue74.graphics_release_at_SubmitAndFlip (Stream::SubmitQueue(0)); evidence only, nothing replaced"},
                                     {"native_readiness", "the unit's commit (declared prerequisites committed, external waits signalled, staged jobs in the stream)"},
                                     {"by_category", rel}};
        }
        j["would_release_early"] = {{"units", early_n}, {"mean_us", early_n ? early_sum_ns / early_n / 1000 : 0}, {"max_us", early_max_ns / 1000}};
        nlohmann::json tr = nlohmann::json::array();
        const auto rel = [](u64 t, u64 base) -> s64 { return t == 0 || base == 0 ? -1 : static_cast<s64>((t - base) / 1000); };
        for (const Trace& t : done) {
            const u64 b = t.published_ns != 0 ? t.published_ns : t.declared_ns;
            tr.push_back({{"id", t.id}, {"view", t.view}, {"slot", t.slot}, {"version", {t.version.load_epoch, t.version.frame, t.version.seq}},
                          {"final", StNames[static_cast<size_t>(t.final)]}, {"reason", t.reason}, {"worker", t.worker}, {"steps", t.steps},
                          {"recorded", t.recorded}, {"deps", t.deps}, {"waits", t.waits}, {"declared_us", rel(t.declared_ns, b)}, {"ready_us", rel(t.ready_ns, b)},
                          {"assigned_us", rel(t.assigned_ns, b)}, {"first_record_us", rel(t.first_record_ns, b)}, {"commit_us", rel(t.commit_ns, b)},
                          {"submit_us", rel(t.submit_ns, b)}, {"released_us", rel(t.released_ns, b)}, {"commit_frame", t.commit_frame},
                          {"submit_frame", t.submit_frame}, {"fence", t.fence},
                          {"actual", t.actual}, {"actual_frame", t.actual_frame}, {"complete_frame", t.complete_frame}, {"staged", t.staged},
                          {"game_release_us", rel(t.game_release_ns, b)}, {"game_release_frame", t.game_release_frame},
                          {"game_release_deferred", t.game_release_deferred}, {"gpu_submit_us", rel(t.gpu_submit_ns, b)}, {"category", t.category}});
        }
        j["traces"] = tr;
        return j;
    }
    std::string TraceBlock() {
        std::scoped_lock lock{m};
        std::string s = "C8 graph trace (us from publication; -1 not reached)\n"
                        "  id view slot  epoch.frame.seq  final         worker  publ  decl  ready  assign  first  commit  submit  retire  fence  actual  known+f  done+f  staged\n";
        const auto rel = [](u64 t, u64 base) -> s64 { return t == 0 || base == 0 ? -1 : static_cast<s64>((t - base) / 1000); };
        for (const Trace& t : done) {
            const u64 b = t.published_ns != 0 ? t.published_ns : t.declared_ns;
            s += fmt::format("  {:>2} {:>4} {:>4}  {}.{}.{}  {:<12} {:>6}  {:>4}  {:>4}  {:>5}  {:>6}  {:>5}  {:>6}  {:>6}  {:>6}  {:>5}  {:>6}  {:>7}  {:>6}  {:>6}{}{}\n", t.id, t.view, t.slot,
                             t.version.load_epoch, t.version.frame, t.version.seq, StNames[static_cast<size_t>(t.final)],
                             t.worker == NoWorker ? -1 : static_cast<s64>(t.worker), t.published_ns != 0 ? 0 : -1, rel(t.declared_ns, b),
                             rel(t.ready_ns, b), rel(t.assigned_ns, b), rel(t.first_record_ns, b), rel(t.commit_ns, b), rel(t.submit_ns, b),
                             rel(t.released_ns, b), t.fence, t.actual, t.actual_frame ? static_cast<s64>(t.actual_frame - t.commit_frame) : -1,
                             t.complete_frame ? static_cast<s64>(t.complete_frame - t.commit_frame) : -1, t.staged ? "yes" : "no",
                             t.reason.empty() ? "" : "  ", t.reason);
        }
        return s;
    }
};

Instance& Global() {
    static Instance g{nullptr};
    return g;
}
u64 OldestUnrecordedFrame() {
    Instance& g = Global();
    std::scoped_lock lock{g.m};
    u64 oldest = ~0ull;
    for (const auto& [id, r] : g.recs) {
        if (r->st == St::Declared || r->st == St::Recording) {
            oldest = std::min(oldest, r->declared_frame);
        }
    }
    return oldest;
}

} // namespace

bool On() {
    static const bool on = [] { const char* e = std::getenv("TLG_C8_SPOT_VIEW"); return e != nullptr && e[0] == '1'; }();
    return on;
}
const char* RefusalName(Refusal r) {
    constexpr const char* n[] = {"none", "off", "blocked", "no_input", "stale_epoch", "stale_version", "stale_generation", "empty", "capacity"};
    static_assert(std::size(n) == static_cast<size_t>(Refusal::Count));
    return r < Refusal::Count ? n[static_cast<size_t>(r)] : "?";
}
const char* StatusName(RecordStatus s) {
    constexpr const char* n[] = {"not_ready", "wrong_worker", "cancelled", "refused", "failed_clean", "partial", "committed"};
    static_assert(std::size(n) == static_cast<size_t>(RecordStatus::Count));
    return s < RecordStatus::Count ? n[static_cast<size_t>(s)] : "?";
}
Ticket Declare(std::shared_ptr<const void> input, Unit&& unit, Refusal* why) {
    return Global().Declare(std::move(input), std::move(unit), why);
}
bool Ready(Ticket t) {
    return Global().Ready(t);
}
WorkerId Assign(Ticket t) {
    return Global().Assign(t);
}
Ticket Next(WorkerId w) {
    return Global().Next(w);
}
RecordResult Record(Ticket t, WorkerId w) {
    RecordResult r = Global().Record(t, w);
    Global().Poll();
    return r;
}
void Signal(u64 key) {
    Global().Signal(key);
}
void Retire(Ticket t) {
    Global().Retire(t);
}
u32 Poll() {
    return Global().Poll();
}
void Cancel(Ticket t) {
    Global().Cancel(t);
}
void SetLoadEpoch(u64 epoch) {
    Global().SetLoadEpoch(epoch);
    Core::Vkb::Graphics::PortReuseRetireAll(); // r3m3: a level load retires the cross-frame resolved draws
}
void OnResize() {
    Global().OnResize();
    Core::Vkb::Graphics::PortReuseRetireAll(); // r3m3: so does a resize (the targets are recreated)
}
u32 Teardown() {
    return Global().Teardown();
}
void Unblock() {
    std::scoped_lock lock{Global().m};
    Global().blocked = false;
    Global().block_reason.clear();
}
bool Blocked() {
    std::scoped_lock lock{Global().m};
    return Global().blocked;
}
void SetInjectFail(u32 where) {
    std::scoped_lock lock{Global().m};
    Global().inject = std::min(where, 3u);
}
void SetGenerationCheck(bool (*current)(const Access&)) {
    std::scoped_lock lock{Global().m};
    Global().be.generation_current = current;
}
void SetWorkerLoad(u32 (*load)(WorkerId)) {
    std::scoped_lock lock{Global().m};
    Global().external_load = load;
}
void SetWorkers(u32 n) {
    std::scoped_lock lock{Global().m};
    Global().workers = std::clamp(n, 1u, 16u);
}
nlohmann::json Report() {
    nlohmann::json j = Global().Report();
    j["guest_reads"] = Reads::Report(); // r3g5 H1
    return j;
}
namespace {
std::atomic<u32> g_resize_engine{0};
std::atomic<u64> g_resize_requests{0};
} // namespace
void RequestResize(bool engine) {
    g_resize_requests.fetch_add(1, std::memory_order_relaxed);
    if (engine) {
        g_resize_engine.store(1, std::memory_order_release); // (the view scan calls OnResize, then re-creates the targets)
    } else {
        OnResize();
    }
}
bool TakeResizeRequest() {
    return g_resize_engine.load(std::memory_order_relaxed) != 0 && g_resize_engine.exchange(0, std::memory_order_acq_rel) != 0;
}
u64 ResizeRequests() {
    return g_resize_requests.load(std::memory_order_relaxed);
}
std::string TraceBlock() {
    return Global().TraceBlock();
}

// ------------------------------------------------------------------------------------------------ self-test (offline: fake draws, fake clock)
bool DeclaredLinear(const std::vector<Access>& a, u64 id, bool write) {
    if (id == 0) {
        return true; // (not identified by the producer: not checkable)
    }
    for (const Access& x : a) {
        if (x.resource_id == id && (x.write || !write)) {
            return true;
        }
    }
    return false;
}
bool DeclaredIndexed(const std::vector<Access>& a, u64 id, bool write) {
    if (id == 0) {
        return true;
    }
    auto it = std::lower_bound(a.begin(), a.end(), id, [](const Access& x, u64 v) { return x.resource_id < v; });
    for (; it != a.end() && it->resource_id == id; ++it) { // (any equal entry for a read; one with write permission for a write, duplicates included)
        if (it->write || !write) {
            return true;
        }
    }
    return false;
}
bool AccessesSortedById(const std::vector<Access>& a) {
    return std::is_sorted(a.begin(), a.end(), [](const Access& x, const Access& y) { return x.resource_id < y.resource_id; });
}
namespace {
struct Fake {
    static inline std::atomic<u64> frame{1}, last_value{0}, completed{0};
    static inline std::atomic<u32> drawn{0};
    static inline thread_local u32 drop_every = 0; ///< this thread's fake draws drop every Nth (the TLG_C8_INJECT_DROP shape, per thread)
    static inline thread_local u32 drop_count = 0;
    static inline std::atomic<u64> stale_id{0};
    static bool CanDraw(const G::DrawDesc&, G::NativeWhy*) {
        return true;
    }
    static inline thread_local G::NativeDrop drop_kind = G::NativeDrop::Other; ///< the fake drop's class: Image (tolerated) or Other
    static inline thread_local bool drop_injected = true;
    // a fake stream with private staging (Stream::StageBegin / StageCommit / StageDiscard's contract)
    static inline thread_local bool staging = false;
    static inline thread_local u32 staged = 0;
    static inline std::atomic<u32> streamed{0}, commits{0};
    static inline std::shared_ptr<std::atomic<u64>> last_probe;
    static inline std::atomic<u64> resolved{~0ull};
    static G::DrawResult Draw(const G::DrawDesc&, const G::Site&) {
        drawn.fetch_add(1);
        if (drop_every != 0 && ++drop_count >= drop_every) {
            drop_count = 0;
            return G::DrawResult{G::DrawOutcome::Dropped, G::NativeWhy::Count, 1, drop_kind, 0, drop_injected};
        }
        if (staging) {
            ++staged;
        } else {
            streamed.fetch_add(1);
        }
        return G::DrawResult{G::DrawOutcome::Recorded, G::NativeWhy::Count, 1};
    }
    static bool StageBegin() {
        if (staging) {
            return false;
        }
        staging = true, staged = 0;
        return true;
    }
    static u32 StageCommit(bool* split) {
        staging = false, *split = false;
        const u32 n = staged;
        staged = 0;
        streamed.fetch_add(n), commits.fetch_add(1);
        return n;
    }
    static u32 StageDiscard() {
        staging = false;
        const u32 n = staged;
        staged = 0;
        return n;
    }
    static void FlushBatch() {}
    static void Probe(std::shared_ptr<std::atomic<u64>> slot) {
        last_probe = std::move(slot);
        if (staging) {
            ++staged;
        } else {
            streamed.fetch_add(1);
        }
    }
    static u64 Resolve(u64 v) {
        return v >= TicketBase ? resolved.load() : v;
    }
    static u64 Frame() {
        return frame.load();
    }
    static u64 LastValue() {
        return last_value.load();
    }
    static u64 Completed() {
        return completed.load();
    }
    static bool GenCurrent(const Access& a) {
        return a.resource_id != stale_id.load();
    }
};
constexpr u64 Atlas = 0xA71A5, Material = 0x3A7E, Other = 0x07E2;
G::DrawDesc FakeDraw() {
    G::DrawDesc d;
    d.kind = 1, d.count = 3;
    d.dsv.id = Atlas;
    return d;
}
Unit FakeUnit(u32 slot, u64 frame, u32 draws, bool write_atlas, Rect rect, u64 epoch = 1) {
    Unit u;
    u.version = Version{epoch, frame, slot};
    u.view = 0, u.slot = slot;
    for (u32 i = 0; i < draws; ++i) {
        u.draws.push_back(FakeDraw());
    }
    u.accesses.push_back(Access{Atlas, 0, 0, 0, rect, write_atlas, 0});
    u.accesses.push_back(Access{Material, 0, 0, 256, {}, false, 0});
    u.published_ns = NowNs();
    return u;
}
} // namespace

std::string SelfTest() {
    Backend fb{};
    fb.can_draw = Fake::CanDraw, fb.draw = Fake::Draw, fb.frame = Fake::Frame, fb.last_value = Fake::LastValue, fb.completed = Fake::Completed;
    fb.generation_current = Fake::GenCurrent;
    std::string log;
    u32 fails = 0;
    const auto check = [&](bool ok, const std::string& what) {
        log += fmt::format("  [{}] {}\n", ok ? "ok" : "FAIL", what);
        fails += ok ? 0 : 1;
    };
    const Rect slot0{0, 0, 512, 512}, slot1{512, 0, 512, 512};
    const auto input = [] { return std::make_shared<const std::vector<u8>>(4096, u8{7}); };
    Fake::frame = 1, Fake::last_value = 0, Fake::completed = 0;

    { // 1. readiness from declared accesses; atlas sub-rectangles; worker choice before recording
        Instance g{&fb};
        g.workers = 2;
        const Ticket a = g.Declare(input(), FakeUnit(0, 1, 3, true, slot0), nullptr);   // writes slot 0
        Unit ub = FakeUnit(0, 1, 1, false, slot0);
        ub.view = 1;                                                                    // reads slot 0 (the first lighting read)
        const Ticket b = g.Declare(input(), std::move(ub), nullptr);
        const Ticket c = g.Declare(input(), FakeUnit(1, 1, 2, true, slot1), nullptr);   // writes slot 1: independent
        check(a && b && c, "three units declared");
        check(g.Ready(a) && !g.Ready(b) && g.Ready(c), "delayed prerequisite A blocks dependent B; independent C (other slot rect) is ready");
        check(g.edges_rect_split >= 1 && g.edges_native_only == 0, fmt::format("census: whole-image edges split by rect {} (native-only {})", g.edges_rect_split, g.edges_native_only));
        const WorkerId wa = g.Assign(a), wc = g.Assign(c);
        check(wa != NoWorker && wc != NoWorker && wa != wc, fmt::format("worker chosen before recording: A on {}, C on {}", wa, wc));
        const u32 before = Fake::drawn.load();
        check(g.Record(c, wa).status == RecordStatus::WrongWorker && Fake::drawn.load() == before, "recording on the wrong worker is refused with no draw");
        check(g.Record(c, wc).status == RecordStatus::Committed, "C recorded while A is still delayed");
        check(!g.Ready(b), "B still blocked after C commits");
        check(g.Record(a, wa).status == RecordStatus::Committed && g.Ready(b), "A commits; B becomes ready");
        check(g.Record(b, g.Assign(b)).status == RecordStatus::Committed, "B commits after A (stream order = GPU order)");
        check(g.Record(a, wa).status == RecordStatus::NotReady && g.Record(a, wa).reason == "committed", "a committed unit is never recorded again");
    }
    { // 2. external prerequisites (shared atlas operations)
        Instance g{&fb};
        Unit u = FakeUnit(0, 1, 1, true, slot0);
        u.waits = {0xC1EA4};
        const Ticket t = g.Declare(input(), std::move(u), nullptr);
        check(!g.Ready(t), "external prerequisite pending: not ready");
        g.Signal(0xC1EA4);
        check(g.Ready(t), "after Signal: ready");
    }
    for (u32 where = 1; where <= 3; ++where) { // 3. fault injection first / middle / last (5 draws)
        Instance g{&fb};
        g.inject = where;
        const Ticket t = g.Declare(input(), FakeUnit(0, 1, 5, true, slot0), nullptr);
        Unit ud = FakeUnit(0, 1, 1, false, slot0);
        ud.view = 1;
        const Ticket dep = g.Declare(input(), std::move(ud), nullptr);
        const u32 before = Fake::drawn.load();
        const RecordResult r = g.Record(t, g.Assign(t));
        const u32 issued = Fake::drawn.load() - before;
        const char* name = where == 1 ? "first" : where == 2 ? "middle" : "last";
        if (where == 1) {
            check(r.status == RecordStatus::FailedClean && r.recorded == 0 && r.fallback && issued == 0 && !g.blocked,
                  fmt::format("inject first: failed_clean, nothing issued, fallback once, path open ({})", r.reason));
        } else {
            const u32 at = where == 2 ? 2 : 4;
            check(r.status == RecordStatus::Partial && r.recorded == at && issued == at && !r.fallback && r.tail_omitted == 4 - at && !g.blocked,
                  fmt::format("inject {} (unstaged): partial after {} draws, no fallback (no replay), tail {} reported not issued; an injected drop does not block",
                              name, r.recorded, r.tail_omitted));
        }
        check(g.Record(t, g.Assign(t)).status == RecordStatus::NotReady && Fake::drawn.load() - before == issued, fmt::format("inject {}: unit not replayed", name));
        check(g.Record(dep, 0).status == RecordStatus::Cancelled, fmt::format("inject {}: the dependent is cancelled before it starts", name));
    }
    { // 4. two workers, one fails: the other's result stays Committed (per-thread attribution)
        Instance g{&fb};
        g.workers = 2;
        const Ticket t0 = g.Declare(input(), FakeUnit(0, 1, 6, true, slot0), nullptr);
        const Ticket t1 = g.Declare(input(), FakeUnit(1, 1, 6, true, slot1), nullptr);
        const WorkerId w0 = g.Assign(t0), w1 = g.Assign(t1);
        RecordResult r0{}, r1{};
        std::thread th0([&] { Fake::drop_every = 3; r0 = g.Record(t0, w0); Fake::drop_every = 0; });
        std::thread th1([&] { r1 = g.Record(t1, w1); });
        th0.join(), th1.join();
        check(r0.status == RecordStatus::Partial && r0.recorded == 2 && r1.status == RecordStatus::Committed && r1.recorded == 6,
              fmt::format("worker {} drops at its 3rd draw (partial {}), worker {} committed all 6", w0, r0.recorded, w1));
    }
    { // 5. retirement after GPU completion; the input is released then, not before
        Instance g{&fb};
        Fake::frame = 10, Fake::last_value = 40, Fake::completed = 39;
        auto in = input();
        const std::weak_ptr<const std::vector<u8>> weak = in;
        const Ticket t = g.Declare(std::move(in), FakeUnit(0, 10, 2, true, slot0), nullptr);
        check(g.Record(t, g.Assign(t)).Success(), "committed at frame 10");
        g.Poll();
        check(!weak.expired(), "frame 10: held (the game's submit has not gone)");
        Fake::frame = 11, Fake::last_value = 45;
        g.Poll();
        check(!weak.expired(), "frame 11: submit seen, fence not sampled yet: held");
        Fake::frame = 12, Fake::last_value = 50;
        g.Poll();
        check(!weak.expired(), "frame 12: fence 50 sampled, GPU at 39: held");
        Fake::completed = 49;
        g.Poll();
        check(!weak.expired(), "GPU at 49 < 50: held");
        Fake::completed = 50;
        check(g.Poll() == 1 && weak.expired() && g.recs.empty(), "GPU at 50: released (input freed)");
        check(g.early_n == 1, "rev. 3 §5: native readiness vs the game's submit logged");
        // a hold unit is kept until Retire even after its GPU work completed
        auto in2 = input();
        const std::weak_ptr<const std::vector<u8>> weak2 = in2;
        Unit uh = FakeUnit(0, 13, 1, true, slot0);
        uh.hold = true;
        const Ticket h = g.Declare(std::move(in2), std::move(uh), nullptr);
        check(g.Record(h, g.Assign(h)).Success(), "hold unit committed at frame 12");
        Fake::frame = 20, Fake::last_value = 60, Fake::completed = 60;
        g.Poll();
        check(!weak2.expired(), "hold unit: kept until its owner retires it");
        g.Retire(h);
        check(weak2.expired(), "hold unit: released at Retire once the GPU is done");
    }
    { // 6. stale inputs, cancellation, reload, resize, teardown, bounds
        Instance g{&fb};
        Fake::frame = 30, Fake::last_value = 70, Fake::completed = 70;
        Refusal why{};
        check(!g.Declare(nullptr, FakeUnit(0, 1, 1, true, slot0), &why) && why == Refusal::NoInput, "an unretained input is refused");
        check(!!g.Declare(input(), FakeUnit(0, 5, 1, true, slot0), &why), "version 1.5 declared");
        check(!g.Declare(input(), FakeUnit(0, 4, 1, true, slot0), &why) && why == Refusal::StaleVersion, "an older version of the same view/slot is refused");
        check(!g.Declare(input(), FakeUnit(0, 5, 1, true, slot0), &why) && why == Refusal::StaleVersion, "the same version again is refused");
        Fake::stale_id = Material;
        check(!g.Declare(input(), FakeUnit(1, 6, 1, true, slot1), &why) && why == Refusal::StaleGeneration, "a stale generation is refused");
        Fake::stale_id = 0;
        auto in = input();
        const std::weak_ptr<const std::vector<u8>> weak = in;
        const Ticket c = g.Declare(std::move(in), FakeUnit(1, 7, 1, true, slot1), nullptr);
        g.Cancel(c);
        const RecordResult rc = g.Record(c, 0);
        g.Poll();
        check(rc.status == RecordStatus::Cancelled && rc.fallback && weak.expired(), "cancelled before start: fallback, input released at once");
        Unit undeclared = FakeUnit(1, 8, 1, true, slot1);
        undeclared.draws[0].rtv_count = 1, undeclared.draws[0].rtv[0].id = Other;
        const Ticket ud = g.Declare(input(), std::move(undeclared), nullptr);
        const RecordResult rud = g.Record(ud, g.Assign(ud));
        check(rud.status == RecordStatus::Refused && rud.fallback && rud.recorded == 0, fmt::format("an undeclared target is refused in the preflight ({})", rud.reason));
        const Ticket old = g.Declare(input(), FakeUnit(2, 9, 1, true, Rect{0, 512, 512, 512}, 1), nullptr);
        g.SetLoadEpoch(2);
        check(g.Record(old, 0).status == RecordStatus::Cancelled, "reload: an unstarted unit of the old epoch is cancelled");
        check(!g.Declare(input(), FakeUnit(0, 10, 1, true, slot0, 1), &why) && why == Refusal::StaleEpoch, "reload: the old epoch is refused");
        const Ticket rs = g.Declare(input(), FakeUnit(0, 11, 1, true, slot0, 2), nullptr);
        g.OnResize();
        check(g.Record(rs, 0).status == RecordStatus::Cancelled, "resize: an unstarted unit is cancelled");
        const Ticket live1 = g.Declare(input(), FakeUnit(0, 12, 1, true, slot0, 2), nullptr);
        check(g.Record(live1, g.Assign(live1)).Success(), "a committed unit before teardown");
        Fake::last_value = 80;
        const Ticket pend = g.Declare(input(), FakeUnit(1, 12, 1, true, slot1, 2), nullptr);
        (void)pend;
        const u32 held = g.Teardown();
        check(held == 1, fmt::format("teardown: unstarted cancelled and released, the committed one held for the GPU ({} held)", held));
        Fake::frame = 40, Fake::completed = 80;
        check(g.Teardown() == 0 && g.recs.empty(), "teardown after the GPU idles: nothing held");
        u32 accepted = 0;
        for (u32 i = 0; i < MaxLive + 4; ++i) {
            Unit u = FakeUnit(i, 100 + i, 1, false, Rect{i, 0, 1, 1}, 2);
            if (g.Declare(input(), std::move(u), &why)) {
                ++accepted;
            }
        }
        check(accepted == MaxLive && why == Refusal::Capacity, fmt::format("bounded: {} live units, then capacity refusals", accepted));
        g.Teardown();
    }
    Backend fs = fb; // the same fakes plus a private stage, a fence probe and ticket resolution
    fs.stage_begin = Fake::StageBegin, fs.stage_commit = Fake::StageCommit, fs.stage_discard = Fake::StageDiscard, fs.flush_batch = Fake::FlushBatch;
    fs.probe = Fake::Probe, fs.resolve = Fake::Resolve;
    Fake::frame = 1, Fake::last_value = 0, Fake::completed = 0;
    for (u32 where = 1; where <= 3; ++where) { // 7. staged: a drop anywhere discards the whole unit (nothing reaches the stream), the fallback runs once
        Instance g{&fs};
        g.inject = where;
        const Ticket t = g.Declare(input(), FakeUnit(0, 1, 5, true, slot0), nullptr);
        Unit ud = FakeUnit(0, 1, 1, false, slot0);
        ud.view = 1;
        const Ticket dep = g.Declare(input(), std::move(ud), nullptr);
        const u32 streamed = Fake::streamed.load(), commits = Fake::commits.load();
        const RecordResult r = g.Record(t, g.Assign(t));
        const u32 at = where == 1 ? 0 : where == 2 ? 2 : 4;
        check(r.status == RecordStatus::FailedClean && r.fallback && r.recorded == 0 && r.discarded == at && Fake::streamed.load() == streamed &&
                  Fake::commits.load() == commits && !g.blocked,
              fmt::format("staged inject {}: discarded after {} staged draws, nothing in the stream, fallback once, path open ({})", where, r.discarded, r.reason));
        check(g.Record(dep, 0).status == RecordStatus::Cancelled, "staged: the dependent of a discarded unit is cancelled before it starts");
    }
    { // 7b. staged commit: every job of the unit (draws + the probe) enters the stream in one commit
        Instance g{&fs};
        const u32 streamed = Fake::streamed.load(), commits = Fake::commits.load();
        const Ticket t = g.Declare(input(), FakeUnit(0, 1, 5, true, slot0), nullptr);
        const u32 mid_stream = Fake::streamed.load();
        const RecordResult r = g.Record(t, g.Assign(t));
        check(mid_stream == streamed && r.Success() && r.committed_jobs == 6 && !r.split && Fake::streamed.load() == streamed + 6 && Fake::commits.load() == commits + 1,
              fmt::format("staged commit: {} jobs in one commit (5 draws + fence probe)", r.committed_jobs));
    }
    { // 8. drop classes: tolerated and injected drops never block; real failures block (unstaged at once, staged after BlockAfter in a row)
        Fake::frame = 1;
        Instance g{&fb};
        Fake::drop_every = 2, Fake::drop_kind = G::NativeDrop::Image, Fake::drop_injected = false;
        const Ticket a = g.Declare(input(), FakeUnit(0, 1, 4, true, slot0), nullptr);
        const RecordResult ra = g.Record(a, g.Assign(a));
        check(ra.status == RecordStatus::Partial && ra.failure.Class() == G::DropClass::Tolerated && !g.blocked && g.fail_tolerated_load == 1,
              "unstaged tolerated (image) drop during load: partial, counted as tolerated_during_load, path open");
        Fake::drop_kind = G::NativeDrop::Other;
        const Ticket b = g.Declare(input(), FakeUnit(1, 1, 4, true, slot1), nullptr);
        const RecordResult rb = g.Record(b, g.Assign(b));
        Refusal why{};
        check(rb.status == RecordStatus::Partial && rb.failure.Class() == G::DropClass::Failure && g.blocked, "unstaged real failure after a partial commit: path blocked");
        check(!g.Declare(input(), FakeUnit(2, 2, 1, true, Rect{0, 512, 512, 512}), &why) && why == Refusal::Blocked, "blocked path refuses later units before they start");
        Instance h{&fs};
        u32 blocked_after = 0;
        for (u32 i = 0; i < BlockAfter + 1 && blocked_after == 0; ++i) {
            const Ticket t = h.Declare(input(), FakeUnit(0, 10 + i, 4, true, slot0), nullptr);
            if (!t) {
                break;
            }
            const RecordResult r = h.Record(t, h.Assign(t));
            if (r.status != RecordStatus::FailedClean) {
                break;
            }
            blocked_after = h.blocked ? i + 1 : 0;
        }
        check(blocked_after == BlockAfter, fmt::format("staged real failures: blocked after {} consecutive units (want {})", blocked_after, BlockAfter));
        Instance k{&fs};
        Fake::drop_kind = G::NativeDrop::Image;
        for (u32 i = 0; i < BlockAfter + 2; ++i) {
            const Ticket t = k.Declare(input(), FakeUnit(0, 20 + i, 4, true, slot0), nullptr);
            (void)k.Record(t, k.Assign(t));
        }
        check(!k.blocked, "staged tolerated drops, however many: never blocked");
        Fake::drop_every = 0, Fake::drop_kind = G::NativeDrop::Other, Fake::drop_injected = true;
    }
    { // 9. fence probe: the actual value decides with the fence; a short fence is counted and not trusted
        Instance g{&fs};
        Fake::frame = 50, Fake::last_value = 100, Fake::completed = 90;
        auto in = input();
        const std::weak_ptr<const std::vector<u8>> weak = in;
        const Ticket t = g.Declare(std::move(in), FakeUnit(0, 50, 2, true, slot0), nullptr);
        check(g.Record(t, g.Assign(t)).Success() && Fake::last_probe != nullptr, "probe staged with the unit");
        const auto probe = Fake::last_probe;
        g.Poll();
        probe->store(105); // the unit's command buffer went out with 105
        Fake::frame = 52, Fake::last_value = 103;
        g.Poll();
        check(g.probes_resolved == 1 && g.fence_short == 1 && g.lag_known_flips[2] == 1, "actual 105 known 2 flips after the commit; fence 103 is short (counted)");
        Fake::completed = 104;
        g.Poll();
        check(!weak.expired(), "GPU past the fence (103) but not the actual value (105): held");
        Fake::completed = 105;
        g.Poll();
        check(weak.expired() && g.lag_complete_flips[2] == 1, "GPU at 105: released; completion lag recorded");
        // a ticket (prerecorded): unknown until the stream resolves it
        const Ticket t2 = g.Declare(input(), FakeUnit(0, 60, 1, true, slot0), nullptr);
        check(g.Record(t2, g.Assign(t2)).Success(), "second unit committed at frame 52");
        Fake::last_probe->store(TicketBase + 5);
        Fake::resolved = ~0ull;
        Fake::frame = 55, Fake::last_value = 120, Fake::completed = 120;
        g.Poll();
        check(g.probes_resolved == 1 && !g.recs.empty(), "ticket not resolved yet: held");
        Fake::resolved = 110;
        g.Poll();
        check(g.probes_resolved == 2 && g.recs.empty() && g.fence_short == 1, "ticket resolved to 110 (fence 120: not short): released");
        // a probe that never runs: given up after ProbeLostFlips, the fence alone decides
        const Ticket t3 = g.Declare(input(), FakeUnit(0, 70, 1, true, slot0), nullptr);
        check(g.Record(t3, g.Assign(t3)).Success(), "third unit committed");
        Fake::frame = 55 + ProbeLostFlips + 1;
        g.Poll();
        check(g.probes_lost == 1 && g.recs.empty(), "lost probe: counted, released on the fence");
        Fake::last_probe.reset();
    }
    { // r3.2 A: the indexed declaration audit decides as the original scan (predicates; whole preflight decisions, failure and fallback)
        const auto acc = [](u64 id, bool w) { return Access{id, 0, 0, 0, {}, w, 0}; };
        const std::vector<Access> empty{}, rw{acc(Material, false), acc(Material, true)}, wr{acc(Material, true), acc(Material, false)},
            mixed{acc(Other, false), acc(Material, false), acc(Atlas, true)}, sorted_three{acc(Other, false), acc(Material, false), acc(Atlas, true)};
        check(AccessesSortedById(empty) && AccessesSortedById(rw) && AccessesSortedById(wr) && !AccessesSortedById(std::vector<Access>{acc(Atlas, true), acc(Other, false)}),
              "sortedness: empty and equal ids nondecreasing; descending ids not");
        bool same = true;
        for (const auto* v : {&empty, &rw, &wr, &sorted_three}) {
            for (const u64 id : {u64{0}, Material, Atlas, Other, u64{0x1234}}) {
                for (const bool w : {false, true}) {
                    same = same && DeclaredLinear(*v, id, w) == DeclaredIndexed(*v, id, w);
                }
            }
        }
        check(same, "predicates agree: empty, id zero, missing, duplicate mixed rights (both orders), read and write queries");
        check(DeclaredIndexed(rw, Material, true) && DeclaredIndexed(wr, Material, true) && DeclaredIndexed(empty, 0, true) && !DeclaredIndexed(empty, Material, false),
              "duplicates: a write found in either order; id zero uncheckable; missing id refused");
        (void)mixed;
        struct Outcome {
            RecordStatus status;
            std::string reason;
            u32 failed_at, drawn;
            u64 undeclared;
            bool declared;
        };
        // scenario: accesses (given order), one draw's extra binding; audit mode; index mode -> the preflight's decision
        const auto run = [&](std::vector<Access> accesses, int what, u32 audit_mode, u32 index_mode, u64 stale) {
            Instance g{&fb};
            g.audit = audit_mode, g.audit_index = index_mode;
            Unit u = FakeUnit(0, 90, 3, true, slot0);
            u.accesses = std::move(accesses);
            u.audit_index = true;
            G::DrawDesc& d = u.draws[1];
            if (what == 1) { // a shader resource not declared
                d.slots.push_back(G::SlotBinding{.stage = 1, .kind = 1, .slot = 0, .object = G::ObjectRef{.object = 1, .id = 0x1234}});
            } else if (what == 2) { // an intentionally missing target write (the target declared read-only)
                d.rtv_count = 1, d.rtv[0].id = Material;
            } else if (what == 3) { // a declared shader resource and an id-zero binding
                d.slots.push_back(G::SlotBinding{.stage = 1, .kind = 1, .slot = 0, .object = G::ObjectRef{.object = 1, .id = Material}});
                d.slots.push_back(G::SlotBinding{.stage = 1, .kind = 1, .slot = 1, .object = G::ObjectRef{.object = 2, .id = 0}});
            }
            Fake::stale_id = stale;
            const u32 before = Fake::drawn.load();
            const Ticket t = g.Declare(input(), std::move(u), nullptr);
            const RecordResult res = t ? g.Record(t, g.Assign(t)) : RecordResult{};
            Fake::stale_id = 0;
            return Outcome{res.status, res.reason, res.failed_at, Fake::drawn.load() - before, g.undeclared_uses.load(), static_cast<bool>(t)};
        };
        const std::vector<Access> good{acc(Material, false), acc(Atlas, true)}; // sorted (0x3a7e < 0xa71a5)
        const std::vector<Access> good_unsorted{acc(Atlas, true), acc(Material, false)};
        const std::vector<Access> material_rw{acc(Material, false), acc(Material, true), acc(Atlas, true)};
        u32 scenarios = 0, equal = 0;
        bool refused_ok = false, warn_ok = false, write_ok = false, stale_ok = false;
        for (const auto& [accs, what] : std::vector<std::pair<std::vector<Access>, int>>{{good, 0}, {good, 1}, {good, 2}, {good, 3}, {good_unsorted, 1}, {good_unsorted, 2},
                                                                                        {material_rw, 2}, {std::vector<Access>{acc(Material, true), acc(Material, false), acc(Atlas, true)}, 2}}) {
            for (const u32 audit_mode : {0u, 1u, 2u}) {
                for (const u64 stale : {u64{0}, Material}) {
                    const Outcome o0 = run(accs, what, audit_mode, 0, stale), o1 = run(accs, what, audit_mode, 1, stale), o2 = run(accs, what, audit_mode, 2, stale);
                    ++scenarios;
                    const auto eq = [](const Outcome& a, const Outcome& b) {
                        return a.status == b.status && a.reason == b.reason && a.failed_at == b.failed_at && a.drawn == b.drawn && a.undeclared == b.undeclared && a.declared == b.declared;
                    };
                    equal += eq(o0, o1) && eq(o0, o2) ? 1 : 0;
                    if (stale == 0 && audit_mode == 2 && what == 1 && o2.status == RecordStatus::Refused && o2.drawn == 0 && o2.reason.find("undeclared_srv") != std::string::npos) {
                        refused_ok = true;
                    }
                    if (stale == 0 && audit_mode == 1 && what == 1 && o2.status == RecordStatus::Committed && o2.undeclared == 1) {
                        warn_ok = true;
                    }
                    if (stale == 0 && audit_mode == 2 && what == 2 && accs.size() == 2 && o2.status == RecordStatus::Refused && o2.reason.find("undeclared_rtv") != std::string::npos) {
                        write_ok = true;
                    }
                    if (stale != 0 && audit_mode == 2 && o2.drawn == 0 &&
                        (!o2.declared || (o2.status == RecordStatus::Refused && o2.reason.find("stale_generation") != std::string::npos))) {
                        stale_ok = true; // (a stale generation is refused at declaration, or else first in the preflight: no draw either way)
                    }
                }
            }
        }
        check(equal == scenarios, fmt::format("whole preflight decisions identical for original / differential / indexed: {} of {} scenarios", equal, scenarios));
        check(refused_ok, "strict: an undeclared shader resource refuses the unit in its preflight with no draw (fallback)");
        check(warn_ok, "warn: the undeclared use counted, the unit committed");
        check(write_ok, "strict: a missing target write (declared read-only) refuses");
        check(stale_ok, "a stale generation refuses before the audit (declaration or preflight), no draw");
        check(true, "(the four cases above together: strict refuses with no draw (fallback), warn counts and commits, a missing target write refuses, stale generation refuses first");
    }
    return fmt::format("{} c8 graph self-test: {} failed\n", fails == 0 ? "PASS" : "FAIL", fails) + log;
}

} // namespace Core::C8::Graph

// ------------------------------------------------------------------------------------------------ C8 rev. 3 §4: /c8_bench
namespace Core::C8::Bench {
namespace {
struct PhaseStat {
    std::atomic<u64> n{0}, ns{0}, max_ns{0};
};
std::array<PhaseStat, static_cast<size_t>(Phase::Count)> phases{};
constexpr const char* PhaseNames[] = {"kick_scan", "kick_publish", "kick_build", "kick_declare", "worker_preflight", "worker_record", "worker_commit",
                                     "preflight_can_draw", "draw_lookup", "draw_decode", "draw_submit", "draw_bind", "draw_lock",
                                     "resolve_variant", "resolve_copy", "resolve_rest", "preflight_audit"};
static_assert(std::size(PhaseNames) == static_cast<size_t>(Phase::Count));
std::mutex sections_mutex;
std::vector<std::pair<const char*, nlohmann::json (*)()>> sections;
u64 Now() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
} // namespace
void Add(Phase p, u64 ns) {
    PhaseStat& st = phases[static_cast<size_t>(p)];
    st.n.fetch_add(1, std::memory_order_relaxed);
    st.ns.fetch_add(ns, std::memory_order_relaxed);
    for (u64 m = st.max_ns.load(std::memory_order_relaxed); ns > m && !st.max_ns.compare_exchange_weak(m, ns, std::memory_order_relaxed);) {
    }
}
Scope::Scope(Phase p) : phase(p), t0(Now()) {}
Scope::~Scope() {
    Add(phase, Now() - t0);
}
void AddSection(const char* name, nlohmann::json (*fn)()) {
    std::scoped_lock lock{sections_mutex};
    for (const auto& [n, f] : sections) {
        if (std::strcmp(n, name) == 0) {
            return;
        }
    }
    sections.emplace_back(name, fn);
}
nlohmann::json Report() {
    nlohmann::json j;
    nlohmann::json ph = nlohmann::json::object();
    for (size_t i = 0; i < phases.size(); ++i) {
        ph[PhaseNames[i]] = {{"n", phases[i].n.load()}, {"ns", phases[i].ns.load()}, {"max_us", phases[i].max_ns.load() / 1000}};
    }
    j["phases"] = ph;
    const nlohmann::json g = Graph::Report();
    j["units"] = {{"declared", g.value("declared", 0)}, {"record", g.value("record", nlohmann::json::object())}, {"refused", g.value("refused", nlohmann::json::object())},
                  {"cancelled", g.value("cancelled", 0)}, {"blocked", g.value("blocked", false)}, {"staging", g.value("staging", nlohmann::json::object())}};
    j["native_paths"] = Vkb::Graphics::NativePathReport(); // which native path the draws took, worker threads (vkb:Pass*) apart
    j["guest_reads"] = Reads::Report();                       // r3g5 H1: the backend's engine-object reads under the guard (producer and tagged jobs)
    std::vector<std::pair<const char*, nlohmann::json (*)()>> copy;
    {
        std::scoped_lock lock{sections_mutex};
        copy = sections;
    }
    for (const auto& [name, fn] : copy) {
        j[name] = fn();
    }
    return j;
}
void RegisterEndpoint() {
    static std::once_flag once;
    std::call_once(once, [] {
        Core::DebugServer::Register("/c8_bench",
                                    "C8 rev3 benchmark block (cumulative; read once per window outside the timing): ParKick phase costs, worker preflight / record / "
                                    "commit, graph units and fallbacks, native draw paths by thread kind, sections other modules add",
                                    [](const Core::DebugServer::Params&) -> nlohmann::json { return Report(); });
        Core::DebugServer::Register("/c8_resize",
                                    "C8 rev3 r3g5 H4 test hook (TLG_C8_SPOT_VIEW=1): ?engine=1 (default) the next view scan re-creates the main targets at the current "
                                    "resolution (OnResize, then the engine's ReleaseTargets + CreateMainTargets, as a resolution change); ?engine=0 calls Graph::OnResize now",
                                    [](const Core::DebugServer::Params& params) -> nlohmann::json {
                                        if (!Graph::On()) {
                                            return {{"error", "TLG_C8_SPOT_VIEW is off"}};
                                        }
                                        const auto it = params.find("engine");
                                        const bool engine = it == params.end() || it->second != "0";
                                        Graph::RequestResize(engine);
                                        const nlohmann::json g = Graph::Report();
                                        return {{"requested", engine ? "engine" : "graph"}, {"resize", g.value("resize", nlohmann::json::object())}};
                                    });
    });
}
} // namespace Core::C8::Bench

namespace Core::C8::Reads {
namespace {
constexpr const char* SiteNames[] = {"other", "check_desc", "can_draw", "lookup", "draw_ex", "decode", "variant", "submit", "bind", "row", "lean", "describe",
                                     "job_prepare", "job_run", "resolve"};
constexpr const char* ReaderNames[] = {"graphics_rd", "graphics_raw", "objects_buffer", "objects_vsharp", "objects_sampler", "draw_helper_call", "object_class_call",
                                       "shader_code_call"};
constexpr const char* RoleNames[] = {"producer", "job_prepare", "job_run"};
constexpr size_t NSite = static_cast<size_t>(Site::Count), NReader = static_cast<size_t>(Reader::Count), NRole = static_cast<size_t>(Role::Count);
static_assert(std::size(SiteNames) == NSite && std::size(ReaderNames) == NReader && std::size(RoleNames) == NRole);
std::array<std::atomic<u64>, NRole * NSite * NReader> counts{};
std::array<std::atomic<u64>, NRole> scopes{}, scopes_with_reads{}, first_address{};
std::atomic<u64> tagged{0};
} // namespace
void NoteSlow(u64 address, Reader reader) {
    const ThreadState s = t_read;
    const size_t role = std::min(static_cast<size_t>(s.role), NRole - 1), site = std::min(static_cast<size_t>(s.site), NSite - 1);
    View::NoteGuestRead(address, SiteNames[site]); // the existing per-thread count (and, for the producer's global scope, the process counter)
    counts[(role * NSite + site) * NReader + std::min(static_cast<size_t>(reader), NReader - 1)].fetch_add(1, std::memory_order_relaxed);
    u64 zero = 0;
    (void)first_address[role].compare_exchange_strong(zero, address, std::memory_order_relaxed);
}
JobScope::JobScope(bool is_tagged, Role role) {
    if (!is_tagged) [[likely]] {
        return;
    }
    prev_ = t_read;
    guard_.emplace(false); // (not global: the producer counter keeps its meaning; this thread's own count rises)
    t_read.role = role;
    t_read.site = role == Role::JobPrepare ? Site::JobPrepare : Site::JobRun;
}
JobScope::~JobScope() {
    if (!guard_) [[likely]] {
        return;
    }
    const size_t role = std::min(static_cast<size_t>(t_read.role), NRole - 1);
    scopes[role].fetch_add(1, std::memory_order_relaxed);
    scopes_with_reads[role].fetch_add(guard_->Reads() != 0 ? 1 : 0, std::memory_order_relaxed);
    guard_.reset();
    t_read = prev_;
}
void NoteJobTagged() {
    tagged.fetch_add(1, std::memory_order_relaxed);
}
nlohmann::json Report() {
    nlohmann::json j;
    j["tagged_jobs"] = tagged.load(std::memory_order_relaxed);
    nlohmann::json by_role = nlohmann::json::object();
    for (size_t r = 0; r < NRole; ++r) {
        u64 total = 0;
        nlohmann::json sites = nlohmann::json::object();
        for (size_t si = 0; si < NSite; ++si) {
            nlohmann::json readers = nlohmann::json::object();
            for (size_t rd = 0; rd < NReader; ++rd) {
                if (const u64 n = counts[(r * NSite + si) * NReader + rd].load(std::memory_order_relaxed); n != 0) {
                    readers[ReaderNames[rd]] = n;
                    total += n;
                }
            }
            if (!readers.empty()) {
                sites[SiteNames[si]] = readers;
            }
        }
        by_role[RoleNames[r]] = {{"reads", total}, {"by_site", sites}, {"first_address", fmt::format("{:#x}", first_address[r].load(std::memory_order_relaxed))}};
        if (r != static_cast<size_t>(Role::Producer)) {
            by_role[RoleNames[r]]["scopes"] = scopes[r].load(std::memory_order_relaxed);
            by_role[RoleNames[r]]["scopes_with_reads"] = scopes_with_reads[r].load(std::memory_order_relaxed);
        }
    }
    j["by_role"] = by_role;
    j["note"] = "*_call: calls into readers not instrumented inside (>= 1 read each); producer reads also reach /c8_view producer_guest_reads";
    return j;
}
} // namespace Core::C8::Reads
