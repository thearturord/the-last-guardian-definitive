// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdlib>
#include <string_view>
#include "common/types.h"

namespace Core::NativeZPassGen {
enum class ParticleMode { Off, Compare, Exercise, Own };
inline ParticleMode Particles() {
    static const auto mode=[]{
        const char* e=std::getenv("TLG_M4_S21");
        const std::string_view m=e?e:"";
        if(m=="check")return ParticleMode::Compare;
        if(m=="exercise")return ParticleMode::Exercise;
        if(m=="1")return ParticleMode::Own;
        return ParticleMode::Off;
    }();
    return mode;
}
void PublishParticles(u64 scene,u64 camera,u64 frame);
}
