// SPDX-License-Identifier: GPL-2.0-or-later
// How long storage lives, against a world that does not keep still: a game that renames, rewrites, deletes and reuses its memory whenever it likes, a level that ends, targets that are resized,
// frames given up before, between and after their submissions, and a device that is some frames behind on two queues. The bookkeeping here shares nothing with Flights and Stores: every piece
// of memory knows who it belongs to and how often it was written from the CPU, and when the device finishes a piece of work, all it names has to be as it was planned.
#include <deque>
#include "plan_cases.h"
#include "render_core/flights.h"
namespace {
using namespace cases;
int g_checks = 0, g_failed = 0;
void Check(bool good, const std::string& what) {
    ++g_checks;
    if (!good && ++g_failed <= 12) std::printf("FAIL %s\n", what.c_str());
}
/// What is left out, to see that it is missed
enum class Without { Nothing, AskBeforeWrite, AskBeforeFree, LookAgain, HoldUntilDone, WaitForBothQueues, HoldWhenGivenUp, HandOver, HandOverOfAPart };
struct Tally { u64 frames, sent, replanned, fallbacks, kept_old, cut, dropped, levels, resized, renamed, in_place, reused_address, reused_scratch, gates, judged, faults; } g{};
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
            if (no != Without::AskBeforeFree) if (const auto u = flights.Users(d.first, 0, ~0ull); u.any) { ++g.gates; return false; }
            memory[d.first].alive = false;
            return true;
        });
    }
    void Event() {
        if (game.empty()) return;
        Thing_& t = game[Roll(static_cast<u32>(game.size()))];
        switch (Roll(12)) {
        case 0: case 1: ++g.renamed, Free(t.allocation), t.allocation = GameMemory(), ++t.storage, ++t.content; break; // a map that discards
        case 2: case 3: case 4: { // written in place: allowed when nobody reads it any more, or when the frame that would is still here to notice
            if (!flights.Write(t.allocation, 0, ~0ull) && no != Without::AskBeforeWrite) { ++g.gates, ++g.renamed, Free(t.allocation), t.allocation = GameMemory(), ++t.storage, ++t.content; break; }
            ++g.in_place, ++memory[t.allocation].written, ++t.content;
            break; }
        case 5: { // gone, and another resource at its address at once: the same memory for somebody else
            const u64 a = t.allocation;
            if (no != Without::AskBeforeFree) if (flights.Users(a, 0, ~0ull).any) { ++g.gates, Free(a), t = {.key = NewKey(), .allocation = GameMemory(), .image = t.image}; break; }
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
        Frame f{.table = Facts()};
        std::vector<Key> scratch;
        for (u32 i = 0, n = 1 + Roll(3); i < n; ++i) {
            const bool image = Roll(2) == 0;
            f.own.push_back(stores.Take(image ? shape : Shape{.bytes = 4 * Unit}, Owner::Scratch));
            const u64 a = f.own.back()->allocation;
            if (memory[a].owner != 0 && !names.empty()) memory[a].owner = next_owner++; // (its use is another one from here on)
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
        f.plan = std::get<FramePlan>(made), f.id = flights.Hold(f.passes, f.table);
        for (const PassDecl& p : f.passes) for (const PassUse& u : p.uses) { const u64 a = f.table.Find(u.resource)->lease->allocation; f.saw[a] = memory[a]; }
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
    void Send(Frame& f, std::size_t steps) {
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
            open[l].value = ++sent[l], flights.Submitted(f.id, static_cast<Lane>(l), sent[l]), queue[l].push_back(std::move(open[l])), open[l] = {};
        };
        for (std::size_t s = 0; s < steps; ++s) {
            PlanStep step = f.plan.steps[s];
            const std::size_t l = static_cast<std::size_t>(step.lane), o = 1 - l;
            if (!step.waits.empty() || step.waits_frame != 0) flush(l);
            for (const u32 w : step.waits) { flush(o), open[l].waits[o] = std::max(open[l].waits[o], value[w].second); }
            if (step.waits_frame != 0) open[l].waits[o] = std::max(open[l].waits[o], flights.Until(static_cast<Lane>(o), step.waits_frame));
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
                const auto stale = flights.Current(f->id, now);
                if (stale && no != Without::LookAgain) {
                    f->own.clear(), flights.Close(f->id), ++g.replanned;
                    if (tries < 2) { ++frame; continue; }
                    ++g.fallbacks; // the game's own path draws this one; nothing of ours went out
                    break;
                }
                for (const PassDecl& p : f->passes) for (const PassUse& u : p.uses) if (const ResourceState* r = now.Find(u.resource); r == nullptr || r->storage != f->table.Find(u.resource)->storage) { ++g.kept_old; break; }
                const u32 how = Roll(10); // given up before anything went out, in the middle, or not at all
                const std::size_t steps = how == 0 ? 0 : how <= 2 ? Roll(static_cast<u32>(f->plan.steps.size())) : f->plan.steps.size();
                Send(*f, steps);
                left = steps == f->plan.steps.size() || no == Without::HandOverOfAPart ? f->plan.after : Left(f->plan, left, steps);
                f->own.clear();
                if (no == Without::HoldWhenGivenUp && steps < f->plan.steps.size()) Forget(*f);
                if (no == Without::HoldUntilDone) Forget(*f);
                flights.Close(f->id);
                if (steps == f->plan.steps.size()) ++g.sent, Results(*f);
                else ++(steps == 0 ? g.dropped : g.cut), history[0] = {}, history_content[0] = 0; // (half a frame's history is nobody's)
                break;
            }
            for (u32 k = Roll(4); k-- > 0;) Event(), Device();
            stores.Tick(3);
        }
        for (u32 k = 0; k < 4000 && !(queue[0].empty() && queue[1].empty()); ++k) Device();
        if (!queue[0].empty() || !queue[1].empty()) Fault("the device waits for something that never comes");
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
    Flights f;
    const auto id = f.Hold(p, table(1, 5, 1, 1));
    const auto now = [&](const ResourceTable& x) { const auto r = f.Current(id, x); return r ? r->code : Code::None; };
    Check(now(table(1, 5, 1, 1)) == Code::None, "nothing changed");
    Check(now(table(1, 6, 2, 1)) == Code::None, "renamed: the old version is held");
    Check(now(table(1, 0, 0, 1, false)) == Code::None, "deleted: the old version is held");
    Check(now(table(1, 6, 1, 1)) == Code::Stale, "written in place: plan again");
    { Flights w; const auto i = w.Hold(p, table(1, 5, 1, 1));
      Check(w.Write(1, 0, 4) && w.Current(i, table(1, 6, 2, 1)).has_value(), "written in place and renamed after that: plan again");
      w.Submitted(i, Lane::Compute, 1), w.Close(i);
      Check(!w.Write(1, 0, 4) && w.Write(1, 1024, 2048) && w.Write(3, 0, 4), "not while the device reads it");
      w.Reached(Lane::Compute, 1);
      Check(w.Write(1, 0, 4), "and then it may"); }
    Check(now(table(1, 5, 1, 2)) == Code::Stale, "the target was resized: plan again");
    Check(now(table(2, 5, 1, 1)) == Code::WrongEpoch, "another level");
    Check(f.Users(1, 0, 1024).any && f.Users(1, 0, 1024).open && !f.Users(1, 0, 1024).writes && !f.Users(1, 1024, 2048).any && f.Users(101, 0, 1).writes, "who uses what");
    f.Submitted(id, Lane::Graphics, 7), f.Submitted(id, Lane::Compute, 3), f.Close(id);
    Check(f.Until(Lane::Graphics, 1) == 7 && f.Until(Lane::Compute, 1) == 3 && f.Until(Lane::Graphics, 0) == 0, "what to wait for");
    Check(now(table(1, 5, 1, 1)) == Code::Cancelled, "a closed frame is not sent again");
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
} // namespace
int main(int argc, char** argv) {
    const u32 n = argc > 1 ? static_cast<u32>(std::atoi(argv[1])) : 400;
    Rules();
    for (u32 seed = 1; seed <= n; ++seed) { World w{seed, Without::Nothing}; w.Run(24); Check(w.faults == 0, "world " + std::to_string(seed) + ": " + w.first); }
    const Tally t = g;
    std::printf("%llu worlds, %llu frames: %llu sent whole, %llu cut short, %llu given up before they went out, %llu planned again, %llu left to the game's path\n", static_cast<unsigned long long>(t.judged), static_cast<unsigned long long>(t.frames), static_cast<unsigned long long>(t.sent),
                static_cast<unsigned long long>(t.cut), static_cast<unsigned long long>(t.dropped), static_cast<unsigned long long>(t.replanned), static_cast<unsigned long long>(t.fallbacks));
    std::printf("  %llu renamed, %llu written in place, %llu addresses used again, %llu resized, %llu levels; %llu uses kept an old version, the game was held back %llu times, scratch was used again %llu times\n", static_cast<unsigned long long>(t.renamed), static_cast<unsigned long long>(t.in_place),
                static_cast<unsigned long long>(t.reused_address), static_cast<unsigned long long>(t.resized), static_cast<unsigned long long>(t.levels), static_cast<unsigned long long>(t.kept_old), static_cast<unsigned long long>(t.gates), static_cast<unsigned long long>(t.reused_scratch));
    Check(t.sent > n && t.cut > n && t.dropped > n && t.replanned > n && t.renamed > n && t.in_place > n && t.reused_address > 0 && t.resized > n / 4 && t.levels > n / 4 && t.kept_old > n && t.gates > n && t.reused_scratch > n, "everything happened");
    const std::pair<Without, const char*> less[] = {{Without::AskBeforeWrite, "the game writes without asking"}, {Without::AskBeforeFree, "the game frees without asking"}, {Without::LookAgain, "nobody looks again before the frame goes out"},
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
