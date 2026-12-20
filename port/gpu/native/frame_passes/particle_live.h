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
inline bool CompositeEnabled() {
    static const bool enabled=[]{
        const char* e=std::getenv("TLG_M4_S21_COMPOSE");
        return e && std::string_view(e)=="1";
    }();
    return enabled && Particles()!=ParticleMode::Off;
}
// Scope exists only during one TransparentListPass on this thread.
class ParticleScope {
    bool active{};
public:
    ParticleScope(bool eligible,u64 rd,u64 view,u64 set,u64 environment);
    ~ParticleScope();
    ParticleScope(const ParticleScope&)=delete;
    ParticleScope& operator=(const ParticleScope&)=delete;
};
bool CompositeTriangle(u64 rd,u64 ctx,u64 low,u64 smallDepth,u64 depth);
void CheckParticleRecovery();
void PublishParticles(u64 scene,u64 camera,u64 frame);
}
