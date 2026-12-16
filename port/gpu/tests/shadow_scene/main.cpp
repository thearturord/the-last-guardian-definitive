// SPDX-License-Identifier: GPL-2.0-or-later
// The shadow scene's offline tests. Links only port/gpu/native/shadow_scene/*.cpp: no game, guest memory, Vulkan or legacy render frontend.
#include <cstdio>
#include "fixture.h"

namespace shadow::test {
void RunS1();
void RunS2();
void RunS3();
void RunS4();
void RunS5();
void RunS6();
void RunS7();
void RunS8();
void RunS9();
} // namespace shadow::test

int main() {
    using namespace shadow::test;
    RunS1();
#ifdef SHADOW_S2
    RunS2();
#endif
#ifdef SHADOW_S3
    RunS3();
    RunS4();
    RunS5();
    RunS6();
    RunS7();
    RunS8();
    RunS9();
#endif
    std::printf("%s shadow scene: %d checks, %d failed\n", g_failed == 0 ? "PASS" : "FAIL", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
