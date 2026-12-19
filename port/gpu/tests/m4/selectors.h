// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "frame_passes/finish.h"
#include "frame_passes/post.h"
#include <cstdlib>
#include <iostream>
#include <dlfcn.h>
#include <stdexcept>

namespace m4_test {
// The native library exposes the selectors on the Linux development build.
// Resolve them on that handle only. The test binary exports only guest stubs.
inline auto selectWork=&frame_passes::Plan;
inline auto selectFinish=&frame_passes::PlanFinish;
inline auto selectPost=&frame_passes::PlanPost;
inline void LoadSelectors() {
    const char* path=std::getenv("M4_LIBRARY");
    if(!path || !*path) return;
    auto* lib=dlopen(path,RTLD_LAZY|RTLD_LOCAL);
    if(!lib)throw std::runtime_error(dlerror());
    selectWork=reinterpret_cast<decltype(selectWork)>(dlsym(lib,
        "_ZN12frame_passes4PlanEmSt4spanIKmLm18446744073709551615EES0_IKNS_5ImageELm18446744073709551615EENS_13ParticleBatchE"));
    selectFinish=reinterpret_cast<decltype(selectFinish)>(dlsym(lib,
        "_ZN12frame_passes10PlanFinishEjRKNS_12FinishInputsE"));
    selectPost=reinterpret_cast<decltype(selectPost)>(dlsym(lib,
        "_ZN12frame_passes8PlanPostEmSt4spanIKmLm18446744073709551615EES0_IKNS_8PostViewELm18446744073709551615EE"));
    if(!selectPost || selectPost==&frame_passes::PlanPost)
        throw std::runtime_error("M4 post selector missing or interposed");
    if(!selectWork || !selectFinish || selectWork==&frame_passes::Plan ||
       selectFinish==&frame_passes::PlanFinish)
        throw std::runtime_error("M4 library selectors missing or interposed");
    std::cout<<"Loaded M4 selectors from "<<path<<"\n";
}
} // namespace m4_test
