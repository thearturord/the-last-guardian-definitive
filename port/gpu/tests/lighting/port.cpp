// SPDX-License-Identifier: GPL-2.0-or-later
#include "scene_replay/library.h"
#include "lighting_live/own.h"

// Keep this TU separate from the independent planner and image judge.
// Reserve and populate the memory here once, as in the other library cases.
dataset::Content& OpenLighting(const char* lib,const char* data,replay::Mapped*& memory,
                               std::shared_ptr<Core::LightingOwn::Encoder>& encoder) {
    setenv("TLG_VKB","1",1);
    static Library port;
    port.Open(lib,data);
    memory=&port.memory;
    Find<decltype(Core::LightingOwn::TlgLightingEncoder)>(port.lib,"TlgLightingEncoder")(encoder);
    if (!encoder) Library::End("missing lighting encoder");
    return port.content;
}
