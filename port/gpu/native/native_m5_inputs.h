// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdlib>
#include <string_view>
#include "native/native_coord_trace.h"
#include "native/native_vkb_stream.h"

namespace Core::Vkb::CoordTrace {
// TLG_M5_INPUTS=1, with TLG_COORD_DECLARE and a coordination capture.
// Observe the resolved external bindings before recording. Deliberately
// separate from Job::Publish: these are not promises about host writes,
// query state, private constants, transitions or submission authority.
struct Inputs final : Stream::UseSink {
    explicit Inputs(u32 job) : id(job) {}
    static bool Watching(u32 job) {
        if (!job || !Armed()) return false;
        static const bool enabled=[] {
            const char* v=std::getenv("TLG_M5_INPUTS");
            return v && std::string_view(v)=="1";
        }();
        return enabled;
    }
    void Add(const Stream::Use& u) override {
        Ev(PreparedUse,id,u.handle,u.begin | (u64{u.image}<<62) | (u64{u.write}<<63),
           u.end | (u64{u.write}<<63));
        ++count;
    }
    void Finish(u8 tag, bool known) const {
        Ev(Prepared,id,tag,count,known);
    }
    u32 id;
    u64 count{};
};
} // namespace Core::Vkb::CoordTrace
