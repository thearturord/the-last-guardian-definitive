// SPDX-License-Identifier: GPL-2.0-or-later
// How long storage lives, against a world that does not keep still: a game that renames, rewrites, deletes and reuses its memory whenever it likes, a level that ends, targets that are resized,
// frames given up before, between and after their submissions, and a device that is some frames behind on two queues. The bookkeeping here shares nothing with Flights and Stores: every piece
// of memory knows who it belongs to and how often it was written from the CPU, and when the device finishes a piece of work, all it names has to be as it was planned.
#include <deque>
#include "orders.h"
#include "plan_cases.h"
#include "render_core/flights.h"
#include "render_core/release_value.h"
#include "render_core/retained.h"
#include "render_core/device_pins.h"
namespace {
using namespace cases;
int g_checks = 0, g_failed = 0;
void Check(bool good, const std::string& what) {
    ++g_checks;
    if (!good && ++g_failed <= 12) std::printf("FAIL %s\n", what.c_str());
}
/// What is left out, to see that it is missed
enum class Without { Nothing, ReserveBeforeSubmission, ClaimUntilWritten, MarkBeforeFacts, AskBeforeWrite, AskBeforeFree, LookAgain, HoldUntilDone, WaitForBothQueues, HoldWhenGivenUp, HandOver, HandOverOfAPart };
struct Tally { u64 frames, sent, replanned, fallbacks, kept_old, cut, dropped, levels, resized, renamed, in_place, reused_address, reused_scratch, while_going, gates, judged, faults; } g{};
struct World {
    struct Memory { bool alive{true}; u64 owner{}, written{}; }; ///< owner: changes with every new use of it
    struct Thing_ { Key key; u64 allocation{}, storage{1}, content{1}; bool image{}; };
    struct Job { u64 value{}; u32 step{}; std::vector<std::pair<u64, Memory>> saw; std::array<u64, 2> waits{}; };
    std::mt19937 rng;
    Without no;
    std::map<u64, Memory> memory;
    u64 next_memory{1}, next_owner{1}, frame{0}, load{1};
    u32 next_index{1};
    std::vector<Thing_> game;
    std::array<std::deque<Job>, 2> queue;
    std::array<u64, 2> sent{}, done{};
    Flights flights;
    Stores stores{{[this](const Shape&) { memory[next_memory].owner = next_owner++; return next_memory++; }, [this](u64 a) { memory[a].alive = false; }}};
    std::array<std::shared_ptr<const Backing>, 2> history; ///< this frame's and the last one's
    std::array<Key, 2> history_key;
    std::array<u64, 2> history_content{};
    std::vector<std::pair<u64, u64>> doomed; ///< the game's deletes not carried out yet
    struct Write { u64 allocation{}; Key key; std::optional<Flights::Claimed> claim; };
    std::vector<Write> writing; ///< CPU writes begun and not done
    u32 width{64};
    Carried left;
    // what went to the device, for the judge of plan_cases.h: every storage a thing of its own
    Case all;
    FramePlan whole;
    std::map<std::pair<u32, u64>, Key> names;
    std::map<std::pair<u64, Lane>, u32> last;
    std::array<u32, 2> waited{~0u, ~0u}, reached{~0u, ~0u}; ///< reached: the last step of each queue the device is done with
    std::vector<std::array<u32, 2>> known;                  ///< the same at the time each step went out
    u64 faults{};
    std::string first;

