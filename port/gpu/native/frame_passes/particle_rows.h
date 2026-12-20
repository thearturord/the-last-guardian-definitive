// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdlib>

namespace frame_passes::transparency {
inline bool RowsEnabled() {
    static const bool enabled=[]{
        const char* e=std::getenv("TLG_M5_PARTICLE_ROWS");
        return e && e[0]=='1';
    }();
    return enabled;
}
// Learning from the ordinary context must never change the reference draw.
inline thread_local bool learn_rows=false;
struct LearnRows {
    bool previous;
    explicit LearnRows(bool particle): previous(learn_rows) {learn_rows=particle && RowsEnabled();}
    ~LearnRows() {learn_rows=previous;}
    LearnRows(const LearnRows&)=delete;
    LearnRows& operator=(const LearnRows&)=delete;
};
}
