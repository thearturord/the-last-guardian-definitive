// SPDX-License-Identifier: GPL-2.0-or-later
#include "../../native/render_core/submission.h"
#include <cassert>
#include <cstdio>
#include <random>
#include <vector>

using P = render::SubmissionPlan;
using K = P::Kind;
using R = P::Result;
struct Node { unsigned q; K kind; unsigned label; bool published; };
// Independent oracle. For each job ask every earlier prerequisite if it
// finished. No held-set or prefix implementation shared with the planner.
static void Check(const std::vector<Node>& jobs) {
    P plan;
    std::vector<bool> sent;
    for (const auto& j : jobs) {
        bool ready=j.published;
        for (size_t i=0; i<sent.size(); ++i) {
            const auto& a=jobs[i];
            if (a.q==j.q || (j.kind==K::Wait && a.kind==K::Signal && a.label==j.label))
                ready=ready && sent[i];
        }
        R r=plan.Add(j.q,j.kind,j.label,j.published);
        assert(r!=R::Invalid && ready==(r==R::Send || r==R::Consume));
        assert((r==R::Send)==(ready && j.kind==K::Work));
        sent.push_back(ready);
    }
}
int main() {
    Check({{0,K::Signal,1,false},{1,K::Signal,1,true},{2,K::Wait,1,true},
           {2,K::Signal,2,true},{3,K::Wait,2,true},{3,K::Work,0,true},
           {4,K::Wait,3,true},{4,K::Work,0,true},{4,K::Signal,3,false}});
    P plan;
    assert(plan.Add(65,K::Work,0,true)==R::Invalid);
    assert(plan.Add(3,K::Wait,0,true)==R::Invalid);
    assert(plan.Add(3,K::Signal,7,false)==R::Defer);
    assert(plan.Add(4,K::Wait,7,true)==R::Blocked);
    assert(P{}.Add(4,K::Wait,7,true)==R::Consume);
    for (int i=0; i<16; ++i) for(unsigned n=0;n<4;++n)
        assert(P::EndPacket(n,i&1,i&2,i&4,i&8)==(i==1 && (n==1 || n==2)));
    std::mt19937 rng(74);
    for (int t=0;t<20000;++t) {
        std::vector<Node> jobs;
        for (int j=0, size=rng()%80;j<size;++j)
            jobs.push_back({unsigned(rng()%8), K(rng()%3), unsigned(1+rng()%8), rng()%9!=0});
        Check(jobs);
        for(auto& j : jobs) if (rng()%2) j.published=true;
        Check(jobs);
    }
    puts("PASS 40000 ordered lists, repeated and transitive labels, invalid inputs and packet guards");
}