    World(u32 seed, Without w) : rng(seed), no(w) { Level(); }
    u32 Roll(u32 n) { return static_cast<u32>(rng() % n); }
    void Fault(const std::string& s) { if (faults++ == 0) first = s; }
    Key NewKey() { return {1, next_index++, 1, Kind::Resource}; }
    u64 GameMemory() { memory[next_memory].owner = next_owner++; return next_memory++; }
    void Level() {
        ++load;
        for (auto& t : game) Free(t.allocation);
        game.clear();
        for (u32 i = 0, n = 3 + Roll(4); i < n; ++i) game.push_back({.key = NewKey(), .allocation = GameMemory(), .image = Roll(2) == 0});
        history = {}, history_content = {}, history_key = {NewKey(), NewKey()};
    }
    void Free(u64 a) { doomed.push_back({a, frame}); }
    /// The game's side of the bargain: what it gives away or writes goes through us
    void Carry() {
        std::erase_if(doomed, [&](const auto& d) {
            if (Writing(d.first)) return false;
            const auto claim = flights.Claim(d.first, 0, ~0ull, Flights::For::Giving);
            if (!claim && no != Without::AskBeforeFree) { ++g.gates; return false; }
            memory[d.first].alive = false;
            return true;
        });
    }
    [[nodiscard]] bool Writing(u64 a) const { return std::any_of(writing.begin(), writing.end(), [&](const Write& w) { return w.allocation == a; }); }
    /// The rest of a write begun before: its last bytes, the new version, and only then the claim is over
    void Finish() {
        if (writing.empty()) return;
        const Write& w = writing.front();
        ++memory[w.allocation].written;
        for (Thing_& t : game) if (t.key == w.key && t.allocation == w.allocation) ++t.content;
        writing.erase(writing.begin());
    }
    void Event() {
        if (Roll(2) == 0) Finish();
        if (game.empty()) return;
        Thing_& t = game[Roll(static_cast<u32>(game.size()))];
        switch (Roll(12)) {
        case 0: case 1: ++g.renamed, Free(t.allocation), t.allocation = GameMemory(), ++t.storage, ++t.content; break; // a map that discards
        case 2: case 3: case 4: { // written in place: allowed when nobody reads it any more, or when the frame that would is still here to notice
            if (Writing(t.allocation)) break;
            auto claim = flights.Claim(t.allocation, 0, ~0ull);
            if (!claim && no != Without::AskBeforeWrite) { ++g.gates, ++g.renamed, Free(t.allocation), t.allocation = GameMemory(), ++t.storage, ++t.content; break; }
            ++g.in_place, ++memory[t.allocation].written; // (the first bytes)
            if (no == Without::ClaimUntilWritten) claim.reset();
            writing.push_back({t.allocation, t.key, std::move(claim)});
            break; }
        case 5: { // gone, and another resource at its address at once: the same memory for somebody else
            const u64 a = t.allocation;
            if (Writing(a)) break;
            const auto claim = flights.Claim(a, 0, ~0ull, Flights::For::Giving);
            if (!claim && no != Without::AskBeforeFree) { ++g.gates, Free(a), t = {.key = NewKey(), .allocation = GameMemory(), .image = t.image}; break; }
            ++g.reused_address, memory[a].owner = next_owner++, t = {.key = NewKey(), .allocation = a, .image = t.image};
            break; }
        case 6: Free(t.allocation), t = game.back(), game.pop_back(); break;
        case 7: game.push_back({.key = NewKey(), .allocation = GameMemory(), .image = Roll(2) == 0}); break;
        case 8: if (Roll(6) == 0) ++g.levels, Level(); break;
        case 9: if (Roll(3) == 0) ++g.resized, width = 32 + 32 * Roll(3), history = {}, history_content = {}; break;
        default: break;
        }
    }
    void Device() {
        for (u32 tries = Roll(4); tries-- > 0;) {
            const std::size_t l = Roll(2);
            if (queue[l].empty()) continue;
            const Job& j = queue[l].front();
            if (j.waits[1 - l] > done[1 - l]) continue;
            Finish(j), done[l] = j.value, reached[l] = j.step, queue[l].pop_front();
            if (no != Without::WaitForBothQueues) flights.Reached(static_cast<Lane>(l), done[l]);
            else flights.Reached(Lane::Graphics, done[l]), flights.Reached(Lane::Compute, ~0ull);
        }
        Carry();
        if (Roll(2) == 0) for (const Lane l : {Lane::Graphics, Lane::Compute}) left.Finished(l, flights.Finished(l));
    }
    void Finish(const Job& j) {
        for (const auto& [a, then] : j.saw) {
            const Memory& now = memory[a];
            if (!now.alive) Fault("memory was freed while the device used it");
            else if (now.owner != then.owner) Fault("memory was given to somebody else while the device used it");
            else if (now.written != then.written) Fault("memory was written while the device read it");
        }
    }
    struct Frame { ResourceTable table; std::vector<PassDecl> passes; FramePlan plan; Flights::Id id; std::map<u64, Memory> saw; std::vector<std::shared_ptr<const Backing>> own; };
    ResourceTable Facts() {
        ResourceTable t{{load, frame, 1}};
        for (const Thing_& x : game) t.Set({.resource = x.key, .content = x.content, .storage = x.storage, .lease = std::make_shared<Backing>(Backing{x.allocation, 0, x.image ? 1 : 4 * Unit, x.storage}), .image = x.image, .provenance = Provenance::EngineImport, .mips = x.image ? 1u : 0u, .layers = x.image ? 1u : 0u});
        for (u32 i = 0; i < 2; ++i) if (history[i]) t.Set({.resource = history_key[i], .content = history_content[i], .storage = history[i]->storage, .lease = history[i], .image = true, .provenance = history_content[i] != 0 ? Provenance::PassOutput : Provenance::Unknown, .owner = Owner::Persistent, .width = width, .height = width, .mips = 1, .layers = 1});
        return t;
    }
    std::optional<Frame> Make() {
        using enum Stage;
        std::swap(history[0], history[1]), std::swap(history_key[0], history_key[1]), std::swap(history_content[0], history_content[1]);
        const Shape shape{.image = true, .width = width, .height = width};
        for (auto& h : history) if (!h) h = stores.Take(shape, Owner::Persistent), history_content[&h - history.data()] = 0;
        u64 mark = flights.Mark();
        Frame f{.table = Facts()};
        auto was = memory; // (what the facts speak of)
        std::vector<Key> scratch;
        for (u32 i = 0, n = 1 + Roll(3); i < n; ++i) {
            const bool image = Roll(2) == 0;
            f.own.push_back(stores.Take(image ? shape : Shape{.bytes = 4 * Unit}, Owner::Scratch));
            const u64 a = f.own.back()->allocation;
            if (memory[a].owner != 0 && !names.empty()) memory[a].owner = next_owner++; // (its use is another one from here on)
            was[a] = memory[a];
            scratch.push_back(NewKey());
            f.table.Set({.resource = scratch.back(), .storage = f.own.back()->storage, .lease = f.own.back(), .image = image, .owner = Owner::Scratch, .mips = image ? 1u : 0u, .layers = image ? 1u : 0u});
        }
        const auto any = [&](Stage s) { const Thing_& t = game[Roll(static_cast<u32>(game.size()))]; return PassUse{t.key, s, false, {}}; };
        for (u32 i = 0; i < scratch.size(); ++i) {
            PassDecl p{"scratch " + std::to_string(i), {{scratch[i], Compute, true, {}}}, Roll(2) == 0};
            if (!game.empty()) p.uses.push_back(any(Compute));
            if (i > 0) p.uses.push_back({scratch[i - 1], Compute, false, {}});
            f.passes.push_back(std::move(p));
            if (!game.empty() && Roll(2) == 0) f.passes.push_back({"draws", {any(Vertex), any(Pixel)}});
        }
        if (!game.empty() && Roll(4) == 0) { const Thing_& t = game[Roll(static_cast<u32>(game.size()))]; f.passes.push_back({"written in place", {{t.key, Compute, true, {}, Roll(2) == 0}}}); } // (a pose)
        f.passes.push_back({"history", {{history_key[0], Compute, true, {}}, {scratch.back(), Compute, false, {}}}});
        if (history_content[1] != 0) f.passes.back().uses.push_back({history_key[1], Compute, false, {}});
        const auto made = PlanFrame(f.passes, f.table, {.keep_order = Roll(2) == 0, .second_queue = Roll(3) != 0}, no == Without::HandOver ? Carried{} : left);
        if (!ok(made)) { Fault("not planned: " + std::get<Refusal>(made).detail); return std::nullopt; }
        f.plan = std::get<FramePlan>(made), [&] { if (Roll(3) == 0) Event(), Device(); }(), mark = no == Without::MarkBeforeFacts ? flights.Mark() : mark, f.id = flights.Hold(f.passes, f.table, mark);
        for (const PassDecl& p : f.passes) for (const PassUse& u : p.uses) { const u64 a = f.table.Find(u.resource)->lease->allocation; f.saw[a] = was.contains(a) ? was.at(a) : memory[a]; }
        for (const PassDecl& p : f.passes) if (p.uses.empty()) Fault("a pass of nothing");
        return f;
    }
    Key Name(const Frame& f, const Key& k) {
        const ResourceState& r = *f.table.Find(k);
        const auto [it, fresh] = names.try_emplace({k.index, r.lease->allocation << 32 | r.storage});
        if (fresh) it->second = all.Add({.name = std::to_string(k.index) + "@" + std::to_string(r.lease->allocation), .image = r.image, .allocation = r.lease->allocation}).key;
        return it->second;
    }
    /// The first `steps` steps go to the queues, in some pieces
    /// `going`: nothing for a frame that goes out on a look alone; its values come back, to be told afterwards
    std::array<u64, 2> Send(Frame& f, std::size_t steps, Flights::Going* going) {
        std::array<u64, 2> values{};
        const u32 base = static_cast<u32>(whole.steps.size()), passes = static_cast<u32>(all.passes.size());
        std::vector<u32> ran;
        std::vector<bool> runs(f.passes.size());
        for (std::size_t s = 0; s < steps; ++s) runs[f.plan.steps[s].pass] = true;
        std::vector<u32> place(f.passes.size());
        for (u32 p = 0; p < f.passes.size(); ++p) if (runs[p]) {
            PassDecl d = f.passes[p];
            d.name += " of frame " + std::to_string(frame);
            for (PassUse& u : d.uses) u.resource = Name(f, u.resource);
            place[p] = static_cast<u32>(all.passes.size()), all.passes.push_back(std::move(d));
        }
        (void)passes;
        std::array<Job, 2> open;
        std::vector<std::pair<Lane, u64>> value(steps);
        const auto flush = [&](std::size_t l) {
            if (open[l].saw.empty() && open[l].waits == std::array<u64, 2>{}) return;
            const bool before = Roll(2) == 0; // (the value is known before the submission)
            open[l].value = values[l] = ++sent[l];
            if (going != nullptr && before) going->Submitted(static_cast<Lane>(l), sent[l]);
            Meanwhile();
            queue[l].push_back(std::move(open[l])), open[l] = {};
            Meanwhile();
            if (going != nullptr && !before) going->Submitted(static_cast<Lane>(l), sent[l]);
        };
        for (std::size_t s = 0; s < steps; ++s) {
            PlanStep step = f.plan.steps[s];
            const std::size_t l = static_cast<std::size_t>(step.lane), o = 1 - l;
            if (!step.waits.empty() || step.waits_frame != 0) flush(l);
            for (const u32 w : step.waits) { flush(o), open[l].waits[o] = std::max(open[l].waits[o], value[w].second); }
            if (step.waits_frame != 0) open[l].waits[o] = std::max(open[l].waits[o], Until(static_cast<Lane>(o), step.waits_frame));
            for (const PassUse& u : f.passes[step.pass].uses) { const u64 a = f.table.Find(u.resource)->lease->allocation; open[l].saw.push_back({a, f.saw.at(a)}); }
            open[l].step = static_cast<u32>(whole.steps.size()), known.push_back(reached);
            value[s] = {step.lane, sent[l] + 1};
            if (step.signals || Roll(4) == 0) flush(l);
            // the same for the judge
            step.pass = place[step.pass];
            for (PlannedBarrier& b : step.before) if (b.resource.valid()) b.resource = Name(f, b.resource);
            for (u32& w : step.waits) w += base;
            if (step.waits_frame != 0) { u32 w = ~0u; for (const auto& [at, x] : last) if (at.first <= step.waits_frame && at.second != step.lane) w = step.waits.empty() ? x : x; if (w != ~0u) step.waits.push_back(w); }
            u32& had = waited[l];
            std::erase_if(step.waits, [&](u32 w) { return had != ~0u && had >= w; });
            for (const u32 w : step.waits) had = std::max(had == ~0u ? 0 : had, w);
            step.signals = false, whole.steps.push_back(std::move(step));
        }
        flush(0), flush(1);
        for (const PlanStep& s : whole.steps) for (const u32 w : s.waits) whole.steps[w].signals = true;
        for (u32 s = base; s < whole.steps.size(); ++s) last[{frame, whole.steps[s].lane}] = s;
        return values;
    }
    void Meanwhile() { if (Roll(3) == 0) ++g.while_going, Event(), Device(); }
    u64 Until(Lane l, u64 f) {
        const auto v = flights.Until(l, f);
        if (!v) Fault("a frame before this one is still going out");
        return v.value_or(0);
    }
    void Results(const Frame& f) { // what the frame made is published now: later ones may build on it
        history_content[0] = frame;
        for (const PassDecl& p : f.passes) if (p.name == "written in place") for (Thing_& t : game) if (t.key == p.uses[0].resource) ++t.content;
    }
    void Run(u32 frames) {
        for (u32 i = 0; i < frames; ++i) {
            ++frame, ++g.frames;
            for (u32 tries = 0;; ++tries) {
                auto f = Make();
                if (!f) return;
                for (u32 k = Roll(3); k-- > 0;) Event(), Device(); // the world moves on between the plan and the queue
                ResourceTable now = Facts();
                for (const auto& r : f->table.All()) if (r.owner == Owner::Scratch) now.Set(r);
                std::optional<Flights::Going> going;
                bool stale = false;
                if (no == Without::ReserveBeforeSubmission) stale = flights.Stale(f->id, now).has_value(), Meanwhile();
                else if (auto r = flights.Reserve(f->id, now); ok(r)) going.emplace(std::move(std::get<Flights::Going>(r)));
                else stale = true;
                if (stale && no != Without::LookAgain) {
                    f->own.clear(), flights.Cancel(f->id), ++g.replanned;
                    if (tries < 2) { ++frame; continue; }
                    ++g.fallbacks; // the game's own path draws this one; nothing of ours went out
                    break;
                }
                for (const PassDecl& p : f->passes) for (const PassUse& u : p.uses) if (const ResourceState* r = now.Find(u.resource); r == nullptr || r->storage != f->table.Find(u.resource)->storage) { ++g.kept_old; break; }
                const u32 how = Roll(10); // given up before anything went out, in the middle, or not at all
                const std::size_t steps = how == 0 ? 0 : how <= 2 ? Roll(static_cast<u32>(f->plan.steps.size())) : f->plan.steps.size();
                const auto values = Send(*f, steps, going ? &*going : nullptr);
                if (!going && no == Without::ReserveBeforeSubmission) if (auto r = flights.Reserve(f->id, now); ok(r)) {
                    going.emplace(std::move(std::get<Flights::Going>(r)));
                    for (const Lane l : {Lane::Graphics, Lane::Compute}) if (values[static_cast<std::size_t>(l)] != 0) going->Submitted(l, values[static_cast<std::size_t>(l)]);
                }
                left = steps == f->plan.steps.size() || no == Without::HandOverOfAPart ? f->plan.after : Left(f->plan, left, steps);
                f->own.clear();
                going.reset(), flights.Cancel(f->id);
                if (no == Without::HoldWhenGivenUp && steps < f->plan.steps.size()) Forget(*f);
                if (no == Without::HoldUntilDone) Forget(*f);
                if (steps == f->plan.steps.size()) ++g.sent, Results(*f);
                else ++(steps == 0 ? g.dropped : g.cut), history[0] = {}, history_content[0] = 0; // (half a frame's history is nobody's)
                break;
            }
            for (u32 k = Roll(4); k-- > 0;) Event(), Device();
            stores.Tick(3);
        }
        for (u32 k = 0; k < 4000 && !(queue[0].empty() && queue[1].empty()); ++k) Device();
        if (!queue[0].empty() || !queue[1].empty()) Fault("the device waits for something that never comes");
        while (!writing.empty()) Finish();
        Carry();
        if (flights.Open() != 0) Fault("a frame is never let go of");
        if (!doomed.empty()) Fault("something the game deleted is never given back");
        history = {};
        const auto n = stores.Counts();
        if (n.out != 0) Fault("storage of ours is never given back");
        g.reused_scratch += n.reused;
        if (const std::string bad = Judge(all, whole, &known); !bad.empty()) Fault(bad);
        ++g.judged;
    }
    /// (a frame that lets go too early: its values are reported as reached)
    void Forget(const Frame&) { flights.Reached(Lane::Graphics, sent[0]), flights.Reached(Lane::Compute, sent[1]); }
};
void Rules() {
    const auto lease = [](u64 a, u64 storage) { return std::make_shared<Backing>(Backing{a, 0, 1024, storage}); };
    const Key k{1, 1, 1, Kind::Resource}, t{1, 2, 1, Kind::Resource};
    const auto table = [&](u64 load, u64 content, u64 storage, u64 target, bool there = true) {
        ResourceTable x{{load, 1, 1}};
        if (there) x.Set({.resource = k, .content = content, .storage = storage, .lease = lease(storage, storage), .provenance = Provenance::EngineImport});
        x.Set({.resource = t, .content = 0, .storage = target, .lease = lease(100 + target, target), .owner = Owner::Persistent});
        return x;
    };
    const std::vector<PassDecl> p{{"p", {{k, Stage::Compute, false, {}}, {t, Stage::Compute, true, {}}}}};
    const auto code = [](const auto& r) { return ok(r) ? Code::None : std::get<Refusal>(r).code; };
    Flights f;
    {
        const auto refuse = [&](ResourceTable facts, Code expected) {
            Flights pending;
            const auto planned = pending.Hold(p, facts, pending.Mark());
            Check(code(pending.Reserve(planned, facts)) == expected, "missing or invalid backing must refuse the entire frame");
            pending.Cancel(planned);
            Check(!pending.Open(), "cancelled incomplete flight leaked");
        };
        refuse(table(1, 5, 1, 1, false), Code::NoTarget);
        auto facts = table(1, 5, 1, 1);
        auto state = *facts.Find(k);
        state.lease.reset();
        facts.Set(state);
        refuse(facts, Code::StorageRenamedWithoutLease);
        state.lease = lease(1, 2);
        facts.Set(state);
        refuse(facts, Code::StorageRenamedWithoutLease);
        for (auto extent : {Backing{1, 0, 0, 1}, Backing{1, ~0ull-3, 5, 1}}) {
            state.lease = std::make_shared<Backing>(extent);
            facts.Set(state);
            refuse(facts, Code::RangeOutOfLease);
        }
    }
    for (int release : {-1,0,5}) {
        Flights pending;
        auto sealed = table(1,5,1,1);
        auto owner = std::make_shared<int>(42);
        std::weak_ptr<int> alive = owner;
        Check(Retain(sealed,k,owner), "hold prerecorded resource");
        auto id = pending.Hold(p,sealed,pending.Mark());
        auto r = pending.Reserve(id,sealed);
        auto callback = AtRelease(std::move(std::get<Flights::Going>(r)),Lane::Graphics);
        auto held = callback;
        callback = {};
        sealed = table(1,6,2,1);
        owner.reset();
        pending.Cancel(id);
        pending.Reached(Lane::Graphics,4);
        Check(!alive.expired(), "unsent job awaiting game release");
        if (release>=0) held(release);
        held = {};
        Check(alive.expired()==(release<0), "only discarded job releases early");
        pending.Reached(Lane::Graphics,5);
        Check(alive.expired()==(release!=0), "real completion or quarantine for invalid value");
    }
    for (bool cancel : {false,true}) {
        Flights pending;
        DevicePins pins;
        using Type = DevicePins::Type;
        const DevicePins::Object image{Type::Image,12}, view{Type::View,11}, buffer{Type::Buffer,13};
        Check(!pins.Pin({}) && !pins.Pin({image,{Type::View,0}}) && pins.Empty(), "atomic rejection of invalid device set");
        auto backend = pins.Pin({image,view,buffer});
        auto other = pins.Pin({image});
        std::weak_ptr<const void> lifetime = backend;
        Check(!pins.Busy({Type::View,12}) && pins.Busy(view) && pins.Busy(buffer), "typed handle identity");
        other.reset();
        Check(pins.Busy(image), "second borrower can retire independently");
        auto sealed = table(1, 5, 1, 1);
        Check(!Retain(sealed, k, {}) && !Retain(sealed, {}, backend), "absent owner or resource");
        Check(Retain(sealed, k, backend), "actual allocation retained");
        auto planned = pending.Hold(p, sealed, pending.Mark());
        backend.reset();
        sealed = table(1, 6, 2, 1);
        Check(!lifetime.expired(), "old allocation survives a rename");
        if (cancel) {
            pending.Cancel(planned);
            Check(lifetime.expired() && !pins.Busy(view), "cancel before recording frees the allocation");
            continue;
        }
        auto reserved = pending.Reserve(planned, sealed);
        Check(ok(reserved), "retained version can still be submitted");
        auto& handle = std::get<Flights::Going>(reserved);
        handle.Submitted(Lane::Graphics, 5);
        handle.Submitted(Lane::Compute, 8);
        handle.Done();
        pending.Cancel(planned);
        pending.Reached(Lane::Graphics,5);
        pending.Reached(Lane::Compute,7);
        Check(!lifetime.expired() && pins.Busy(image) && pins.Busy(buffer), "a partial completion cannot release either reader");
        pending.Reached(Lane::Compute,8);
        Check(lifetime.expired() && !pins.Busy(buffer), "last queue completion releases the allocation");
        pins.Sweep();
        Check(pins.Empty(), "no surviving pin records");
    }
    const auto id = f.Hold(p, table(1, 5, 1, 1), f.Mark());
    const auto now = [&](const ResourceTable& x) { const auto r = f.Stale(id, x); return r ? r->code : Code::None; };
    Check(now(table(1, 5, 1, 1)) == Code::None, "nothing changed");
    {
        auto altered = table(1, 5, 1, 1);
        auto out = *altered.Find(t);
        out.lease = std::make_shared<Backing>(Backing{101, 128, 1024, 1});
        altered.Set(out);
        Check(now(altered) == Code::Stale, "output moved inside the allocation without a generation change");
        out.lease = std::make_shared<Backing>(Backing{101, 0, 512, 1});
        altered.Set(out);
        Check(now(altered) == Code::Stale, "output shrank at the same address");
        out.lease = lease(101, 1);
        out.image = true;
        out.width = 32;
        altered.Set(out);
        Check(now(altered) == Code::Stale, "same backing reused for a different target");
        Flights writers;
        auto first = writers.Claim(1, 128, 256);
        Check(first && !writers.Claim(1, 255, 257) && !writers.Claim(1, 0, 1024, Flights::For::Giving),
              "in-place write excludes other writers and retirement");
        Check(writers.Claim(1, 256, 400) && writers.Claim(2, 128, 256), "adjacent and independent writes");
        Check(!writers.Claim(1, 0, 0) && !writers.Claim(1, 500, 300), "empty and reversed claims refused");
    }
    Check(now(table(1, 6, 2, 1)) == Code::None, "renamed: the old version is held");
    Check(now(table(1, 0, 0, 1, false)) == Code::None, "deleted: the old version is held");
    Check(now(table(1, 6, 1, 1)) == Code::Stale && code(f.Reserve(id, table(1, 6, 1, 1))) == Code::Stale, "written in place: plan again");
    Check(now(table(1, 5, 1, 2)) == Code::Stale, "the target was resized: plan again");
    Check(now(table(2, 5, 1, 1)) == Code::WrongEpoch, "another level");
    Check(f.Users(1, 0, 1024).any && f.Users(1, 0, 1024).open && !f.Users(1, 0, 1024).writes && !f.Users(1, 1024, 2048).any && f.Users(101, 0, 1).writes, "who uses what");
    Check(!f.Claim(1, 0, 4, Flights::For::Giving).has_value(), "not given away while a frame only holds it");
    { // the very order that went wrong before: the look, the writer, and only then the word that it was submitted
        Flights w;
        const auto i = w.Hold(p, table(1, 5, 1, 1), w.Mark());
        auto going = w.Reserve(i, table(1, 5, 1, 1));
        Check(ok(going), "nothing stands against it");
        Check(!w.Claim(1, 0, 4).has_value(), "reserved and not on a queue yet: nobody writes what it names");
        Check(code(w.Reserve(i, table(1, 5, 1, 1))) == Code::Cancelled, "a frame goes out once");
        w.Cancel(i);
        Check(!w.Claim(1, 0, 4).has_value(), "and is not taken back by its number");
        Check(!w.Until(Lane::Compute, 1).has_value(), "nobody knows yet what to wait for");
        auto& g1 = std::get<Flights::Going>(going);
        g1.Submitted(Lane::Compute, 1);
        Check(!w.Claim(1, 0, 4).has_value(), "nor while it is there");
        w.Reached(Lane::Compute, 1);
        Check(!w.Claim(1, 0, 4).has_value(), "nor when the device is through with what went out so far: more may come");
        g1.Submitted(Lane::Graphics, 4), g1.Done(), g1.Submitted(Lane::Graphics, 9);
        Check(!w.Claim(1, 0, 4).has_value() && w.Claim(1, 1024, 2048).has_value() && w.Claim(3, 0, 4).has_value() && w.Until(Lane::Graphics, 1) == 4, "nor before the last queue is done");
        w.Reached(Lane::Graphics, 4);
        Check(w.Claim(1, 0, 4).has_value() && w.Open() == 0, "and then they may"); }
    { // the writer's side: written in place and renamed after that
        Flights w;
        const auto i = w.Hold(p, table(1, 5, 1, 1), w.Mark());
        const u64 early = w.Mark();
        auto claim = w.Claim(1, 0, 4);
        Check(claim.has_value() && code(w.Reserve(i, table(1, 6, 2, 1))) == Code::Stale, "a plan that waited is told, whatever the versions say");
        const auto during = w.Hold(p, table(1, 5, 1, 1), w.Mark());
        Check(code(w.Reserve(during, table(1, 5, 1, 1))) == Code::Stale, "one made while somebody writes");
        claim->Done();
        const auto torn = w.Hold(p, table(1, 5, 1, 1), early), fresh = w.Hold(p, table(1, 6, 1, 1), w.Mark());
        Check(code(w.Reserve(torn, table(1, 6, 2, 1))) == Code::Stale, "one from facts older than the end of the claim");
        Check(ok(w.Reserve(fresh, table(1, 6, 1, 1))), "one from facts read after it goes out");
        for (std::size_t n = 0; n <= Flights::Remembered; ++n) (void)w.Claim(7, 0, 4);
        Check(code(w.Reserve(w.Hold(p, table(1, 6, 1, 1), early), table(1, 6, 1, 1))) == Code::Stale, "facts older than what is remembered are not trusted"); }
    { auto going = f.Reserve(id, table(1, 5, 1, 1));
      auto& g1 = std::get<Flights::Going>(going);
      g1.Submitted(Lane::Graphics, 7), g1.Submitted(Lane::Compute, 3); }
    Check(f.Until(Lane::Graphics, 1) == 7 && f.Until(Lane::Compute, 1) == 3 && f.Until(Lane::Graphics, 0) == 0, "what to wait for");
    Check(now(table(1, 5, 1, 1)) == Code::Cancelled, "a frame that went out is not sent again");
    f.Reached(Lane::Graphics, 7);
    Check(f.Users(1, 0, 1024).any && f.Finished(Lane::Graphics) == 1 && f.Finished(Lane::Compute) == 0, "one queue of two is done");
    f.Reached(Lane::Compute, 3);
    Check(!f.Users(1, 0, 1024).any && f.Open() == 0 && f.Finished(Lane::Compute) == 1 && f.Until(Lane::Compute, 1) == 3, "both are done");
    // our own storage
    std::vector<u64> gone;
    u64 made = 0;
    auto stores = std::make_unique<Stores>(Stores::Backend{[&](const Shape& s) { return s.bytes > 4096 ? 0 : ++made; }, [&](u64 a) { gone.push_back(a); }});
    Check(stores->Take({.bytes = 64}, Owner::Borrowed) == nullptr, "somebody else's storage is not ours to make");
    Check(stores->Take({.bytes = 8192}, Owner::Scratch) == nullptr, "no room");
    auto a = stores->Take({.bytes = 64}, Owner::Scratch);
    const u64 first = a->allocation, was = a->storage;
    auto b = stores->Take({.bytes = 64}, Owner::Scratch);
    Check(b->allocation != first, "scratch that is held is not given out again");
    a.reset(), a = stores->Take({.bytes = 64}, Owner::Scratch);
    Check(a->allocation == first && a->storage != was, "scratch that was let go of is, as other storage");
    b.reset(), b = stores->Take({.bytes = 128}, Owner::Scratch);
    Check(b->allocation == 3, "but not for another shape");
    auto h = stores->Take({.bytes = 64}, Owner::Persistent);
    const u64 history = h->allocation;
    h.reset();
    Check(gone == std::vector<u64>{history}, "persistent storage goes with its last holder");
    stores->Tick(1), stores->Tick(1);
    Check(gone.size() == 2 && gone[1] == 2, "scratch nobody takes goes");
    stores.reset();
    Check(gone.size() == 2, "what is held outlives the one who made it");
    a.reset(), b.reset();
    Check(gone.size() == 4, "and goes when it is let go of");
    const std::vector<PassDecl> two{{"a", {{k, Stage::Compute, true, {}}}}, {"b", {{k, Stage::Pixel, false, {}}}}};
    Check(UsageOf(two, k) == (Work(Stage::Compute, true) | Work(Stage::Pixel, false)) && UsageOf(two, t) == 0, "what a resource is used for");
}
/// Every order of the three sides' steps, for each kind of writer; and with each of the three rules broken
void Orders() {
    using namespace orders;
    const std::pair<Writer, const char*> writers[] = {{Writer::InPlace, "writes in place"}, {Writer::InPlaceThenRenamed, "writes in place, then renames"}, {Writer::GivesAway, "gives it away"}};
    const std::pair<Broken, const char*> ways[] = {{Broken::Nothing, "as it is meant"}, {Broken::ReservedAfterSubmission, "reserved only behind the submission"}, {Broken::ClaimOverBeforeTheCopy, "the claim over before the bytes are written"},
                                                   {Broken::MarkAfterTheFacts, "the mark taken behind the facts"}};
    for (const auto& [b, way] : ways) {
        u64 wrong = 0, between = 0;
        std::string line, first;
        for (const auto& [w, name] : writers) {
            const auto r = Every(w, b);
            line += std::string(line.empty() ? "" : "; ") + name + ": " + std::to_string(r.orders) + " orders, " + std::to_string(r.sent) + " went out, " + std::to_string(r.refused_claims) + " claims refused, " + std::to_string(r.wrong) + " wrong";
            wrong += r.wrong, between += r.between;
            if (first.empty()) first = r.first;
            if (b == Broken::Nothing) Check(r.sent > 0 && r.refused_claims > 0 && r.wrong == 0, std::string{"every order, "} + name + ":" + r.first);
        }
        std::printf("  every order, %s: %s%s%s\n", way, line.c_str(), first.empty() ? "" : "; the first:", first.c_str());
        if (b != Broken::Nothing) Check(wrong > 0, std::string{way} + ": nobody notices");
        if (b == Broken::ReservedAfterSubmission) Check(between > 0, "the order between the look and the word is not among them");
    }
}
} // namespace
int main(int argc, char** argv) {
    const u32 n = argc > 1 ? static_cast<u32>(std::atoi(argv[1])) : 400;
    Rules(), Orders();
    for (u32 seed = 1; seed <= n; ++seed) { World w{seed, Without::Nothing}; w.Run(24); Check(w.faults == 0, "world " + std::to_string(seed) + ": " + w.first); }
    const Tally t = g;
    std::printf("%llu worlds, %llu frames: %llu sent whole, %llu cut short, %llu given up before they went out, %llu planned again, %llu left to the game's path\n", static_cast<unsigned long long>(t.judged), static_cast<unsigned long long>(t.frames), static_cast<unsigned long long>(t.sent),
                static_cast<unsigned long long>(t.cut), static_cast<unsigned long long>(t.dropped), static_cast<unsigned long long>(t.replanned), static_cast<unsigned long long>(t.fallbacks));
    std::printf("  %llu renamed, %llu written in place, %llu addresses used again, %llu resized, %llu levels; %llu uses kept an old version, the game was held back %llu times, scratch was used again %llu times\n", static_cast<unsigned long long>(t.renamed), static_cast<unsigned long long>(t.in_place),
                static_cast<unsigned long long>(t.reused_address), static_cast<unsigned long long>(t.resized), static_cast<unsigned long long>(t.levels), static_cast<unsigned long long>(t.kept_old), static_cast<unsigned long long>(t.gates), static_cast<unsigned long long>(t.reused_scratch));
    Check(t.sent > n && t.cut > n && t.dropped > n && t.replanned > n && t.renamed > n && t.in_place > n && t.reused_address > 0 && t.resized > n / 4 && t.levels > n / 4 && t.kept_old > n && t.gates > n && t.reused_scratch > n, "everything happened");
    std::printf("  %llu times the world moved on while a frame was going out\n", static_cast<unsigned long long>(t.while_going));
    Check(t.while_going > n, "nothing happens while frames go out");
    const std::pair<Without, const char*> less[] = {{Without::ReserveBeforeSubmission, "reserved only behind the submission"}, {Without::ClaimUntilWritten, "a claim is over before the bytes are written"}, {Without::MarkBeforeFacts, "the mark is taken behind the facts"},
        {Without::AskBeforeWrite, "the game writes without asking"}, {Without::AskBeforeFree, "the game frees without asking"}, {Without::LookAgain, "nobody looks again before the frame goes out"},
        {Without::HoldUntilDone, "let go of when it is sent"}, {Without::WaitForBothQueues, "one queue is taken for both"}, {Without::HoldWhenGivenUp, "a frame cut short is let go of"}, {Without::HandOver, "the next frame does not know this one"}, {Without::HandOverOfAPart, "a frame cut short hands on as if it had run"}};
    for (const auto& [what, name] : less) {
        u32 seen = 0;
        std::string first;
        for (u32 seed = 1; seed <= 100; ++seed) { World w{seed, what}; w.Run(24); seen += w.faults != 0; if (first.empty()) first = w.first; }
        std::printf("  %s: seen in %u of 100 worlds (%s)\n", name, seen, first.c_str());
        Check(seen > 0, std::string(name) + ": nobody notices");
    }
    std::printf("%s flights: %d checks, %d failed\n", g_failed == 0 ? "PASS" : "FAIL", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
