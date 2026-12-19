// SPDX-License-Identifier: GPL-2.0-or-later
// native/compute_extra/rules.h against every live shape of the plan check: rules SHAPES.txt (shapes.py output)
//  1. work.h at this commit still refuses all 42 programs (they are the ones without a rule), and plans the 7 that older launches
//     counted without one;
//  2. compare grid and layout, weighted by dispatches. For particles the census gives only the layout. The
//     programs listed as refused are refused in every shape;
//  3. negative controls on every planned shape: each binding's size changed (doubled, or 16 bytes more), each image's format or
//     size changed, one binding more, one less: refused or another plan, never the recorded one; and every program's rule refuses
//     the shapes of every other program (unless their layouts are one: listed).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#include "compute_extra/rules.h"

namespace {
using namespace compute_extra;
struct Shape {
    std::string launch;
    u32 program{};
    u64 count{};
    bool indirect{};
    std::array<u32, 3> groups{};
    std::vector<u64> bytes;
    std::vector<Image> images;
    u32 samplers{}, wb{}, wi{};
};
Work Recorded(const Shape& s) { return Work{s.groups, u32(s.bytes.size()), u32(s.images.size()), s.samplers, s.wb, s.wi}; }
int failed = 0;
void Fail(const std::string& what) { if (++failed <= 40) std::printf("FAIL %s\n", what.c_str()); }
std::string Hex(u32 h) { char b[16]; std::snprintf(b, sizeof b, "%08x", h); return b; }
} // namespace

