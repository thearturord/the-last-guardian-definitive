// SPDX-License-Identifier: GPL-2.0-or-later
// M3, L2.5 check 4, as far as the recorded frames go: skinning -> both light passes -> G-buffer, real ones. chain DATASET USES-FILE... -- ASKED-FILE...
// Declared: what the native passes' own schedules say (made from published scene facts) and the recorded bindings of the game's skinning, which is an import. Observed, by others: what the game's
// own G-buffer draws had bound, and what the built library looked up while it recorded each native pass.
//   1 every observed access lies in a declared one; what is declared and never seen is counted
//   2 our planner makes a plan of the declared frame; a buffer the frame's skinning writes is not ready until that dispatch has run
//   3 a judge that knows only bytes and stages finds an order in the plan for every pair of observed accesses that needs one
//   4 wrong on purpose: a read left out, a dispatch left out, its order turned, a writer nobody knows, each barrier left out. Each has to be noticed, and by whom is said
// Not in it: the lighting itself, the GPU cull that writes group lists, uploads and clears (no recording has them). The verdict says so and is never a PASS of L2.5.
#include <algorithm>
#include <cinttypes>
#include <map>
#include "accesses.h"
#include "dataset.h"
#include "render_core/frame_plan.h"
using namespace render;
using accesses::Access, dataset::json;
namespace {
u32 checks = 0, failed = 0;
bool Check(bool ok, const std::string& what) { ++checks; if (!ok && ++failed <= 40) std::printf("FAIL %s\n", what.c_str()); return ok; }
std::string Text(const Access& a) { char t[96]; std::snprintf(t, sizeof t, "%s %" PRIx64 "+%" PRIu64 " %s%s", a.image ? "view" : "buffer", a.at, a.bytes, StageName(a.stage), a.write ? " written" : ""); return t; }
bool Meet(const Access& a, const Access& b) { return a.image == b.image && a.at < b.at + b.bytes && b.at < a.at + a.bytes; }
struct Step { std::string name; std::set<Access> declared, observed; bool import{}; };
struct Recorded { u64 number{}; std::vector<Step> nodes; std::vector<Access> before; /* what the frame before's skinning wrote */ };

/// The declared frame for the planner. Memory is one allocation by address, so two names of the same bytes meet
struct Declared {
    ResourceTable table{FrameStamp{1, 1, 1}};
    std::map<std::tuple<bool, u64, u64>, Key> keys;
    std::map<Key, std::tuple<bool, u64, u64>> places;
    std::vector<PassDecl> passes;
    u64 pending{};
    Declared(const Recorded& f, bool ready_ones_wait = true) {
        u32 next = 0;
        for (const Step& n : f.nodes) {
            PassDecl d{.name = n.name};
            for (const Access& a : n.declared) {
                auto& k = keys[{a.image, a.at, a.bytes}];
                if (!k.valid()) {
                    k = Key{1, ++next, 1, Kind::Resource}, places[k] = {a.image, a.at, a.bytes};
                    table.Set({k, 1, 1, std::make_shared<const Backing>(Backing{a.image ? 1'000'000 + a.at : 1, a.image ? 0 : a.at, a.bytes, 1}), Readiness::Ready, 0, a.image, Provenance::EngineImport, Owner::Borrowed, 0, 0, 0, a.image ? 1u : 0u, a.image ? 1u : 0u});
                }
                d.uses.push_back({k, a.stage, a.write, {}});
            }
            passes.push_back(std::move(d));
        }
        // what the skinning of this frame fills, it fills before anybody may read it: pending, with the last dispatch in front of the first reader as its writer
        for (const auto& [place, k] : keys) {
            if (std::get<0>(place) || !ready_ones_wait) continue;
            const Access whole{false, std::get<1>(place), std::get<2>(place)};
            u32 writer = 0;
            bool read = false;
            for (u32 p = 0; p < f.nodes.size() && !read; ++p) {
                for (const Access& a : f.nodes[p].declared) read |= !a.write && std::tuple{a.image, a.at, a.bytes} == place;
                if (!read) for (const Access& a : f.nodes[p].declared) if (a.write && !a.image && a.at <= whole.at && whole.at + whole.bytes <= a.at + a.bytes) writer = p + 1;
            }
            if (!read || writer == 0) continue;
            ResourceState s = *table.Find(k);
            s.ready = Readiness::Pending, s.writer = writer, table.Set(s), ++pending;
        }
    }
};
/// Pairs of accesses (by `what`) the plan leaves without an order. A barrier counts for the bytes it names and the kinds of work it names; one through a third pass (a chain) counts if its first
/// half names the earlier work and its second half the later
struct Left { u64 pairs{}, bare{}; std::string first; std::set<std::pair<u32, u32>> between; };
Left Judge(const Recorded& f, const FramePlan& plan, const Declared& d, std::set<Access> Step::* what) {
    Left l;
    std::vector<u32> place(f.nodes.size());
    for (u32 s = 0; s < plan.steps.size(); ++s) place[plan.steps[s].pass] = s;
    const auto covers = [&](const PlannedBarrier& b, const Access& a, u64 from, u64 to) {
        if (!b.resource.valid()) return true;
        const auto [image, at, bytes] = d.places.at(b.resource);
        return image == a.image && at + std::min(b.part.begin, bytes) <= from && to <= at + std::min(b.part.end, bytes);
    };
    std::vector<std::set<Access>> writes(f.nodes.size());
    for (u32 p = 0; p < f.nodes.size(); ++p) for (const Access& x : f.nodes[p].*what) if (x.write) writes[p].insert(x);
    for (u32 q = 0; q < f.nodes.size(); ++q) for (const Access& y : f.nodes[q].*what) for (u32 p = 0; p < q; ++p) for (const Access& x : y.write ? f.nodes[p].*what : writes[p]) {
        if (!(x.write || y.write) || !Meet(x, y)) continue;
        ++l.pairs;
        const u64 from = std::max(x.at, y.at), to = std::min(x.at + x.bytes, y.at + y.bytes);
        bool good = false;
        WorkMask reached = Work(x.stage, x.write);
        for (u32 s = place[p] + 1; s <= place[q] && !good; ++s) {
            WorkMask now = reached;
            for (const PlannedBarrier& b : plan.steps[s].before) if ((b.from & reached) != 0 && covers(b, y, from, to)) now |= b.to, good |= (b.to & Work(y.stage, y.write)) != 0; // (also between two works of one kind)
            reached = now;
        }
        if (good) continue;
        l.between.insert({p, q});
        if (l.bare++ == 0) l.first = f.nodes[p].name + " (" + Text(x) + ") -> " + f.nodes[q].name + " (" + Text(y) + ")";
    }
    return l;
}
Result<FramePlan> Plan(const Declared& d) { return PlanFrame(d.passes, d.table); }
std::string Word(const Result<FramePlan>& r) { return ok(r) ? "planned" : std::string{CodeName(std::get<Refusal>(r).code)}; }
} // namespace
int main(int argc, char** argv) {
    dataset::Set set;
    if (const std::string why = argc < 4 ? "chain DATASET USES... -- ASKED..." : set.Open(argv[1]); !why.empty()) return std::printf("FAIL %s\n", why.c_str()), 1;
    std::map<std::pair<u64, std::string>, std::set<Access>> uses, asked;
    bool second = false;
    for (int i = 2; i < argc; ++i) {
        if (std::string{argv[i]} == "--") { second = true; continue; }
        for (auto& p : accesses::Read(argv[i])) (second ? asked : uses)[{p.frame, p.name}] = std::move(p.all);
    }
    std::vector<Recorded> frames;
    u64 last = 0;
    std::vector<Access> wrote;
    for (const auto& f : set.frames) {
        Recorded x{.number = f.Number(), .before = wrote};
        wrote.clear();
        for (const auto& d : set.dispatches) { // (recorded in the order of the stream)
            if (d.order <= last || d.order > f.dispatches_before) continue;
            Step n{.name = "skinning " + std::to_string(d.order), .import = true};
            for (const auto& b : d.bindings) if (b.address != 0 && b.bytes != 0) n.declared.insert({false, b.address, b.bytes, Stage::Compute, b.written});
            for (const Access& a : n.declared) if (a.write) wrote.push_back(a);
            n.observed = n.declared, x.nodes.push_back(std::move(n));
        }
        last = f.dispatches_before;
        for (const char* pass : {"light 1", "light 2", "g-buffer depth", "g-buffer colour"}) {
            Step n{.name = pass};
            if (const auto it = uses.find({x.number, pass}); it != uses.end()) n.declared = it->second;
            Check(!n.declared.empty(), "frame " + std::to_string(x.number) + ": " + pass + " declares what it uses");
            x.nodes.push_back(std::move(n));
        }
        for (const auto& g : set.passes) if (g.Number() == x.number && g.line["pass"] == "gbuffer") for (const bool colour : {false, true}) { // the game's own draws, as its backend bound them
            auto& seen = x.nodes[x.nodes.size() - (colour ? 1 : 2)].observed;
            for (const json& d : json::parse(set.Text(g, colour ? "colour_draws" : "depth_draws"))["draws"]) {
                for (const char* stage : {"vs", "ps"}) if (d.contains(stage)) {
                    const Stage st = *stage == 'v' ? Stage::Vertex : Stage::Pixel;
                    for (const json& b : d[stage]["buffers"]) if (b[0] == "view" && b[2].get<u64>() != 0 && b[3].get<u64>() != 0) seen.insert({false, b[2], b[3], st, false});
                    for (const json& i : d[stage]["images"]) if (i[1].get<u64>() != 0) seen.insert({true, i[1], 1, st, false});
                }
                const u64 at = d["index"][1], bytes = d["index"][2];
                if (d["kind"] == 2) seen.insert({false, at, bytes, Stage::Index, false}), seen.insert({false, d["args"][1].get<u64>() + d["args"][3].get<u64>(), 20, Stage::Indirect, false});
                else seen.insert({false, at + d["a"][1].get<u64>() * 2, d["a"][0].get<u64>() * 2, Stage::Index, false});
            }
            const json& after = g.line["snapshots"]["after"];
            seen.insert({true, after[7]["view"], 1, Stage::DepthTarget, true});
            if (colour) for (u32 t = 0; t < 5; ++t) seen.insert({true, after[t]["view"], 1, Stage::ColorTarget, true});
        }
        frames.push_back(std::move(x));
    }
    u64 orders = 0, barriers = 0, pending = 0, again = 0, old = 0, seen_out = 0, tried_out = 0, dispatches_out = 0, dispatches_refused = 0, reads_out = 0, reads_seen = 0, reads_judged = 0, nobody = 0, nobody_judged = 0, looked = 0;
    std::map<std::string, std::array<u64, 4>> sums; // pass -> declared, observed, observed and not declared, declared and never observed
    std::map<std::string, u64> turned, unknown;
    for (Recorded& f : frames) {
        const std::string at = "frame " + std::to_string(f.number) + ": ";
        // 1
        for (Step& n : f.nodes) {
            if (n.import) continue;
            const auto in = [&](const Access& o, const std::set<Access>& all, bool any_stage) { return std::any_of(all.begin(), all.end(), [&](const Access& d) { return d.image == o.image && d.at <= o.at && o.at + o.bytes <= d.at + d.bytes && (any_stage || (d.stage == o.stage && d.write == o.write)); }); };
            auto& s = sums[n.name];
            s[0] += n.declared.size();
            std::set<Access> hit;
            // (the library asks for a whole index or argument buffer, of which the pass declares the part it reads)
            const auto part = [&](const Access& o, const std::set<Access>& all) { return std::any_of(all.begin(), all.end(), [&](const Access& d) { return !o.image && !d.image && (d.stage == Stage::Index || d.stage == Stage::Indirect) && o.at <= d.at && d.at + d.bytes <= o.at + o.bytes; }); };
            const auto look = [&](const std::set<Access>& all, const char* who, bool any_stage) {
                for (const Access& o : all) {
                    ++s[1];
                    if (!in(o, n.declared, any_stage) && !(any_stage && part(o, n.declared))) ++s[2], Check(false, at + n.name + ", " + who + ": not declared: " + Text(o));
                    for (const Access& d : n.declared) if (Meet(d, o)) hit.insert(d);
                }
            };
            look(n.observed, "bound by the game", false);
            const auto it = asked.find({f.number, n.name.starts_with("g-buffer") ? "g-buffer" : n.name});
            if (Check(it != asked.end() && !it->second.empty(), at + n.name + ": the library's own look-ups are there")) {
                looked += it->second.size();
                if (n.name.starts_with("g-buffer")) { // (both of its passes are recorded by one job)
                    std::set<Access> both = f.nodes[f.nodes.size() - 1].declared;
                    both.insert(f.nodes[f.nodes.size() - 2].declared.begin(), f.nodes[f.nodes.size() - 2].declared.end());
                    for (const Access& o : it->second) Check(in(o, both, true) || part(o, both), at + n.name + ", looked up by the library: not declared: " + Text(o));
                } else {
                    look(it->second, "looked up by the library", true);
                    // (a light pass has no bindings of the game's on record: what it was seen to look up, with the stage it declares for it)
                    for (const Access& d : n.declared) for (const Access& o : it->second) if (Meet(d, o)) { n.observed.insert(d); break; }
                    for (const Access& d : n.declared) if (d.write) n.observed.insert(d), hit.insert(d); // (its target is a parameter of the pass)
                }
            }
            s[3] += n.declared.size() - hit.size();
        }
        // 2
        const Declared d{f};
        const auto made = Plan(d);
        if (!Check(ok(made), at + "a plan: " + Word(made) + (ok(made) ? "" : " " + std::get<Refusal>(made).detail))) continue;
        const FramePlan& plan = std::get<FramePlan>(made);
        barriers += plan.barriers, pending += d.pending;
        // 3
        const auto l = Judge(f, plan, d, &Step::observed);
        orders += l.pairs;
        Check(l.pairs != 0 && l.bare == 0, at + std::to_string(l.bare) + " of " + std::to_string(l.pairs) + " observed pairs without an order: " + l.first);
        for (const Step& n : f.nodes) if (!n.import) for (const Access& a : n.observed) { // the frame before
            const auto met = [&](const Access& w) { return Meet(a, w); };
            const bool was = std::any_of(f.before.begin(), f.before.end(), met);
            bool is = false;
            for (const Step& m : f.nodes) if (m.import) for (const Access& w : m.observed) is |= w.write && Meet(a, w);
            old += was && !is, again += was && is;
        }
        // 4
        const Recorded right = f;
        for (u32 p = 0; p < right.nodes.size(); ++p) {
            if (!right.nodes[p].import) continue;
            const auto read = [&](const Access& w) { for (u32 q = p + 1; q < right.nodes.size(); ++q) for (const Access& r : right.nodes[q].observed) if (!r.write && Meet(w, r)) return true; return false; };
            if (std::none_of(right.nodes[p].declared.begin(), right.nodes[p].declared.end(), [&](const Access& w) { return w.write && read(w); })) continue;
            { // the dispatch does not say it writes: the buffers that wait for it name it as their writer still
                Declared x{right};
                for (auto& u : x.passes[p].uses) u.write = false;
                ++dispatches_out, dispatches_refused += !ok(Plan(x));
            }
            if (p % 8 == 0) { // and turned: it comes behind the passes that read it
                Declared x{right};
                std::rotate(x.passes.begin() + p, x.passes.begin() + p + 1, x.passes.end());
                for (const auto& [place, k] : x.keys) if (auto s = *x.table.Find(k); s.writer > p + 1) --s.writer, x.table.Set(s); else if (s.writer == p + 1) s.writer = static_cast<u32>(x.passes.size()), x.table.Set(s);
                ++turned[Word(Plan(x))];
            }
        }
        { // a writer nobody knows
            Declared x{right};
            for (const auto& [place, k] : x.keys) if (auto s = *x.table.Find(k); s.writer != 0) { s.writer = 0, x.table.Set(s); break; }
            ++unknown[Word(Plan(x))];
        }
        for (u32 q = 0; q < right.nodes.size(); ++q) { // a pass does not say that it reads one of the buffers made in this frame: the observed side has to show it, and the judge a pair without an order
            if (right.nodes[q].import) continue;
            u32 tried = 0;
            for (const Access& r : right.nodes[q].declared) {
                if (r.write || !right.nodes[q].observed.contains(r)) continue;
                bool here = false;
                for (u32 p = 0; p < q; ++p) for (const Access& w : right.nodes[p].observed) here |= w.write && Meet(w, r);
                if (!here || ++tried > 6) continue;
                Recorded x = right;
                std::erase_if(x.nodes[q].declared, [&](const Access& a) { return !a.write && Meet(a, r); });
                ++reads_out;
                reads_seen += std::none_of(x.nodes[q].declared.begin(), x.nodes[q].declared.end(), [&](const Access& a) { return Meet(a, r) && a.at <= r.at && r.at + r.bytes <= a.at + a.bytes; });
                const Declared y{x};
                // (the judge need not mind: where another pass of its level declares the same buffer, that one's barrier stands in front of both. With nobody declaring it there is no order left)
                if (const auto m = Plan(y); ok(m)) reads_judged += Judge(right, std::get<FramePlan>(m), y, &Step::observed).bare != 0;
                for (Step& n : x.nodes) if (!n.import) std::erase_if(n.declared, [&](const Access& a) { return !a.write && Meet(a, r); });
                const Declared z{x};
                if (const auto m = Plan(z); ok(m)) ++nobody, nobody_judged += Judge(right, std::get<FramePlan>(m), z, &Step::observed).bare != 0;
            }
        }
        if (f.number % 4 == 0) for (u32 s = 0; s < plan.steps.size(); ++s) for (u32 b = 0; b < plan.steps[s].before.size(); ++b) { // each barrier out
            FramePlan x = plan;
            x.steps[s].before.erase(x.steps[s].before.begin() + b);
            ++tried_out, seen_out += Judge(right, x, d, &Step::declared).bare != 0;
        }
    }
    for (const auto& [name, s] : sums) std::printf("%-16s declared %" PRIu64 ", observed %" PRIu64 ", observed and not declared %" PRIu64 ", declared and never observed %" PRIu64 "\n", name.c_str(), s[0], s[1], s[2], s[3]);
    const auto words = [](const std::map<std::string, u64>& m) { std::string t; for (const auto& [k, v] : m) t += (t.empty() ? "" : ", ") + k + " " + std::to_string(v); return t; };
    std::printf("plans: %zu frames, %" PRIu64 " barriers, %" PRIu64 " buffers that wait for this frame's skinning; %" PRIu64 " pairs of observed accesses need an order\n", frames.size(), barriers, pending, orders);
    std::printf("the frame before: %" PRIu64 " reads of what only its skinning wrote; %" PRIu64 " reads of memory that both frames' skinning writes in place (the frame's plan cannot order that one: the recorder's tracker does)\n", old, again);
    std::printf("wrong on purpose: a dispatch that hides its writes %" PRIu64 ", refused %" PRIu64 "; behind its readers: %s; a writer nobody knows: %s\n", dispatches_out, dispatches_refused, words(turned).c_str(), words(unknown).c_str());
    std::printf("  a read left out %" PRIu64 ": seen against the observed side %" PRIu64 ", by the judge %" PRIu64 " (the others are ordered by another pass's barrier); left out of every pass %" PRIu64 ", seen by the judge %" PRIu64 "; a barrier left out %" PRIu64 ", seen by the judge %" PRIu64 "\n", reads_out, reads_seen, reads_judged, nobody, nobody_judged, tried_out, seen_out);
    Check(dispatches_out != 0 && dispatches_refused == dispatches_out, "every dispatch that hides its writes is refused");
    Check(!turned.empty() && !turned.contains("planned"), "a dispatch behind its readers is refused");
    Check(!unknown.empty() && !unknown.contains("planned"), "a writer nobody knows is refused");
    Check(reads_out != 0 && reads_seen == reads_out, "every read left out is seen against the observed side");
    Check(nobody == reads_out && nobody_judged == nobody, "and by the judge, where no pass declares it");
    Check(tried_out != 0 && seen_out == tried_out, "every barrier left out is seen");
    Check(looked != 0, "the library was watched");
    std::printf("OPEN for L2.5: the lighting programs, the GPU cull that writes group lists, uploads and clears are not in this recording\n");
    std::printf("%s recorded chain, skinning to G-buffer: %zu frames, %u checks, %u failed\n", failed == 0 ? "PASS" : "FAIL", frames.size(), checks, failed);
    return failed != 0;
}
