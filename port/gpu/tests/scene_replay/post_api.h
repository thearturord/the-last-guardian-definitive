// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "post_live/api.h"
#include <fstream>
#ifdef TLG_POST_LIBRARY
#include <dlfcn.h>

inline void* PostLibrary() {
    const auto path = std::getenv("TLG_TEST_POST_LIBRARY");
    if (!path || !*path) {
        std::fputs("FAIL missing TLG_TEST_POST_LIBRARY\n", stderr);
        std::exit(2);
    }
    static void* lib = dlopen(path, RTLD_LAZY | RTLD_GLOBAL);
    if (!lib) {
        std::fprintf(stderr, "FAIL loading %s: %s\n", path, dlerror());
        std::exit(2);
    }
    return lib;
}

template<class Table>
inline const Table& LoadPostTable(const char* symbol) {
    auto get = reinterpret_cast<const Table* (*)()>(dlsym(PostLibrary(), symbol));
    const auto* table = get ? get() : nullptr;
    if (!table) {
        std::fprintf(stderr, "FAIL missing library table %s\n", symbol);
        std::exit(2);
    }
    return *table;
}
#endif

inline const Core::PostOwn::Stages& LoadPostStages() {
#ifdef TLG_POST_LIBRARY
    return LoadPostTable<Core::PostOwn::Stages>("TlgPostStages");
#else
    static const Core::PostOwn::Stages stages;
    return stages;
#endif
}
