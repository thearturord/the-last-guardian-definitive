// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
namespace frame_passes {
// Preparation may precede the first draw. Any work between draws that
// changes a resource or the queue makes one replacement unsafe.
struct DepthStage {
    bool draws{};
    constexpr const char* Add(bool sideEffect,bool upload,bool draw,bool graphics,
                              bool transitions,bool sameTarget) {
        if(sideEffect)return "side effect";
        if(upload)return draws?"interleaved upload":nullptr;
        if(!draw)return "other command";
        if(!graphics)return "other queue";
        if(draws && transitions)return "interleaved transition";
        if(!sameTarget)return "different or unresolved attachment";
        draws=true;
        return nullptr;
    }
};
}
