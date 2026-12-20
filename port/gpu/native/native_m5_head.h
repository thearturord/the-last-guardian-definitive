// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <string_view>
#include <nlohmann/json.hpp>
#include "common/types.h"
#include "native/native_m5_seal.h"

namespace Core::Vkb::Stream::Head {
// Off by default. Keep the two diagnostics independent: no timestamp
// collection is needed to exercise a short first submission.
inline u32 Weight() {
    static const u32 value=[] {
        if (Seal::Setting()!=Seal::Mode::Own) return 0u;
        const auto* env=std::getenv("TLG_M5_FIRST_BATCH");
        std::string_view s=env?env:"";
        return s=="16"?16u:s=="32"?32u:s=="64"?64u:s=="96"?96u:0u;
    }();
    return value;
}
inline bool Timing() {
    static const bool on=[] {
        const auto* v=std::getenv("TLG_M5_HEAD_TIMING");
        return Seal::Setting()==Seal::Mode::Own && v && std::string_view(v)=="1";
    }();
    return on;
}
inline std::atomic<u64> cuts{};
struct Point {
    u64 value{},frame{},decision{},begin{},end{},sent{},stage0{},stage1{},gpu0{},gpu1{};
};
// Only lock around a few integers per submission. Never request stream,
// stage, stamp or queue locks from here. No graphics resources retained.
inline std::mutex mutex;
inline std::array<Point,512> points{};
template<typename Fn> void Mark(u64 value,Fn set) {
    std::scoped_lock lock{mutex};
    auto& p=points[value%points.size()];
    if (p.value>value) return;
    if (p.value!=value) p=Point{.value=value};
    set(p);
}
inline nlohmann::json Report() {
    auto rows=nlohmann::json::array();
    if (Timing()) {
        std::array<Point,512> copy;
        {
            std::scoped_lock lock{mutex};
            copy=points;
        }
        for (auto& p:copy) {
            if (!p.frame || !p.gpu1 || !p.sent) continue;
            const auto& prev=copy[(p.value-1)%copy.size()];
            const auto& next=copy[(p.value+1)%copy.size()];
            if (prev.value+1!=p.value || next.value!=p.value+1 || !prev.gpu1 || !next.gpu0) continue;
            rows.push_back({{"frame",p.frame},{"value",p.value},{"previous",prev.gpu1},
                            {"decision",p.decision},{"begin",p.begin},{"end",p.end},{"sent",p.sent},
                            {"stage0",p.stage0},{"stage1",p.stage1},{"gpu0",p.gpu0},{"gpu1",p.gpu1},
                            {"next",next.stage0?next.stage0:next.gpu0}});
        }
    }
    return {{"weight",Weight()},{"cuts",cuts.load()},{"timing",Timing()},{"rows",std::move(rows)}};
}
}