int main(int argc, char** argv) {
    constexpr std::array<Image, 1> emptyVolume{{{0,72,97,128}}};
    constexpr std::array<u64, 3> hugeNormals{6291456,65536ull*2048,64};
    static_assert(!compute_extra::Plan(0x576b40da, {}, emptyVolume));
    static_assert(!compute_extra::Plan(0xf9a5a832, hugeNormals, {}));
    if (argc < 2) return std::puts("rules SHAPES.txt"), 2;
    std::vector<Shape> shapes;
    std::ifstream in(argv[1]);
    for (std::string line; std::getline(in, line);) {
        std::istringstream l(line);
        Shape s;
        std::string program, kind, bar, t;
        l >> s.launch >> program >> s.count >> kind >> s.groups[0] >> s.groups[1] >> s.groups[2] >> bar;
        s.program = u32(std::stoul(program, nullptr, 16));
        s.indirect = kind == "indirect";
        while (l >> t && t != "|") s.bytes.push_back(t == "whole" ? ~u64{0} : std::stoull(t));
        std::vector<u32> v;
        while (l >> t && t != "|") v.push_back(u32(std::stoul(t)));
        for (std::size_t i = 0; i + 4 <= v.size(); i += 4) s.images.push_back(Image{v[i], v[i + 1], v[i + 3], v[i + 2]});
        l >> s.samplers >> s.wb >> s.wi;
        shapes.push_back(std::move(s));
    }
    if (shapes.empty()) return std::puts("FAIL no shapes"), 1;
    // Independent synthetic inputs, separate from the archived layout-only checks below.
    // Set the adjacent live count to a contradictory value to catch the wrong offset.
    std::set<u32> batchPrograms;
    for (const Shape& s : shapes) {
        const auto* p = Find(s.program);
        if (!p || p->basis != Basis::Batch || !batchPrograms.insert(s.program).second) continue;
        struct Example { u32 count, first, groups; };
        for (auto [count, first, groups] : std::array<Example, 7>{{
            {0,0,0}, {1,20479,1}, {64,0,1}, {65,0,2}, {129,20351,3}, {129,20352,0}, {1,~0u,0}
        }}) {
            std::array<std::uint8_t,496> cb{};
            cb[420]=255;
            std::memcpy(cb.data()+416, &count, sizeof count);
            std::memcpy(cb.data()+424, &first, sizeof first);
            const auto w=compute_extra::Plan(s.program,s.bytes,s.images,ParticleBatch::Read(cb));
            if (groups ? (!w || w->groups != std::array<u32,3>{groups,1,1}) : bool(w))
                Fail(Hex(s.program) + " synthetic batch count or pool boundary");
        }
    }
    if (std::getenv("M4_PIN_EXTRA") && batchPrograms.size()!=2) Fail("missing particle batch fixtures");
    std::set<std::string> launches;
    for (const Shape& s : shapes) launches.insert(s.launch);
    // 1. what work.h plans at this commit
    std::set<u32> listed, nowRuled;
    for (const Program& p : Programs) listed.insert(p.hash);
    u64 workRefused = 0;
    for (const Shape& s : shapes) {
        const auto w = frame_passes::Plan(s.program, s.bytes, s.images, ParticleBatch{u32(s.groups[0] * 64), 0});
        if (listed.count(s.program)) {
            if (w) Fail("work.h plans " + Hex(s.program) + ", one of the 42");
            workRefused += s.count;
        } else if (!s.indirect) {
            if (!w || *w != Recorded(s)) Fail("work.h does not plan " + Hex(s.program) + " as recorded (" + s.launch + ")");
            nowRuled.insert(s.program);
        }
    }
    // 2. the rules here against every shape
    struct Tally { u64 agree{}, refused{}, differ{}; std::set<std::string> launches; };
    std::map<u32, Tally> tally;
    for (const Shape& s : shapes) {
        const Program* p = Find(s.program);
        if (!p) continue;
        Tally& t = tally[s.program];
        t.launches.insert(s.launch);
        const auto w = compute_extra::Plan(s.program, s.bytes, s.images, ParticleBatch{u32(s.groups[0] * 64), 0});
        const bool refusedHere = p->basis == Basis::Constants || p->basis == Basis::Indirect;
        if (!w) {
            t.refused += s.count;
            if (!refusedHere && !(s.program == 0x270e7baa && s.bytes.size() > 2 && s.bytes[2] == 176))
                Fail(Hex(s.program) + " refused a recorded shape in " + s.launch);
            continue;
        }
        if (refusedHere) Fail(Hex(s.program) + " is listed as refused and was planned");
        if (*w == Recorded(s)) t.agree += s.count;
        else t.differ += s.count, Fail(Hex(s.program) + " planned other than recorded in " + s.launch);
    }
    // 3. negative controls
    u64 controls = 0, caught = 0, free = 0, checkedBindings = 0, gridBindings = 0;
    // (images whose size the plan does not depend on: the ambient lighting's room volumes, one group whatever their size)
    const auto sizeFree = [](u32 program, std::size_t i) { return SizeFree(program, unsigned(i)) && !(program == 0x270e7baa && (i == 4 || i == 1)) &&
                                                                    !(program == 0x775d0654 && i == 10); };
    std::map<u32, std::set<u32>> twins;
    const auto control = [&](const Shape& s, std::vector<u64> bytes, std::vector<Image> images, const std::string& what) {
        ++controls;
        const auto w = compute_extra::Plan(s.program, bytes, images, ParticleBatch{u32(s.groups[0] * 64), 0});
        if (!w || *w != Recorded(s)) ++caught;
        else Fail(Hex(s.program) + ": " + what + " still gives the recorded plan");
    };
    std::set<std::pair<u32, std::string>> seen;
    for (const Shape& s : shapes) {
        const Program* p = Find(s.program);
        if (!p || p->basis == Basis::Constants || p->basis == Basis::Indirect || s.indirect) continue;
        std::ostringstream key;
        for (u64 b : s.bytes) key << b << ' ';
        for (const Image& i : s.images) key << i.width << 'x' << i.height << 'x' << i.depth << ':' << i.format << ' ';
        if (!seen.insert({s.program, key.str()}).second) continue;
        // Each binding is either checked (every other size refused) or the one the grid follows (some other size gives another
        // grid); a binding no size change reaches is a hole in the rule.
        for (std::size_t i = 0; i < s.bytes.size(); ++i) {
            bool allRefused = true, moves = false;
            for (u64 f : {0ull, 2ull, 3ull, 8ull, 64ull, 128ull, 1024ull}) {
                auto b = s.bytes;
                b[i] = b[i] == ~u64{0} ? 4096 * (f + 1) : f == 0 ? b[i] + 16 : b[i] * f;
                const auto w = compute_extra::Plan(s.program, b, s.images, ParticleBatch{u32(s.groups[0] * 64), 0});
                ++controls;
                if (!w) { ++caught; continue; }
                allRefused = false;
                if (*w != Recorded(s)) ++caught, moves = true;
            }
            if (allRefused) ++checkedBindings;
            else if (moves) ++gridBindings;
            else Fail(Hex(s.program) + ": binding " + std::to_string(i) + " reaches nothing (no size refused, the grid never moves)");
        }
        for (std::size_t i = 0; i < s.images.size(); ++i) {
            auto im = s.images;
            im[i].format += 1;
            control(s, s.bytes, im, "image " + std::to_string(i) + " in another format");
            im = s.images;
            im[i].width *= 2;
            if (sizeFree(s.program, i)) {
                ++free;
                continue;
            }
            control(s, s.bytes, im, "image " + std::to_string(i) + " twice as wide");
        }
        auto more = s.bytes;
        more.push_back(64);
        control(s, more, s.images, "one binding more");
        if (!s.bytes.empty()) control(s, {s.bytes.begin(), s.bytes.end() - 1}, s.images, "one binding less");
        // every other program's shape under this program
        for (const Shape& o : shapes) {
            if (o.program == s.program || o.indirect) continue;
            if (compute_extra::Plan(s.program, o.bytes, o.images, ParticleBatch{u32(o.groups[0] * 64), 0})) twins[s.program].insert(o.program);
        }
    }
    // report
    u64 agree = 0, refused = 0, planned = 0, layoutOnly = 0, differing = 0;
    std::map<Family, std::pair<u64, u64>> byFamily;
    for (const Program& p : Programs) {
        const Tally& t = tally[p.hash];
        if (p.basis == Basis::Batch) layoutOnly += t.agree;
        differing += t.differ;
        agree += t.agree, refused += t.refused;
        planned += t.agree > 0;
        byFamily[p.family].first += t.agree, byFamily[p.family].second += t.agree + t.refused + t.differ;
        std::printf("%s %-44s %-22s %-9s agree %7llu refused %7llu differ %llu (%zu launches)\n", Hex(p.hash).c_str(), p.name, FamilyNames[u32(p.family)],
                    p.basis == Basis::Sizes ? "sizes" : p.basis == Basis::Fixed ? "fixed" : p.basis == Basis::Batch ? "batch" : p.basis == Basis::Constants ? "constants" : "indirect",
                    (unsigned long long)t.agree, (unsigned long long)t.refused, (unsigned long long)t.differ, t.launches.size());
    }
    for (const auto& [f, n] : byFamily) std::printf("family %-22s planned %llu of %llu dispatches\n", FamilyNames[u32(f)], (unsigned long long)n.first, (unsigned long long)n.second);
    for (const auto& [p, others] : twins) {
        std::printf("the rule of %s also plans the shapes of:", Hex(p).c_str());
        for (u32 o : others) std::printf(" %s", Hex(o).c_str());
        std::printf("\n");
    }
    if (std::getenv("M4_PIN_EXTRA") && (shapes.size()!=768 || launches.size()!=5 || planned!=30 ||
        workRefused!=768779 || agree!=437793 || layoutOnly!=19988 || refused!=330986)) Fail("incomplete five-launch census");
    std::printf("%s compute_extra rules: %zu shapes of %zu launches; work.h refuses the 42 (%llu detailed dispatches) and plans %zu programs older launches "
                "counted without a rule; %llu of 42 programs with rules, %llu dispatch shapes agree, %llu particle layouts only, %llu refused, %llu differ; bindings: %llu checked exactly, %llu drive the grid; other negative controls %llu of %llu refused or replanned (%llu size changes not controlled: images the grid does not depend on)\n",
                failed ? "FAIL" : "PASS", shapes.size(), launches.size(), (unsigned long long)workRefused, nowRuled.size(),
                (unsigned long long)planned, (unsigned long long)(agree-layoutOnly), (unsigned long long)layoutOnly, (unsigned long long)refused, (unsigned long long)differing, (unsigned long long)checkedBindings, (unsigned long long)gridBindings, (unsigned long long)caught, (unsigned long long)controls, (unsigned long long)free);
    return failed ? 1 : 0;
}
