// SPDX-License-Identifier: GPL-2.0-or-later
#include "render_core/first_batch.h"
#include <cassert>
#include <initializer_list>
#include <cstdio>

int main() {
    unsigned cases=0;
    for (unsigned limit:{0u,1u,16u,32u,64u,96u})
        for (bool fresh:{false,true})
            for (unsigned stop=1;stop<=132;++stop)
                for (unsigned normal=1;normal<=133;++normal) {
                    render::FirstBatch arm(limit,fresh);
                    unsigned observed=0,expected=0;
                    for (unsigned j=1;j<=stop;++j) {
                        const bool query=j>=15 && j<=39;
                        if (!expected && fresh && limit && j>=limit && j<normal && !query && j<stop)
                            expected=j;
                        if (arm.After(j!=normal,j,query,j!=stop)) {
                            assert(!observed);
                            observed=j;
                        }
                    }
                    assert(observed==expected);
                    ++cases;
                }
    std::printf("%u first-batch cases passed\n",cases);
}
