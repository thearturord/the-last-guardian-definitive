// SPDX-License-Identifier: GPL-2.0-or-later
// The readers once more, through a TracedMemory: what they are told is what is kept (scene_replay/memory.h)
#include "scene_replay/memory.h"
#include "shadow_live/reader.h"

namespace Core::ShadowLive::traced {
namespace {
thread_local replay::TracedMemory* t_memory = nullptr;
void ReadTraced(u64 address, void* to, std::size_t bytes) {
    t_memory->Read(address, to, bytes);
}
} // namespace
Through::Through(replay::TracedMemory& memory) { t_memory = &memory; }
Through::~Through() { t_memory = nullptr; }
} // namespace Core::ShadowLive::traced
#define SHADOW_READER_TRACED
#include "shadow_live/reader.cpp" // NOLINT(bugprone-suspicious-include)
