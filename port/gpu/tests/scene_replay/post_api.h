// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "post_live/api.h"
#include <fstream>
#ifdef TLG_POST_LIBRARY
#include <dlfcn.h>
#endif

inline const Core::PostOwn::Stages& LoadPostStages() {
#ifdef TLG_POST_LIBRARY
    const auto path = std::getenv("TLG_TEST_POST_LIBRARY");
    void* lib = path ? dlopen(path, RTLD_LAZY | RTLD_GLOBAL) : nullptr;
    auto get = lib ? reinterpret_cast<decltype(&Core::PostOwn::TlgPostStages)>(dlsym(lib, "TlgPostStages")) : nullptr;
    if (!get) {
        std::fprintf(stderr, "FAIL missing library post table %s\n", dlerror());
        std::exit(2);
    }
    return *get();
#else
    static const Core::PostOwn::Stages stages;
    return stages;
#endif
}
