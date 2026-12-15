// SPDX-License-Identifier: GPL-2.0-or-later
// C8 revision 3 · graph-controlled recording of one planned unit (see native_c8_graph.h)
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
#include "native/native_vkb_stream.h"

namespace Core::C8::Graph {
namespace {
namespace G = Core::Vkb::Graphics;
namespace Coord = Core::Vkb::Coord;

constexpr u32 MaxLive = 64;      ///< live units (declared, recording or awaiting retirement): beyond it Declare refuses (bounded memory)
constexpr u32 TraceKeep = 32;    ///< finished units' traces kept for the report
constexpr u64 FenceFlips = 2;    ///< flips after the commit before the fence is sampled (the game submit that carried the work has handed out its value)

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
    u32 recorded{};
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
            const char* e = std::getenv("TLG_C8_INJECT_FAIL");
            inject = e == nullptr ? 0 : !std::strcmp(e, "first") ? 1 : !std::strcmp(e, "middle") ? 2 : !std::strcmp(e, "last") ? 3 : 0;
            const char* a = std::getenv("TLG_C8_GRAPH_AUDIT");
            audit = a == nullptr ? 2 : static_cast<u32>(std::clamp(std::atoi(a), 0, 2));
            const char* w = std::getenv("TLG_C8_WORKERS");
            workers = w == nullptr ? 2 : static_cast<u32>(std::clamp(std::atoi(w), 1, 16));
        }
    }
    Backend be{};
    bool live{};
    u32 inject{};
    u32 audit{2}; ///< 0 off, 1 count undeclared uses, 2 refuse the unit in its preflight
    u32 workers{2};

    std::mutex m;
    std::map<u64, std::unique_ptr<Rec>> recs; ///< live units by id (declaration order)
    std::map<std::pair<u32, u32>, Version> latest; ///< (view, slot): the newest version declared
    std::vector<u64> signalled;
    u64 next_id{1}, epoch{};
    bool blocked{};
    std::string block_reason;
    std::deque<Trace> done;
    std::array<u64, static_cast<size_t>(Refusal::Count)> refused{};
    std::array<u64, static_cast<size_t>(RecordStatus::Count)> status{};
    std::atomic<u64> undeclared_uses{0}; ///< (counted in the preflight, outside the lock)
    u64 declared_n{}, released{}, cancelled{}, edges_native{}, edges_coord{}, edges_rect_split{}, edges_native_only{},
        tail_omitted{}, wrong_worker{}, cascade_cancels{}, early_n{}, early_sum_ns{}, early_max_ns{}, max_live{};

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
        r.worker = static_cast<WorkerId>(std::min_element(load.begin(), load.end()) - load.begin());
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
    bool AuditDraw(const Rec& r, const G::DrawDesc& d, std::string& why) {
        if (audit == 0) {
            return true;
        }
        const auto declared = [&](u64 id, bool write) {
            if (id == 0) {
                return true; // (not identified by the producer: not checkable)
            }
            for (const Access& a : r.unit.accesses) {
                if (a.resource_id == id && (a.write || !write)) {
                    return true;
                }
            }
            return false;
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
        for (const G::SlotBinding& s : d.slots) {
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
        const auto finish = [&](St st, RecordStatus s) {
            std::scoped_lock lock{m};
            r->st = st;
            r->recorded = out.recorded;
            r->tr.final = st, r->tr.recorded = out.recorded, r->tr.reason = out.reason;
            if (st == St::Committed || st == St::Partial) {
                r->tr.commit_ns = NowNs();
                r->tr.commit_frame = be.frame();
            }
            r->retire = r->retire || !u.hold || Failed(st);
            if (Failed(st)) {
                CascadeLocked(r->id);
            }
            if (st == St::Partial && !blocked) {
                blocked = true;
                block_reason = fmt::format("unit {} view {} slot {}: {}", r->id, u.view, u.slot, out.reason);
            }
            ++status[static_cast<size_t>(s)];
            out.status = s;
            return out;
        };
        if (r->cancel.load(std::memory_order_acquire)) {
            out.reason = "cancelled", out.fallback = true;
            return finish(St::Cancelled, RecordStatus::Cancelled);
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
        for (u32 i = 0; pre_ok && i < n_draw; ++i) {
            G::NativeWhy nw{};
            if (!be.can_draw(u.draws[i], &nw)) {
                pre_ok = false, out.failed_at = n_pre + i, why = fmt::format("can_draw:{}", static_cast<u32>(nw));
            } else if (!AuditDraw(*r, u.draws[i], why)) {
                pre_ok = false, out.failed_at = n_pre + i;
            }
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
        // ---- the steps, in order; commit or fail closed
        const u32 inject_at = inject == 0 || n_draw == 0 ? ~0u : n_pre + (inject == 1 ? 0 : inject == 2 ? n_draw / 2 : n_draw - 1);
        {
            std::scoped_lock lock{m};
            r->tr.first_record_ns = NowNs();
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
            out.reason = fmt::format("step {} {}{}", s, res.outcome == G::DrawOutcome::Rejected ? "rejected" : "dropped", res.injected ? " (injected)" : "");
            if (out.recorded == 0 && res.outcome == G::DrawOutcome::Rejected) {
                out.fallback = true; // nothing of the unit reached the stream: the fallback runs once for all of it
                return finish(St::FailedClean, RecordStatus::FailedClean);
            }
            if (out.recorded == 0) {
                // a drop at the first step: nothing was enqueued (ring slices it took stay pinned by the stream until released); the fallback runs once
                out.fallback = true;
                return finish(St::FailedClean, RecordStatus::FailedClean);
            }
            // a partial commit: never replayed, the tail is not issued (reported), the path is blocked
            {
                std::scoped_lock lock{m};
                tail_omitted += out.tail_omitted;
            }
            static std::atomic<u32> logged{0};
            if (live && logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                LOG_ERROR(Render_Vulkan, "C8 graph: unit {} (view {} slot {}) failed after {} of {} steps ({}); tail of {} not issued, path blocked", r->id,
                          u.view, u.slot, out.recorded, out.steps, out.reason, out.tail_omitted);
            }
            return finish(St::Partial, RecordStatus::Partial);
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
    void CancelWhere(bool (*pred)(const Rec&, u64), u64 arg, const char* reason) {
        std::scoped_lock lock{m};
        for (auto& [id, r] : recs) {
            if (pred(*r, arg)) {
                r->cancel.store(true, std::memory_order_release);
                CancelLocked(*r, reason);
            }
        }
    }
    void SetLoadEpoch(u64 e) {
        {
            std::scoped_lock lock{m};
            epoch = e;
            latest.clear();
        }
        CancelWhere([](const Rec& r, u64 e) { return r.unit.version.load_epoch != e; }, e, "reload");
        Poll();
    }
    void OnResize() {
        CancelWhere([](const Rec&, u64) { return true; }, 0, "resize");
        Poll();
    }
    u32 Teardown() {
        CancelWhere([](const Rec&, u64) { return true; }, 0, "teardown");
        {
            std::scoped_lock lock{m};
            for (auto& [id, r] : recs) {
                r->retire = true;
            }
        }
        Poll();
        std::scoped_lock lock{m};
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
                    if (r.tr.submit_frame == 0 && frame > r.tr.commit_frame) { // the game's submit that released the work went (issue 74)
                        r.tr.submit_frame = frame, r.tr.submit_ns = NowNs();
                        const u64 early = r.tr.submit_ns > r.tr.commit_ns ? r.tr.submit_ns - r.tr.commit_ns : 0;
                        ++early_n, early_sum_ns += early, early_max_ns = std::max(early_max_ns, early);
                    }
                    if (!r.fenced && frame >= r.tr.commit_frame + FenceFlips) {
                        r.fenced = true;
                        r.tr.fence = be.last_value();
                    }
                    release = r.retire && r.fenced && be.completed() >= r.tr.fence;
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
        j["wrong_worker"] = wrong_worker;
        j["undeclared_uses"] = undeclared_uses.load();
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
                          {"submit_frame", t.submit_frame}, {"fence", t.fence}});
        }
        j["traces"] = tr;
        return j;
    }
    std::string TraceBlock() {
        std::scoped_lock lock{m};
        std::string s = "C8 graph trace (us from publication; -1 not reached)\n"
                        "  id view slot  epoch.frame.seq  final         worker  publ  decl  ready  assign  first  commit  submit  retire  fence\n";
        const auto rel = [](u64 t, u64 base) -> s64 { return t == 0 || base == 0 ? -1 : static_cast<s64>((t - base) / 1000); };
        for (const Trace& t : done) {
            const u64 b = t.published_ns != 0 ? t.published_ns : t.declared_ns;
            s += fmt::format("  {:>2} {:>4} {:>4}  {}.{}.{}  {:<12} {:>6}  {:>4}  {:>4}  {:>5}  {:>6}  {:>5}  {:>6}  {:>6}  {:>6}  {}{}\n", t.id, t.view, t.slot,
                             t.version.load_epoch, t.version.frame, t.version.seq, StNames[static_cast<size_t>(t.final)],
                             t.worker == NoWorker ? -1 : static_cast<s64>(t.worker), t.published_ns != 0 ? 0 : -1, rel(t.declared_ns, b),
                             rel(t.ready_ns, b), rel(t.assigned_ns, b), rel(t.first_record_ns, b), rel(t.commit_ns, b), rel(t.submit_ns, b),
                             rel(t.released_ns, b), t.fence, t.reason.empty() ? "" : "  ", t.reason);
        }
        return s;
    }
};

Instance& Global() {
    static Instance g{nullptr};
    return g;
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
}
void OnResize() {
    Global().OnResize();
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
void SetWorkers(u32 n) {
    std::scoped_lock lock{Global().m};
    Global().workers = std::clamp(n, 1u, 16u);
}
nlohmann::json Report() {
    return Global().Report();
}
std::string TraceBlock() {
    return Global().TraceBlock();
}

// ------------------------------------------------------------------------------------------------ self-test (offline: fake draws, fake clock)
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
    static G::DrawResult Draw(const G::DrawDesc&, const G::Site&) {
        drawn.fetch_add(1);
        if (drop_every != 0 && ++drop_count >= drop_every) {
            drop_count = 0;
            return G::DrawResult{G::DrawOutcome::Dropped, G::NativeWhy::Count, 1, G::NativeDrop::Other, 0, true};
        }
        return G::DrawResult{G::DrawOutcome::Recorded, G::NativeWhy::Count, 1};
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
            check(r.status == RecordStatus::Partial && r.recorded == at && issued == at && !r.fallback && r.tail_omitted == 4 - at && g.blocked,
                  fmt::format("inject {}: partial after {} draws, no fallback (no replay), tail {} reported not issued, path blocked", name, r.recorded, r.tail_omitted));
            Refusal why{};
            check(!g.Declare(input(), FakeUnit(2, 2, 1, true, Rect{0, 512, 512, 512}), &why) && why == Refusal::Blocked, "blocked path refuses later units before they start");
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
    return fmt::format("{} c8 graph self-test: {} failed\n", fails == 0 ? "PASS" : "FAIL", fails) + log;
}

} // namespace Core::C8::Graph
