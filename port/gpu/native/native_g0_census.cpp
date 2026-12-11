// SPDX-License-Identifier: GPL-2.0-or-later
// G0 pass census (see native_g0_census.h). Test only, off unless TLG_G0_CENSUS=1.

#include "native/native_g0_census.h"

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <nlohmann/json.hpp>

#include "native/native_debug_server.h"
#include "native/native_draw.h"
#include "native/native_vkb.h"
#include "native/native_vkb_stream.h"

namespace Core::G0Census {
namespace {

template <class T>
T R(u64 address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}
u64 Global(u64 ghidra) {
    return Core::NativeDraw::ImageBase() + (ghidra - 0x1000000);
}
constexpr u64 RenderDevice = 0x0689eed8;
constexpr u64 CtxRenderTargetCount = 0x4484, CtxDepthStencilView = 0x44d0;
constexpr const char* ClassNames[Classes + 1] = {"shadow", "depth", "gbuffer", "other", "untagged"};
u32 Index(u8 cls) {
    return cls < Classes ? cls : Classes;
}

thread_local u8 t_current = Untagged;
std::array<std::atomic<u64>, Classes + 1> capture_ns{}, capture_n{}, resolve_ns{}, resolve_n{}, record_ns{}, record_n{};

u64 Mix(u64 h, u64 v) {
    return (h ^ v) * 0x100000001b3ull;
}

// one pass of one frame
struct PassTally {
    u8 cls = Untagged;
    std::unordered_set<u64> buckets, buckets_ib;
    u64 last_bucket = 0, last_bucket_ib = 0, last_pipeline = 0, last_fixed = 0, last_ib = 0;
    u64 runs = 0, runs_ib = 0, pipeline_binds = 0, state_sends = 0, index_binds = 0;
    u64 draws = 0, batched = 0, plain = 0, indirect = 0, misaligned = 0;
    std::unordered_map<u64, std::unordered_set<u64>> ibs_of_bucket;
};
struct Totals {
    u64 passes = 0, draws = 0, batched = 0, plain = 0, indirect = 0, misaligned = 0;
    u64 buckets = 0, buckets_ib = 0, runs = 0, runs_ib = 0, pipeline_binds = 0, state_sends = 0, index_binds = 0;
    u64 bucket_count = 0, bucket_ib_sum = 0; // index buffers per bucket
    u64 plain_buckets = 0;                   // buckets of plain draws (they need bindless first)
};
std::mutex mutex;
u64 frame = 0, frames = 0;
std::unordered_map<u64, PassTally> open; // pass key -> tally of the current frame
std::array<Totals, Classes + 1> totals{};

void CloseFrameLocked() {
    for (auto& [key, t] : open) {
        Totals& s = totals[Index(t.cls)];
        ++s.passes;
        s.draws += t.draws, s.batched += t.batched, s.plain += t.plain, s.indirect += t.indirect, s.misaligned += t.misaligned;
        s.buckets += t.buckets.size(), s.buckets_ib += t.buckets_ib.size(), s.runs += t.runs, s.runs_ib += t.runs_ib;
        s.pipeline_binds += t.pipeline_binds, s.state_sends += t.state_sends, s.index_binds += t.index_binds;
        for (const auto& [b, ibs] : t.ibs_of_bucket) {
            ++s.bucket_count;
            s.bucket_ib_sum += ibs.size();
        }
    }
    open.clear();
    ++frames;
}

nlohmann::json Endpoint(const Core::DebugServer::Params& p) {
    std::scoped_lock lock{mutex};
    if (p.contains("reset")) {
        open.clear();
        totals = {};
        frames = 0;
        for (u32 i = 0; i <= Classes; ++i) {
            capture_ns[i] = capture_n[i] = resolve_ns[i] = resolve_n[i] = record_ns[i] = record_n[i] = 0;
        }
        return {{"reset", true}};
    }
    nlohmann::json j;
    j["frames"] = frames;
    const double f = frames ? static_cast<double>(frames) : 1.0;
    for (u32 i = 0; i <= Classes; ++i) {
        const Totals& s = totals[i];
        j["classes"][ClassNames[i]] = {
            {"per_frame",
             {{"passes", s.passes / f}, {"draws", s.draws / f}, {"batched", s.batched / f}, {"plain_own_descriptors", s.plain / f}, {"indirect_args", s.indirect / f},
              {"index_offset_misaligned", s.misaligned / f},
              {"indirect_draws_if_reordered_by_state", s.buckets / f}, {"indirect_draws_if_reordered_by_state_and_index_buffer", s.buckets_ib / f},
              {"indirect_draws_in_draw_order_by_state", s.runs / f}, {"indirect_draws_in_draw_order_by_state_and_index_buffer", s.runs_ib / f},
              {"today_pipeline_binds", s.pipeline_binds / f}, {"today_dynamic_state_sends", s.state_sends / f}, {"today_index_binds", s.index_binds / f}}},
            {"index_buffers_per_state_bucket", s.bucket_count ? static_cast<double>(s.bucket_ib_sum) / static_cast<double>(s.bucket_count) : 0.0},
            {"cpu_ms_per_frame",
             {{"capture", static_cast<double>(capture_ns[i].load()) / 1e6 / f}, {"resolver", static_cast<double>(resolve_ns[i].load()) / 1e6 / f},
              {"recording", static_cast<double>(record_ns[i].load()) / 1e6 / f}}},
            {"jobs_per_frame", {{"captured_draws", capture_n[i].load() / f}, {"resolved", resolve_n[i].load() / f}, {"recorded", record_n[i].load() / f}}}};
    }
    return j;
}
void RegisterEndpoint() {
    static std::once_flag once;
    std::call_once(once, [] { Core::DebugServer::Register("/g0_census", "G0 (TLG_G0_CENSUS=1): draws, groupable indirect draws and CPU time per pass class; ?reset=1", Endpoint); });
}

} // namespace

bool On() {
    static const bool on = [] { const char* e = std::getenv("TLG_G0_CENSUS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
u8 ClassOfCtx(u64 ctx) {
    const u64 dsv = R<u64>(ctx + CtxDepthStencilView);
    if (dsv != 0 && Core::NativeDraw::ImageBase() != 0) {
        const u64 rd = R<u64>(Global(RenderDevice));
        if (rd != 0) {
            for (u32 i = 0; i < 14; ++i) { // the spot atlas targets (+ 0x4168 ..) and the cascades' (+ 0x41b8 ..)
                if (R<u64>(rd + 0x4168 + 8ull * i) == dsv) {
                    return Shadow;
                }
            }
        }
    }
    const u32 colors = R<u32>(ctx + CtxRenderTargetCount);
    if (colors == 0) {
        return dsv != 0 ? Depth : Other;
    }
    return colors >= 3 ? GBuffer : Other;
}
u8 ClassOfPass(const Core::Vkb::Stream::Pass& pass) {
    if (pass.color_count == 0 && pass.depth) {
        return pass.extent.width == pass.extent.height ? Shadow : Depth;
    }
    return pass.color_count >= 3 ? GBuffer : Other;
}
u64 PassKey(const Core::Vkb::Stream::Pass& pass) {
    u64 h = 0xcbf29ce484222325ull;
    for (u32 i = 0; i < pass.color_count && i < 8; ++i) {
        h = Mix(h, reinterpret_cast<u64>(static_cast<VkImageView>(pass.colors[i])));
    }
    h = Mix(h, reinterpret_cast<u64>(static_cast<VkImageView>(pass.depth)));
    return Mix(Mix(h, pass.extent.width), pass.extent.height);
}
void SetCurrent(u8 cls) {
    t_current = cls;
}
u8 Current() {
    return t_current;
}
void NoteCapture(u8 cls, u64 ns) {
    RegisterEndpoint();
    capture_ns[Index(cls)].fetch_add(ns, std::memory_order_relaxed);
    capture_n[Index(cls)].fetch_add(1, std::memory_order_relaxed);
}
void NoteResolve(u8 cls, u64 ns) {
    resolve_ns[Index(cls)].fetch_add(ns, std::memory_order_relaxed);
    resolve_n[Index(cls)].fetch_add(1, std::memory_order_relaxed);
}
void NoteRecord(u8 cls, u64 ns) {
    record_ns[Index(cls)].fetch_add(ns, std::memory_order_relaxed);
    record_n[Index(cls)].fetch_add(1, std::memory_order_relaxed);
}
void NoteDraw(u8 cls, u64 pass_key, u64 bucket, u64 pipeline, u64 fixed, u64 index_buffer, u32 index_type, u64 index_offset, bool indirect, bool batched) {
    std::scoped_lock lock{mutex};
    const u64 now = Core::Vkb::Flips();
    if (now != frame) {
        if (frame != 0) {
            CloseFrameLocked();
        }
        frame = now;
    }
    PassTally& t = open[pass_key];
    t.cls = cls;
    const u64 bucket_ib = Mix(Mix(bucket, index_buffer), index_type);
    ++t.draws;
    ++(batched ? t.batched : t.plain);
    t.indirect += indirect ? 1 : 0;
    const u64 elem = index_type == 1 ? 4 : 2; // VK_INDEX_TYPE_UINT32 = 1
    t.misaligned += (index_offset % elem) != 0 ? 1 : 0;
    t.buckets.insert(bucket);
    t.buckets_ib.insert(bucket_ib);
    t.ibs_of_bucket[bucket].insert(index_buffer);
    t.runs += (t.draws == 1 || bucket != t.last_bucket) ? 1 : 0;
    t.runs_ib += (t.draws == 1 || bucket_ib != t.last_bucket_ib) ? 1 : 0;
    t.pipeline_binds += (t.draws == 1 || pipeline != t.last_pipeline) ? 1 : 0;
    t.state_sends += (t.draws == 1 || fixed != t.last_fixed) ? 1 : 0;
    t.index_binds += (t.draws == 1 || index_buffer != t.last_ib) ? 1 : 0;
    t.last_bucket = bucket, t.last_bucket_ib = bucket_ib, t.last_pipeline = pipeline, t.last_fixed = fixed, t.last_ib = index_buffer;
}

} // namespace Core::G0Census
