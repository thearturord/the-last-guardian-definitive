// SPDX-License-Identifier: GPL-2.0-or-later
// The stages of native/compute_extra/stages.h through the frame planner, without a device:
//   each stage plans in the game's order, four frames in a row, each frame on what the one before left (Carried);
//   a history read waits for the write of the frame before (a barrier in front of it) and only with that frame's carry;
// and is refused when broken on purpose: the steps out of order, a history pair collapsed into one buffer (read and written by one
// dispatch), a history half the caller did not publish.
#include <cstdio>
#include <numeric>
#include "compute_extra/stages.h"

namespace {
int failed = 0, checks = 0;
void Expect(bool ok, const std::string& what) { ++checks; if (!ok) ++failed, std::printf("FAIL %s\n", what.c_str()); }
} // namespace

int main() {
    using namespace compute_extra::stages;
    using namespace render;
    const auto natural = [](const Chain& s) { std::vector<u32> o(s.steps.size()); std::iota(o.begin(), o.end(), 0u); return o; };
    const auto plan = [&](const Chain& s, const std::vector<u32>& order, u32 base, u64 frame, const Carried& before, int unpublished = -1) {
        const auto passes = Declare(s, order, base);
        return PlanFrame(passes, TableFor(s, order, base, frame, unpublished), {}, before);
    };
    // 1. four frames of each stage, chained
    struct Case { const char* name; Chain (*make)(u64); u32 base; };
    const Case kinds[] = {{"vertex clusters", [](u64) { return VertexClusters(); }, 100}, {"fur", Fur, 200}, {"grass", Grass, 300}};
    for (const Case& k : kinds) {
        Carried carried;
        for (u64 f = 0; f < 4; ++f) {
            const Chain s = k.make(f);
            const auto p = plan(s, natural(s), k.base, f, carried);
            Expect(ok(p), std::string(k.name) + ": frame " + std::to_string(f) + " plans");
            if (!ok(p)) break;
            const auto& made = std::get<FramePlan>(p);
            if (s.roles[3].history && f > 0) {
                // the history read waits for the frame before's write of that half: a barrier on it in front of the update
                const Key half{1, k.base + (s.steps[0].uses[k.base == 200 ? 3 : 2].role), 1, Kind::Resource};
                bool barrier = false;
                for (const auto& b : made.steps.at(0).before) barrier |= b.resource == half;
                Expect(barrier, std::string(k.name) + ": frame " + std::to_string(f) + " waits for the write of the frame before");
                // without that frame's carry there is nothing to wait for
                const auto alone = plan(s, natural(s), k.base, f, {});
                bool none = ok(alone);
                if (none) for (const auto& b : std::get<FramePlan>(alone).steps.at(0).before) none &= !(b.resource == half);
                Expect(none, std::string(k.name) + ": the wait comes from the carry");
            }
            carried = made.after;
        }
    }
    // 2. refused on purpose
    {
        const Chain s = VertexClusters();
        Expect(!ok(plan(s, {1, 0, 2}, 100, 0, {})), "vertex clusters: animation before the simulation is refused");
        Expect(!ok(plan(s, {0, 2, 1}, 100, 0, {})), "vertex clusters: apply before the animation is refused");
        Expect(!ok(plan(s, {2, 1, 0}, 100, 0, {})), "vertex clusters: the order reversed is refused");
    }
    for (const Case& k : {kinds[1], kinds[2]}) {
        // the pair collapsed: the update reads and writes one half
        Chain s = k.make(1);
        for (auto& u : s.steps[0].uses) if (u.write && s.roles[u.role].history) for (auto& v : s.steps[0].uses) if (!v.write && s.roles[v.role].history) v.role = u.role;
        Expect(!ok(plan(s, natural(s), k.base, 1, {})), std::string(k.name) + ": one buffer for both halves is refused");
        // the half it reads not published
        const Chain t = k.make(1);
        u32 read = 0;
        for (const auto& u : t.steps[0].uses) if (!u.write && t.roles[u.role].history) read = u.role;
        Expect(!ok(plan(t, natural(t), k.base, 1, {}, int(read))), std::string(k.name) + ": an unpublished history half is refused");
        // and the half it writes not published changes nothing (written whole before anybody reads it)
        u32 written = 0;
        for (const auto& u : t.steps[0].uses) if (u.write && t.roles[u.role].history) written = u.role;
        Expect(ok(plan(t, natural(t), k.base, 1, {}, int(written))), std::string(k.name) + ": the half written needs nothing published");
    }
    std::printf("%s compute_extra stages: vertex clusters, fur and grass planned four frames each in the game's order, history waits from the carry, "
                "6 broken versions refused; %d checks, %d failed\n",
                failed ? "FAIL" : "PASS", checks, failed);
    return failed ? 1 : 0;
}
