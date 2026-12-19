// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "work.h"

namespace frame_passes {
// A batch is published as one block. The encoder must bind this exact
// version even if the producer has already advanced to the next batch.
struct ParticleCommand {
    Work work;
    std::array<std::uint8_t,496> constants;
};
inline std::optional<ParticleCommand> Particles(u64 shader, std::span<const u64> sizes,
        std::span<const std::uint8_t> published, u32 writes) {
    if(!IsParticle(shader) || published.size()!=496)return {};
    ParticleCommand command;
    std::memcpy(command.constants.data(),published.data(),command.constants.size());
    const auto plan=Plan(shader,sizes,{},ParticleBatch::Read(command.constants));
    if(!plan || plan->writeBuffers!=writes)return {};
    command.work=*plan;
    return command;
}

// Keep the first sample of every program. In the next four recorded
// frames allow just one more pool copy per frame, for a larger dispatch.
inline constexpr std::array<u64,4> ParticlePrograms{0x1171c360,0xa4f2ed2d,0x82c47ba4,0x7a83ef95};
constexpr bool ExtraParticleSample(u64 frame,u64 program,u32 groups,bool already) {
    return !already && groups>1 && frame && frame<=ParticlePrograms.size() &&
           program==ParticlePrograms[frame-1];
}
} // namespace frame_passes
