// SPDX-License-Identifier: GPL-2.0-or-later
// C8 revision 3 · independent verification beyond the atlas slot (see native_c8_verify.h)
#include "native/native_c8_verify.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include "common/logging/log.h"
#include "native/native_capture.h"
#include "native/native_debug_server.h"
#include "native/native_render_frame.h"
#include "native/native_vkb_objects.h" // r3g6: the atlas reader census
#include "native/native_vkb.h"         // r3g10: CurrentQueue

namespace Core::C8::Verify {
namespace {
namespace O = Core::Vkb::Stream::Outcheck;

// ------------------------------------------------------------------------------------------------ configuration
struct Config {
    bool downstream{}, final_image{};
    bool readers{};     ///< r3g6: the atlas reader census on every S1 slot-0 frame (TLG_C8_VERIFY containing "readers"; on with downstream too)
    Consumer consumer{Consumer::LightMask}; ///< r3g6: the consumer the dual run is made at (TLG_C8_VERIFY_CONSUMER=light_mask|ao|decal|forward|fur)
    u32 every{8};       ///< frames per sample period (TLG_C8_VERIFY_EVERY)
    u32 wait_us{4000};  ///< the earlier per-call API only: the light mask's wait for the slot snapshot of its frame (TLG_C8_VERIFY_WAIT_US)
    float thr{2.0f / 255.0f}, max_abs{8.0f / 255.0f}, fraction{0.001f}; ///< TLG_C8_VERIFY_TOL=thr,max,fraction (normalized units)
    s32 shift{64};             ///< the Shift control in texels (TLG_C8_VERIFY_SHIFT)
    u64 min_footprint{64};     ///< mask texels the consumer must write for a check to count (TLG_C8_VERIFY_MIN_FOOTPRINT)
    std::string dir{"log/c8_verify"}; ///< heat maps, screenshots, manifest (TLG_C8_VERIFY_DIR)
};
const Config& Cfg() {
    static const Config c = [] {
        Config k;
        const char* e = std::getenv("TLG_C8_VERIFY");
        const std::string mode = e != nullptr ? e : "";
        k.downstream = mode.find("downstream") != std::string::npos || mode == "all";
        k.final_image = mode.find("final") != std::string::npos || mode == "all";
        k.readers = k.downstream || mode.find("readers") != std::string::npos;
        if (const char* v = std::getenv("TLG_C8_VERIFY_CONSUMER"); v != nullptr) {
            for (u32 i = 0; i < static_cast<u32>(Consumer::Count); ++i) {
                if (std::strcmp(v, ConsumerName(static_cast<Consumer>(i))) == 0) {
                    k.consumer = static_cast<Consumer>(i);
                }
            }
        }
        if (const char* v = std::getenv("TLG_C8_VERIFY_EVERY"); v != nullptr && std::atoi(v) >= 4) {
            k.every = static_cast<u32>(std::atoi(v));
        }
        if (const char* v = std::getenv("TLG_C8_VERIFY_WAIT_US"); v != nullptr) {
            k.wait_us = static_cast<u32>(std::clamp(std::atoi(v), 0, 50000));
        }
        if (const char* v = std::getenv("TLG_C8_VERIFY_TOL"); v != nullptr) {
            float a = k.thr, b = k.max_abs, f = k.fraction;
            if (std::sscanf(v, "%f,%f,%f", &a, &b, &f) == 3) {
                k.thr = a, k.max_abs = b, k.fraction = f;
            }
        }
        if (const char* v = std::getenv("TLG_C8_VERIFY_SHIFT"); v != nullptr && std::atoi(v) > 0) {
            k.shift = std::atoi(v);
        }
        if (const char* v = std::getenv("TLG_C8_VERIFY_MIN_FOOTPRINT"); v != nullptr) {
            k.min_footprint = static_cast<u64>(std::max(0, std::atoi(v)));
        }
        if (const char* v = std::getenv("TLG_C8_VERIFY_DIR"); v != nullptr && v[0] != 0) {
            k.dir = v;
        }
        return k;
    }();
    return c;
}
u64 Frame() {
    return Core::DebugServer::PresentCount();
}
/// The frame's role. Downstream: phase 0 of each period. Final image: phases 2 and 3 (a pair of consecutive frames).
enum class Role : u8 { None, Downstream, FinalFirst, FinalSecond };
std::atomic<bool> g_paused{false};
Role RoleOf(u64 frame) {
    if (g_paused.load(std::memory_order_relaxed)) {
        return Role::None;
    }
    const Config& c = Cfg();
    const u64 phase = frame % c.every;
    if (c.downstream && phase == 0) {
        return Role::Downstream;
    }
    if (c.final_image && (phase == 2 || phase == 3)) {
        return phase == 2 ? Role::FinalFirst : Role::FinalSecond;
    }
    return Role::None;
}
/// The downstream sample number d = frame / every picks the control: d % 4 == 3 RepeatNative; else d % 8 == 1 ClearOne, 2 ClearZero, 4 Shift, 5 RemoveCaster,
/// 6 WrongMatrix (light mask only; else none), 0 none
/// r3g10: 6 RepeatNative: R also runs over the native slot (an A/A run: R and N see the same inputs, so any difference is the dual run's own
/// nondeterminism: ordering, a racing kernel, an input that moved between the runs; must stay exact)
enum class Control : u8 { None, ClearOne, ClearZero, WrongMatrix, Shift, RemoveCaster, RepeatNative, Count };
constexpr const char* ControlNames[] = {"none", "clear_one", "clear_zero", "wrong_matrix", "shift", "remove_caster", "repeat_native"};
static_assert(std::size(ControlNames) == static_cast<size_t>(Control::Count));
Control ControlOf(u64 frame) {
    if ((frame / Cfg().every) % 4 == 3) {
        return Control::RepeatNative; // r3g11: every 4th sample, at a fixed phase (the A/A determinism check is always sampled)
    }
    switch ((frame / Cfg().every) % 8) {
    case 1: return Control::ClearOne;
    case 2: return Control::ClearZero;
    case 6: return Cfg().consumer == Consumer::LightMask ? Control::WrongMatrix : Control::None; // r3g10/11: only the light mask has the matrix control
    case 4: return Control::Shift;
    case 5: return Control::RemoveCaster;
    default: return Control::None;
    }
}

// ------------------------------------------------------------------------------------------------ state
enum class Fill : u8 { Pending, Taken, Skipped };
struct Entry {
    u64 frame{};          ///< present count when made
    u64 handle{};         ///< the legacy snapshot (0: skipped)
    u64 dsv_view_id{};
    u64 seq{};
    Control control{};
    bool consumed{};
    const char* skipped{};
    // preferred flow (KickDecide): a reservation the worker fills
    u64 token{};
    u64 fd{};             ///< RenderFrameData at the reservation (the light mask must be in the same rendered frame)
    std::shared_ptr<std::atomic<u8>> fill; ///< Fill (null: the earlier flow, where the snapshot was taken before the entry existed)
    u32 rx{}, ry{}, rw{}, rh{}; ///< r3g13: the slot's viewport in the atlas (rw 0: unknown: the whole image)
    bool attached{};      ///< main r3.1: L and the native end are filled by the slot outcheck's own copy jobs (AttachToCheck)
    bool pre_done{}, end_done{}; ///< main r3m1: the worker made the direct snapshot
    u64 pre{};            ///< main r3m1: the slot before the unit's draws (after the outcheck's Begin)
    u64 native_end{};     ///< main r3m1: the slot right after the native run (the worker fills it after the outcheck's N; 0: none)
};
struct Record {
    u64 tag{}, frame{}, seq{};
    u32 slot{};
    Control control{};
    std::string plane;
    bool exact{}, pass{}, mask{}, eligible{};
    u64 texels{}, differing{}, over{}, changed_vs_before{};
    float max_abs{}, mean_abs{};
    std::string heatmap;
    const char* not_eligible{}; ///< (P, r3p8) why this plane is not evidence (null: eligible)
    const char* probe{"none"};  ///< (P, r3p8) the clear control's one-texel self-check: none, ok, mismatch, pending, lost
    std::string diff; ///< r3g11: where R and N differ (box, per layer / slice, the S0 relation), for the investigation of uncontrolled differences
    std::string pre_vs_legacy, pre_vs_end;
    std::string end_vs_ao, legacy_vs_end; ///< main r3m1: native-end snapshot against the slot at consumer time / against the legacy snapshot
    std::string slot_diff; ///< r3g12: where the inputs differ: the legacy slot against the native slot (texels, box, caster in one only / both drew)
};
struct Sample {
    u64 frame{}, seq{};
    u32 slot{};
    Control control{};
    bool aborted{};
    const char* why{};
    u32 planes{}, planes_failed{};
    std::shared_ptr<std::atomic<u8>> fill; ///< the reservation's fill state (null: taken before)
    u64 legacy{};      ///< r3g10: the legacy snapshot's handle (its Put may have run before its Take in stream order)
    u64 slot_diff{};   ///< r3g12: the legacy slot against the native slot (O::SnapshotDiff; 0: none)
    u64 probe_for{}; ///< milestone 2: this sample is the same-frame slot-influence probe (ClearOne over the native slot) of sample `probe_for`
    u8 capture{}; ///< main r3.1: 0 unknown, 1 validated (L == R and end == N by hash), 2 not validated
    u64 pre_vs_legacy{}, pre_vs_end{};
    u64 end_vs_ao{}, legacy_vs_end{}; ///< main r3m1: diffs of the native-end snapshot (0: none)
    u32 rx{}, ry{}, rw{}, rh{}; ///< r3g13: the slot's rectangle the dual run changed (rw 0: the whole image)
    u64 probe{};       ///< (P, r3p8) the one-texel probe of the slot after the clear control (0: none)
    u32 probe_expect{}; ///< its expected bits (the clear value)
};
/// Per control, over the mask plane of each sample: checks, eligible (footprint), caught raw (any byte differs), caught over tolerance (fail), exact
/// main r3m1: the unit-level comparison (legacy snapshot against the native end) per control
struct UnitStats {
    u64 equal{}, differ{};
    u64 stream_changed{}, stream_changed_differ{}; ///< milestone 2: where the stream outcheck itself saw R != N (the control applied with an effect), and of those, captures differing
};
struct ControlStats {
    u64 checks{}, eligible{}, caught_raw{}, caught_tol{}, exact{}, footprint_sum{};
};
struct State {
    std::mutex m;
    std::condition_variable cv;
    // (P, r3p8) the clear control's self-check: did the clear reach the slot image (probe), and did the consumer's output then change
    u64 probe_ok{}, probe_mismatch{}, probe_pending{}, probe_lost{}, clear_reached_mask_exact{}, clear_reached_mask_changed{};
    std::deque<nlohmann::json> checks; ///< (P, r3p8) per check: its outcome, eligibility, footprint, control and the reason when not counted
    std::map<u32, Entry> slots; ///< by slot: the newest legacy snapshot or reservation
    std::map<u64, Sample> samples; ///< by tag, until its planes were compared (bounded)
    u64 next_tag{1}, next_token{1};
    std::map<std::string, u64> skipped;
    std::map<std::string, u64> slot_diffs;
    std::array<UnitStats, 16> unit_level{};
    /// milestone 2: per controlled sample (Shift / RemoveCaster) its consumer outcome and its same-frame influence probe
    struct Gate {
        Control control{};
        int caught{-1};  ///< -1 unknown, 0 within tolerance, 1 caught (over tolerance)
        int eligible{-1};
        int influence{-1}; ///< -1 unknown, 0 the probe (slot cleared to far) left the consumer within tolerance, 1 it did not
    };
    std::map<u64, Gate> gates;
    std::array<u32, 4> rc_box{}; ///< milestone 2: the last validated RemoveCaster capture difference box (x0, y0, x1, y1; x1 0: none)
    u64 rc_box_probes{}, rc_whole_probes{}; ///< r3g12: the legacy / native slot comparison of each check, by class
    std::array<u64, 8> histogram{}; ///< largest channel difference: 0, <=1/1024, <=1/255, <=2/255, <=4/255, <=16/255, <=64/255, more
    u64 planes{}, planes_exact{}, planes_pass{}, planes_fail{}, texels{}, differing{}, over{}, heatmaps{};
    float max_abs{};
    std::array<ControlStats, static_cast<size_t>(Control::Count)> by_control{};
    std::array<u64, 5> footprint_hist{}; ///< mask texels the consumer wrote: 0, <64, <1024, <16384, more
    std::deque<Record> last;
    u64 waits{}, wait_us_total{}, wait_us_max{};
    // final image
    std::deque<nlohmann::json> manifest;
    std::map<std::string, u64> final_counts;
};
State& S() {
    static State s;
    return s;
}
bool DepthFormat(vk::Format f) {
    return f == vk::Format::eD16Unorm || f == vk::Format::eD32Sfloat || f == vk::Format::eD32SfloatS8Uint || f == vk::Format::eD24UnormS8Uint ||
           f == vk::Format::eD16UnormS8Uint || f == vk::Format::eX8D24UnormPack32;
}

// ------------------------------------------------------------------------------------------------ decoding (normalized channel values)
float Half(u16 h) {
    const u32 sign = (h >> 15) & 1, exp = (h >> 10) & 0x1f, man = h & 0x3ff;
    float v = exp == 0 ? std::ldexp(static_cast<float>(man), -24) : exp == 31 ? (man != 0 ? NAN : INFINITY) : std::ldexp(static_cast<float>(man | 0x400), static_cast<int>(exp) - 25);
    return sign != 0 ? -v : v;
}
float Small(u32 bits, u32 man_bits) { // an unsigned float of 5 exponent bits (B10G11R11)
    const u32 exp = bits >> man_bits, man = bits & ((1u << man_bits) - 1);
    return exp == 0 ? std::ldexp(static_cast<float>(man), -14 - static_cast<int>(man_bits))
         : exp == 31 ? INFINITY : std::ldexp(static_cast<float>(man | (1u << man_bits)), static_cast<int>(exp) - 15 - static_cast<int>(man_bits));
}
/// The channels of one texel; false: the format is not decoded (compared exactly only)
bool Decode(vk::Format f, bool stencil, const u8* p, std::array<float, 4>& out, u32& n) {
    using F = vk::Format;
    if (stencil) {
        out[0] = p[0] / 255.0f, n = 1;
        return true;
    }
    switch (f) {
    case F::eR8Unorm: case F::eR8G8Unorm: case F::eR8G8B8A8Unorm: case F::eR8G8B8A8Srgb: case F::eB8G8R8A8Unorm: case F::eB8G8R8A8Srgb:
        n = f == F::eR8Unorm ? 1 : f == F::eR8G8Unorm ? 2 : 4;
        for (u32 i = 0; i < n; ++i) {
            out[i] = p[i] / 255.0f; // (sRGB codes compared as codes)
        }
        return true;
    case F::eR16Unorm: case F::eR16G16Unorm: case F::eD16Unorm:
        n = f == F::eR16G16Unorm ? 2 : 1;
        for (u32 i = 0; i < n; ++i) {
            u16 v;
            std::memcpy(&v, p + 2 * i, 2);
            out[i] = v / 65535.0f;
        }
        return true;
    case F::eR16Sfloat: case F::eR16G16Sfloat: case F::eR16G16B16A16Sfloat:
        n = f == F::eR16Sfloat ? 1 : f == F::eR16G16Sfloat ? 2 : 4;
        for (u32 i = 0; i < n; ++i) {
            u16 v;
            std::memcpy(&v, p + 2 * i, 2);
            out[i] = Half(v);
        }
        return true;
    case F::eR32Sfloat: case F::eR32G32Sfloat: case F::eR32G32B32A32Sfloat: case F::eD32Sfloat: case F::eD32SfloatS8Uint:
        n = f == F::eR32G32Sfloat ? 2 : f == F::eR32G32B32A32Sfloat ? 4 : 1;
        std::memcpy(out.data(), p, 4 * n);
        return true;
    case F::eA2B10G10R10UnormPack32: case F::eA2R10G10B10UnormPack32: {
        u32 v;
        std::memcpy(&v, p, 4);
        out = {(v & 0x3ff) / 1023.0f, ((v >> 10) & 0x3ff) / 1023.0f, ((v >> 20) & 0x3ff) / 1023.0f, (v >> 30) / 3.0f}, n = 4;
        return true;
    }
    case F::eB10G11R11UfloatPack32: {
        u32 v;
        std::memcpy(&v, p, 4);
        out = {Small(v & 0x7ff, 6), Small((v >> 11) & 0x7ff, 6), Small(v >> 22, 5), 0.0f}, n = 3;
        return true;
    }
    default:
        return false;
    }
}
u32 Bucket(float d) {
    return d == 0.0f ? 0 : d <= 1.0f / 1024 ? 1 : d <= 1.0f / 255 ? 2 : d <= 2.0f / 255 ? 3 : d <= 4.0f / 255 ? 4 : d <= 16.0f / 255 ? 5 : d <= 64.0f / 255 ? 6 : 7;
}

void WriteHeatmap(const std::string& path, const std::vector<u8>& pixels, u32 w, u32 h) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    std::ofstream f(path, std::ios::binary);
    f << "P5\n" << w << " " << h << "\n255\n";
    f.write(reinterpret_cast<const char*>(pixels.data()), static_cast<std::streamsize>(pixels.size()));
}

/// Outcheck's compare thread: one plane of a downstream check (R: the consumer over the legacy slot, N: over the native slot)
void Tolerant(const O::PlaneView& v) {
    const Config& cfg = Cfg();
    State& s = S();
    Record rec;
    rec.tag = v.meta->tag, rec.frame = v.meta->frame, rec.seq = v.meta->seq, rec.slot = static_cast<u32>(v.meta->view & 0xffff);
    const vk::Format f = static_cast<vk::Format>(v.format);
    rec.plane = vk::to_string(f) + (v.stencil ? ".stencil" : "");
    rec.mask = !v.stencil && !DepthFormat(f); // (the consumer's continuous output; the depth-stencil planes are the volume mark's)
    rec.exact = v.exact_equal;
    const u64 count = u64{v.width} * v.height * v.layers;
    rec.texels = count;
    std::array<u64, 8> hist{};
    double sum = 0;
    std::vector<u8> heat;
    const bool decodable = [&] {
        std::array<float, 4> t{};
        u32 n = 0;
        return Decode(f, v.stencil, v.ref, t, n);
    }();
    const float thr = v.stencil ? 0.0f : cfg.thr;
    if (!rec.exact) {
        heat.assign(u64{v.width} * v.height, 0);
    }
    // r3g11: where the differences are: their box, per layer (a 3D target: per slice), and against S0 (R kept S0 while N changed it, the other way round,
    // or both changed it differently)
    u32 bx0 = ~0u, by0 = ~0u, bx1 = 0, by1 = 0;
    std::map<u32, u64> by_layer;
    u64 r_is_s0 = 0, n_is_s0 = 0, both_moved = 0;
    const u64 plane_texels = std::max<u64>(u64{v.width} * v.height, 1);
    for (u64 i = 0; i < count; ++i) {
        const u8* r = v.ref + i * v.texel;
        const u8* n = v.native + i * v.texel;
        const bool r_moved = std::memcmp(r, v.before + i * v.texel, v.texel) != 0;
        rec.changed_vs_before += r_moved ? 1 : 0;
        if (std::memcmp(r, n, v.texel) == 0) {
            ++hist[0];
            continue;
        }
        ++rec.differing;
        {
            const u32 layer = static_cast<u32>(i / plane_texels), x = static_cast<u32>(i % v.width), y = static_cast<u32>((i / v.width) % v.height);
            bx0 = std::min(bx0, x), by0 = std::min(by0, y), bx1 = std::max(bx1, x), by1 = std::max(by1, y);
            ++by_layer[layer];
            const bool n_moved = std::memcmp(n, v.before + i * v.texel, v.texel) != 0;
            r_is_s0 += !r_moved ? 1 : 0, n_is_s0 += !n_moved ? 1 : 0, both_moved += r_moved && n_moved ? 1 : 0;
        }
        float d = 1.0f; // (undecoded formats: any byte difference counts as a full difference)
        if (decodable) {
            std::array<float, 4> a{}, b{};
            u32 na = 0, nb = 0;
            Decode(f, v.stencil, r, a, na);
            Decode(f, v.stencil, n, b, nb);
            d = 0.0f;
            for (u32 c = 0; c < na; ++c) {
                const float x = std::fabs(a[c] - b[c]);
                d = std::max(d, std::isnan(x) ? 1.0f : x);
            }
        }
        ++hist[Bucket(d)];
        sum += d;
        rec.max_abs = std::max(rec.max_abs, d);
        rec.over += d > thr ? 1 : 0;
        if (!heat.empty() && i < heat.size()) {
            heat[i] = static_cast<u8>(std::min(255.0f, d / std::max(thr * 4.0f, 1e-6f) * 255.0f));
        }
    }
    rec.mean_abs = count != 0 ? static_cast<float>(sum / static_cast<double>(count)) : 0.0f;
    if (rec.differing != 0) {
        std::string layers;
        u32 shown = 0;
        for (const auto& [layer, n] : by_layer) {
            if (shown++ < 16) {
                layers += fmt::format("{}{}:{}", layers.empty() ? "" : ",", layer, n);
            }
        }
        rec.diff = fmt::format("{} differing, box ({},{})..({},{}) of {}x{}x{}, by layer [{}{}], R==S0 {} N==S0 {} both moved {}, max {:.4f}", rec.differing, bx0, by0,
                               bx1, by1, v.width, v.height, v.layers, layers, by_layer.size() > 16 ? ",..." : "", r_is_s0, n_is_s0, both_moved, rec.max_abs);
    }
    const float max_allowed = v.stencil ? 0.0f : cfg.max_abs;
    const double frac_allowed = v.stencil ? 0.0 : cfg.fraction;
    rec.pass = rec.exact || (decodable && rec.max_abs <= max_allowed && static_cast<double>(rec.over) <= frac_allowed * static_cast<double>(count));
    rec.eligible = rec.mask && rec.changed_vs_before >= cfg.min_footprint;
    rec.not_eligible = rec.eligible ? nullptr : !rec.mask ? "not_mask_plane (volume depth / stencil: raw only)" : rec.changed_vs_before == 0 ? "footprint_zero"
                                                                                                                                       : "footprint_below_min";
    std::scoped_lock lock{s.m};
    auto it = s.samples.find(rec.tag);
    if (it == s.samples.end()) {
        ++s.skipped["sample_unknown_at_compare"];
        return;
    }
    const auto log_check = [&](const char* outcome) {
        s.checks.push_back({{"tag", rec.tag}, {"frame", rec.frame}, {"seq", rec.seq}, {"plane", rec.plane}, {"mask_plane", rec.mask},
                            {"control", ControlNames[static_cast<size_t>(it->second.control)]}, {"outcome", outcome}, {"eligible", rec.eligible},
                            {"footprint", rec.changed_vs_before}, {"not_eligible", rec.not_eligible != nullptr ? rec.not_eligible : ""},
                            {"exact", rec.exact}, {"pass", rec.pass}, {"probe", rec.probe}, {"diff", rec.diff}, {"slot_diff", rec.slot_diff}, {"end_vs_ao", rec.end_vs_ao}, {"legacy_vs_end", rec.legacy_vs_end}, {"pre_vs_legacy", rec.pre_vs_legacy}, {"pre_vs_end", rec.pre_vs_end},
                            {"slot_rect", it->second.rw != 0 ? fmt::format("({},{}) {}x{}", it->second.rx, it->second.ry, it->second.rw, it->second.rh) : std::string{"whole image"}},
                            {"fill", it->second.fill == nullptr ? "n/a" : it->second.fill->load() == static_cast<u8>(Fill::Taken) ? "taken"
                                                                         : it->second.fill->load() == static_cast<u8>(Fill::Skipped) ? "skipped" : "pending"}});
        while (s.checks.size() > 96) {
            s.checks.pop_front();
        }
    };
    // r3g12: the inputs: the legacy slot (R's) against the native slot (N's), compared on the host (the copy ran before the puts in stream order)
    if (rec.mask && it->second.slot_diff != 0) {
        O::SnapDiff sd;
        switch (O::SnapshotDiffResult(it->second.slot_diff, sd)) {
        case O::ProbeState::Ready:
            it->second.slot_diff = 0;
            rec.slot_diff = sd.a_untaken ? std::string{"legacy not taken when compared"}
                            : sd.differing == 0 ? fmt::format("slots equal ({}x{}x{})", sd.width, sd.height, sd.layers)
                            : fmt::format("{} of {} slot texels differ, box ({},{})..({},{}); legacy clear / native drawn {}, native clear / legacy drawn {}, both drawn {}, max {:.5f}",
                                          sd.differing, sd.texels, sd.x0, sd.y0, sd.x1, sd.y1, sd.a_clear_b_drawn, sd.b_clear_a_drawn, sd.both_drawn, sd.max_abs);
            if (sd.outside != 0) {
                rec.slot_diff += fmt::format("; outside the slot rectangle {} differ, box ({},{})..({},{}) (other atlas regions: not compared by the dual run)",
                                             sd.outside, sd.ox0, sd.oy0, sd.ox1, sd.oy1);
            }
            ++s.slot_diffs[sd.a_untaken ? "legacy_not_taken" : sd.differing == 0 ? "slots_equal" : sd.both_drawn > sd.a_clear_b_drawn + sd.b_clear_a_drawn ? "both_drew_different_depth"
                                                                                                                                                         : "caster_in_one_only"];
            break;
        case O::ProbeState::Pending: rec.slot_diff = "pending"; break;
        case O::ProbeState::Lost: rec.slot_diff = "lost"; break;
        }
    }
    // main r3m1: the native-end snapshot's diffs (a = native end)
    const auto end_diff = [&](u64& h, std::string& out, const char* key) {
        if (!rec.mask || h == 0) {
            return;
        }
        O::SnapDiff sd;
        switch (O::SnapshotDiffResult(h, sd)) {
        case O::ProbeState::Ready: {
            h = 0;
            out = sd.a_untaken ? std::string{"native end not taken"}
                  : sd.differing == 0 ? std::string{"equal"}
                  : fmt::format("{} differ, box ({},{})..({},{}), end clear / other drawn {}, end drawn / other clear {}, both {}, max {:.5f}", sd.differing, sd.x0, sd.y0,
                                sd.x1, sd.y1, sd.a_clear_b_drawn, sd.b_clear_a_drawn, sd.both_drawn, sd.max_abs);
            ++s.slot_diffs[fmt::format("{}:{}", key, sd.a_untaken ? "not_taken" : sd.differing == 0 ? "equal" : "differ")];
            bool stream_changed = false;
            bool capture_ok = false; // main r3.1: the captures equal the stream outcheck's own R / N readbacks (hash join)
            const bool filled = it->second.fill == nullptr || it->second.fill->load(std::memory_order_acquire) == static_cast<u8>(Fill::Taken);
            if (!filled) {
                ++s.slot_diffs[fmt::format("{}:excluded_not_filled", key)];
            }
            if (std::string_view{key} == "legacy_vs_end") { // main r3.1 acceptance join: the captures against the stream outcheck's own R / N readbacks
                u64 hr = 0, hn = 0;
                if (O::OutcheckPlaneHashes(0x60000u | it->second.slot, it->second.seq, hr, hn)) {
                    const bool l_r = sd.hash_b == hr, e_n = sd.hash_a == hn;
                    capture_ok = l_r && e_n;
                    stream_changed = hr != hn;
                    ++s.slot_diffs[fmt::format("join:L{}R,end{}N", l_r ? "==" : "!=", e_n ? "==" : "!=")];
                    out += fmt::format(" [join: L{}R end{}N; R{}N]", l_r ? "==" : "!=", e_n ? "==" : "!=", hr == hn ? "==" : "!=");
                } else {
                    ++s.slot_diffs["join:rn_missing"];
                    out += " [join: no stream R/N]";
                }
                if (!capture_ok) {
                    ++s.slot_diffs["unit_level:excluded_capture_not_validated"];
                }
                it->second.capture = capture_ok ? 1 : 2;
            }
            if (std::string_view{key} == "legacy_vs_end" && !sd.a_untaken && filled && capture_ok) { // (only captures equal to the stream's own R / N)
                UnitStats& u = s.unit_level[static_cast<size_t>(it->second.control)];
                ++(sd.differing == 0 ? u.equal : u.differ);
                if (stream_changed) {
                    ++u.stream_changed;
                    u.stream_changed_differ += sd.differing != 0 ? 1 : 0;
                }
                if (it->second.control == Control::RemoveCaster && sd.differing != 0) {
                    s.rc_box = {sd.x0, sd.y0, sd.x1, sd.y1}; // (where the removal changed the slot: the next RemoveCaster probe clears this region)
                }
            }
            break;
        }
        case O::ProbeState::Pending: out = "pending"; break;
        case O::ProbeState::Lost: out = "lost"; break;
        }
    };
    end_diff(it->second.end_vs_ao, rec.end_vs_ao, "end_vs_ao");
    end_diff(it->second.legacy_vs_end, rec.legacy_vs_end, "legacy_vs_end");
    end_diff(it->second.pre_vs_legacy, rec.pre_vs_legacy, "pre_vs_legacy");
    end_diff(it->second.pre_vs_end, rec.pre_vs_end, "pre_vs_end");
    // the clear control's self-check: the probe taken after the clear, before the N draws (GPU done by now: the compare runs after the check's N copy)
    if (rec.mask && it->second.probe != 0) {
        u32 bits = 0;
        switch (O::ImageProbeResult(it->second.probe, bits)) {
        case O::ProbeState::Ready:
            rec.probe = bits == it->second.probe_expect ? "ok" : "mismatch";
            ++(bits == it->second.probe_expect ? s.probe_ok : s.probe_mismatch);
            if (bits == it->second.probe_expect) {
                ++(rec.exact ? s.clear_reached_mask_exact : s.clear_reached_mask_changed); // (exact here: the consumer did not read what was cleared)
            }
            break;
        case O::ProbeState::Pending: rec.probe = "pending"; ++s.probe_pending; break;
        case O::ProbeState::Lost: rec.probe = "lost"; ++s.probe_lost; break;
        }
    }
    // a reservation the worker never filled: the R run saw the native slot (Put copied nothing): not a check
    if (it->second.control != Control::RepeatNative && it->second.fill != nullptr &&
        it->second.fill->load(std::memory_order_acquire) != static_cast<u8>(Fill::Taken)) {
        it->second.aborted = true, it->second.why = "legacy_not_taken";
    } else if (it->second.control != Control::RepeatNative && it->second.legacy != 0 && O::SnapshotPutRanUntaken(it->second.legacy)) {
        // r3g10: taken on the CPU, but the consumer's Put was recorded first: R ran over whatever the slot held (not the legacy contents): not a check
        it->second.aborted = true, it->second.why = "legacy_put_before_take";
    }
    // main r3.1 (review): a consumer comparison counts only on a stream-validated capture (RepeatNative needs none); unknown is not validated
    if (rec.mask && !it->second.aborted && it->second.control != Control::RepeatNative && it->second.probe_for == 0 && it->second.capture != 1) {
        it->second.aborted = true, it->second.why = it->second.capture == 2 ? "capture_not_validated" : "capture_validation_unknown";
    }
    if (it->second.aborted) {
        ++s.skipped[it->second.why != nullptr ? fmt::format("compare_ignored_{}", it->second.why) : std::string{"compare_ignored"}];
        log_check(it->second.why != nullptr ? it->second.why : "ignored");
        return;
    }
    log_check(rec.eligible ? (rec.pass ? "eligible_pass" : "eligible_fail") : "not_eligible");
    rec.control = it->second.control;
    if (!rec.pass && s.heatmaps < 16 && !heat.empty()) {
        rec.heatmap = fmt::format("{}/heat_f{}_s{}_{}_{}.pgm", cfg.dir, rec.frame, rec.seq, ControlNames[static_cast<size_t>(rec.control)],
                                  v.stencil ? "stencil" : rec.mask ? "mask" : "depth");
        WriteHeatmap(rec.heatmap, heat, v.width, v.height);
        ++s.heatmaps;
    }
    ++s.planes;
    s.planes_exact += rec.exact ? 1 : 0;
    (rec.pass ? s.planes_pass : s.planes_fail) += 1;
    s.texels += count, s.differing += rec.differing, s.over += rec.over;
    s.max_abs = std::max(s.max_abs, rec.max_abs);
    for (size_t i = 0; i < hist.size(); ++i) {
        s.histogram[i] += hist[i];
    }
    if (rec.mask && it->second.probe_for != 0) { // milestone 2: a probe: only its parent's applicability, not a control statistic
        State::Gate& g = s.gates[it->second.probe_for];
        g.influence = rec.pass ? 0 : 1;
        ++s.slot_diffs[rec.pass ? "probe:slot_invisible" : "probe:slot_influences"];
        ++it->second.planes;
        s.last.push_back(std::move(rec));
        while (s.last.size() > 24) {
            s.last.pop_front();
        }
        return;
    }
    if (rec.mask && (it->second.control == Control::Shift || it->second.control == Control::RemoveCaster)) {
        State::Gate& g = s.gates[rec.tag];
        g.control = it->second.control, g.caught = rec.pass ? 0 : 1, g.eligible = rec.eligible ? 1 : 0;
    }
    if (rec.mask) { // the evidence is the consumer's own output: eligibility and the controls' catch rates
        const u64 fp = rec.changed_vs_before;
        ++s.footprint_hist[fp == 0 ? 0 : fp < 64 ? 1 : fp < 1024 ? 2 : fp < 16384 ? 3 : 4];
        ControlStats& cs = s.by_control[static_cast<size_t>(rec.control)];
        ++cs.checks;
        if (rec.eligible) {
            ++cs.eligible;
            cs.footprint_sum += fp;
            cs.caught_raw += rec.exact ? 0 : 1;
            cs.caught_tol += rec.pass ? 0 : 1;
            cs.exact += rec.exact ? 1 : 0;
        }
    }
    ++it->second.planes;
    it->second.planes_failed += rec.pass ? 0 : 1;
    s.last.push_back(std::move(rec));
    while (s.last.size() > 24) {
        s.last.pop_front();
    }
}

void Skip(const char* why) {
    State& s = S();
    std::scoped_lock lock{s.m};
    ++s.skipped[why != nullptr ? why : "unknown"];
}
/// (s.m held) a slot's entry is replaced: its snapshot goes unless the light mask took it
void ReplaceEntry(State& s, u32 slot, Entry&& e) {
    Entry& old = s.slots[slot];
    if (old.native_end != 0 && !old.consumed) {
        O::SnapshotDrop(old.native_end);
    }
    if (old.pre != 0 && !old.consumed) {
        O::SnapshotDrop(old.pre);
    }
    if (old.handle != 0 && !old.consumed) {
        O::SnapshotDrop(old.handle);
        ++s.skipped["snapshot_not_consumed"];
    }
    old = std::move(e);
}
} // namespace

namespace {
/// main r3m1: reserved snapshots (SnapshotTakeInto) were shown to hold the slot as it was before the unit's draws (m6ao: pre == legacy == native end on
/// every check; m7ao with direct snapshots: pre != native end, pre == legacy). Downstream checks therefore take direct snapshots on the worker, and the
/// consumer waits (bounded; verify frames only) for them. TLG_C8_VERIFY_DIRECT_SNAP=0: the reserved flow.
/// main r3m1: the worker's queue for its snapshot jobs: its scope's, else graphics (0), as the outcheck's Meta.queue on the worker (m11ao: the worker's
/// scope is NoQueue where the snapshots are taken, while its outcheck copies carry queue 0)
u32 WorkerQueue() {
    const u8 q = Core::Vkb::CurrentQueue();
    return q == Core::Vkb::NoQueue || q == Core::Vkb::UnknownQueue ? 0u : q;
}
/// main r3.1: L (legacy) and the native end are filled by the slot outcheck's own verified copy jobs (Reference / Finish). Default on;
/// TLG_C8_VERIFY_CAPTURE=snapshot: the separate snapshot jobs (round 14: they did not see the unit's draws)
bool AttachCapture() {
    static const bool v = [] { const char* e = std::getenv("TLG_C8_VERIFY_CAPTURE"); return e == nullptr || std::string_view{e} != "snapshot"; }();
    return v;
}
bool DirectSnap() {
    static const bool v = [] { const char* e = std::getenv("TLG_C8_VERIFY_DIRECT_SNAP"); return e == nullptr || e[0] != '0'; }();
    return v;
}
} // namespace

bool DownstreamOn() {
    return Cfg().downstream;
}
bool FinalOn() {
    return Cfg().final_image;
}

void RegisterEndpoint() {
    static std::once_flag once;
    std::call_once(once, [] {
        Core::DebugServer::Register("/c8_verify",
                                    "C8 rev3 independent verification of the S1 spot view (TLG_C8_VERIFY=downstream|final|all, outcheck mode): downstream light mask "
                                    "dual run (legacy slot vs native slot), raw and toleranced differences, eligibility and control sensitivity, heat maps; "
                                    "final-image frame pairs manifest",
                                    [](const Core::DebugServer::Params&) -> nlohmann::json { return Report(); });
    });
}

// ------------------------------------------------------------------------------------------------ spot side, preferred flow
SpotDecision KickDecide(u32 slot, u64 seq, u64 dsv_view_id) {
    return KickDecide(slot, seq, dsv_view_id, 0, 0, 0, 0);
}
SpotDecision KickDecide(u32 slot, u64 seq, u64 dsv_view_id, u32 rx, u32 ry, u32 rw, u32 rh) {
    SpotDecision d{};
    if (slot == 0 && Cfg().readers) { // r3g6: which bindings read the slot's image this frame and the next (the consumer search)
        RegisterEndpoint();
        Core::Vkb::WatchImageOfView(dsv_view_id, "s1_slot0", 2);
    }
    if (slot != 0 || (!Cfg().downstream && !Cfg().final_image)) {
        return d;
    }
    RegisterEndpoint();
    const u64 f = Frame();
    const Role role = RoleOf(f);
    if (role == Role::None) {
        return d;
    }
    d.want = true;
    d.keep_legacy = role == Role::FinalSecond && (f / Cfg().every) % 2 == 0;
    if (role != Role::Downstream) {
        return d;
    }
    const Control control = ControlOf(f);
    d.control = control == Control::RemoveCaster ? SpotControl::RemoveCaster : SpotControl::None;
    const char* why = nullptr;
    const u64 handle = O::SnapshotReserve(dsv_view_id, true, why);
    State& s = S();
    std::scoped_lock lock{s.m};
    if (handle == 0) {
        ++s.skipped[why != nullptr ? why : "reserve_refused"];
        return d;
    }
    d.token = s.next_token++;
    Entry e{.frame = f, .handle = handle, .dsv_view_id = dsv_view_id, .seq = seq, .control = control};
    e.token = d.token, e.fd = Core::NativeRenderFrame::RenderFrameData();
    if (rw != 0 && rh != 0) {
        e.rx = rx, e.ry = ry, e.rw = rw, e.rh = rh;
    }
    e.fill = std::make_shared<std::atomic<u8>>(static_cast<u8>(Fill::Pending));
    if (control != Control::RepeatNative) { // main r3m1: the native slot right after the unit: the unit-level comparison against the legacy snapshot
        const char* nwhy = nullptr;
        e.native_end = O::SnapshotReserve(dsv_view_id, true, nwhy);
        e.pre = O::SnapshotReserve(dsv_view_id, true, nwhy);
    }
    ReplaceEntry(s, slot, std::move(e));
    return d;
}
bool AttachToCheck(const SpotDecision& d, O::Check* check) {
    if (d.token == 0 || check == nullptr || !AttachCapture()) {
        return false;
    }
    State& s = S();
    std::scoped_lock lock{s.m};
    for (auto& [slot, e] : s.slots) {
        if (e.token != d.token) {
            continue;
        }
        if (e.consumed || e.handle == 0) {
            ++s.skipped[e.consumed ? "attach_after_consumer" : "attach_no_reservation"];
            return false;
        }
        const char* why = nullptr;
        if (!O::AttachSnapshot(check, false, e.handle, why)) {
            ++s.skipped[fmt::format("attach_legacy_{}", why != nullptr ? why : "?")];
            return false;
        }
        if (e.native_end != 0 && !O::AttachSnapshot(check, true, e.native_end, why)) {
            ++s.skipped[fmt::format("attach_native_{}", why != nullptr ? why : "?")];
            O::SnapshotDrop(e.native_end);
            e.native_end = 0;
        }
        if (e.pre != 0) { // (the verified copies have no pre-draw attach point here: S0 is the check's own)
            O::SnapshotDrop(e.pre);
            e.pre = 0;
        }
        e.attached = true, e.end_done = true;
        e.fill->store(static_cast<u8>(Fill::Taken), std::memory_order_release); // (filled by the Reference copy, in the unit's stream position)
        s.cv.notify_all();
        return true;
    }
    return false;
}
void LegacySlotDoneFor(const SpotDecision& d, u64 dsv_view_id) {
    if (d.token == 0) {
        return;
    }
    {
        State& s0 = S();
        std::scoped_lock lock{s0.m};
        for (auto& [slot, e] : s0.slots) {
            if (e.token == d.token && e.attached) {
                return; // main r3.1: the outcheck's Reference copy fills it
            }
            if (e.token == d.token && AttachCapture()) { // main r3.1: not attached: no fallback to the separate snapshots (round 14: invalid)
                if (e.fill != nullptr) {
                    e.fill->store(static_cast<u8>(Fill::Skipped), std::memory_order_release);
                }
                ++s0.skipped["attach_missed"];
                s0.cv.notify_all();
                return;
            }
        }
    }
    State& s = S();
    u64 handle = 0;
    std::shared_ptr<std::atomic<u8>> fill;
    {
        std::scoped_lock lock{s.m};
        for (auto& [slot, e] : s.slots) {
            if (e.token == d.token) {
                handle = e.handle, fill = e.fill;
            }
        }
    }
    if (handle == 0 || fill == nullptr) {
        Skip("reservation_gone"); // (replaced by a newer frame's before this worker got here)
        return;
    }
    const char* why = nullptr;
    if (DirectSnap()) { // main r3m1: a direct snapshot, in stream order here
        const u64 h = O::SnapshotTake(dsv_view_id, true, WorkerQueue(), why);
        std::scoped_lock lock{s.m};
        bool placed = false;
        for (auto& [slot, e] : s.slots) {
            if (e.token == d.token && !e.consumed) {
                O::SnapshotDrop(e.handle);
                e.handle = h, placed = true;
            }
        }
        if (!placed && h != 0) {
            O::SnapshotDrop(h);
        }
        fill->store(static_cast<u8>(h != 0 && placed ? Fill::Taken : Fill::Skipped), std::memory_order_release);
        if (h == 0) {
            ++s.skipped[why != nullptr ? why : "direct_take_refused"];
        }
        s.cv.notify_all();
        return;
    }
    // main r3m1: the worker's current queue, as the outcheck's own copies (Meta.queue); a forced queue 0 was released at another queue's submit, out of
    // stream order with the worker's draws
    const bool ok = O::SnapshotTakeInto(handle, dsv_view_id, true, WorkerQueue(), why); // (this worker's placeholder: ahead of the light mask in stream order)
    fill->store(static_cast<u8>(ok ? Fill::Taken : Fill::Skipped), std::memory_order_release);
    if (!ok) {
        Skip(why != nullptr ? why : "take_into_refused");
    }
}
namespace {
void TakeFor(const SpotDecision& d, u64 dsv_view_id, bool pre) {
    if (d.token == 0) {
        return;
    }
    State& s = S();
    u64 handle = 0;
    {
        std::scoped_lock lock{s.m};
        for (auto& [slot, e] : s.slots) {
            if (e.token == d.token) {
                if (e.attached || AttachCapture()) {
                    return; // main r3.1: filled by the outcheck's Finish copy (native end); no pre and no separate snapshot with attach
                }
                handle = pre ? e.pre : e.native_end;
            }
        }
    }
    if (handle == 0) {
        return;
    }
    const char* why = nullptr;
    if (DirectSnap()) { // main r3m1 diagnosis: a direct snapshot made here (stream order = this call), replacing the reservation
        const u64 h = O::SnapshotTake(dsv_view_id, true, WorkerQueue(), why);
        std::scoped_lock lock{s.m};
        for (auto& [slot, e] : s.slots) {
            if (e.token == d.token) {
                u64& field = pre ? e.pre : e.native_end;
                O::SnapshotDrop(field);
                field = h;
                (pre ? e.pre_done : e.end_done) = true;
                s.cv.notify_all();
                return;
            }
        }
        if (h != 0) {
            O::SnapshotDrop(h);
        }
        return;
    }
    if (!O::SnapshotTakeInto(handle, dsv_view_id, true, WorkerQueue(), why)) {
        Skip(why != nullptr ? fmt::format("native_end_{}", why).c_str() : "native_end_refused");
    }
}
} // namespace
void NativeSlotDoneFor(const SpotDecision& d, u64 dsv_view_id) {
    TakeFor(d, dsv_view_id, false);
}
void PreSlotFor(const SpotDecision& d, u64 dsv_view_id) {
    TakeFor(d, dsv_view_id, true);
}
void LegacySlotSkippedFor(const SpotDecision& d, const char* why) {
    if (d.token == 0) {
        return;
    }
    State& s = S();
    std::scoped_lock lock{s.m};
    for (auto& [slot, e] : s.slots) {
        if (e.token == d.token && e.fill != nullptr) {
            e.fill->store(static_cast<u8>(Fill::Skipped), std::memory_order_release);
        }
    }
    s.cv.notify_all();
    ++s.skipped[why != nullptr ? why : "spot_outcheck_skipped"];
}
void FinalSampleTakenFor(const SpotDecision& d) {
    if (d.want) {
        FinalSampleTaken(0, d.keep_legacy);
    }
}

// ------------------------------------------------------------------------------------------------ spot side, the earlier per-call API
bool WantSlot(u32 slot) {
    if (slot != 0 || (!Cfg().downstream && !Cfg().final_image)) {
        return false;
    }
    RegisterEndpoint();
    return RoleOf(Frame()) != Role::None;
}
void SetPaused(bool paused) {
    g_paused.store(paused, std::memory_order_relaxed);
}
bool Paused() {
    return g_paused.load(std::memory_order_relaxed);
}
bool WantSlotWithin(u32 frames) {
    if (!Cfg().downstream && !Cfg().final_image) {
        return false;
    }
    for (u32 i = 0; i <= frames; ++i) {
        if (RoleOf(Frame() + i) != Role::None) {
            return true;
        }
    }
    return false;
}
SpotControl SpotControlFor(u32 slot) {
    const u64 f = Frame();
    return slot == 0 && RoleOf(f) == Role::Downstream && ControlOf(f) == Control::RemoveCaster ? SpotControl::RemoveCaster : SpotControl::None;
}
u32 CasterToRemove(std::span<const u32> counts) {
    u32 best = ~0u, best_count = 0;
    for (u32 i = 0; i < counts.size(); ++i) {
        if (counts[i] > best_count) {
            best = i, best_count = counts[i];
        }
    }
    return best;
}
bool FinalKeepLegacy(u32 slot) {
    if (slot != 0 || !Cfg().final_image) {
        return false;
    }
    const u64 f = Frame();
    // pairs: (FinalFirst native, FinalSecond legacy) on even periods = a test pair; (native, native) on odd periods = an A/A pair
    return RoleOf(f) == Role::FinalSecond && (f / Cfg().every) % 2 == 0;
}
void LegacySlotDone(u32 slot, u64 dsv_view_id, u64 version_seq, SpotControl control) {
    const u64 f = Frame();
    if (RoleOf(f) != Role::Downstream) {
        return; // (final-image frames need no snapshot)
    }
    const char* why = nullptr;
    const u64 handle = O::SnapshotTake(dsv_view_id, true, 0, why); // (the graphics queue: the spot pass's)
    State& s = S();
    {
        std::scoped_lock lock{s.m};
        const Control c = control == SpotControl::RemoveCaster ? Control::RemoveCaster
                          : ControlOf(f) == Control::RemoveCaster ? Control::None // (the spot side did not apply it: no control claimed)
                                                                  : ControlOf(f);
        ReplaceEntry(s, slot, Entry{.frame = f, .handle = handle, .dsv_view_id = dsv_view_id, .seq = version_seq, .control = c, .skipped = handle == 0 ? why : nullptr});
        if (handle == 0) {
            ++s.skipped[why != nullptr ? why : "snapshot_refused"];
        }
    }
    s.cv.notify_all();
}
void LegacySlotSkipped(u32 slot, const char* why) {
    State& s = S();
    {
        std::scoped_lock lock{s.m};
        ReplaceEntry(s, slot, Entry{.frame = Frame(), .skipped = why != nullptr ? why : "spot_outcheck_skipped"});
        ++s.skipped[why != nullptr ? why : "spot_outcheck_skipped"];
    }
    s.cv.notify_all();
}
void FinalSampleTaken(u32 slot, bool kept_legacy) {
    const Config& cfg = Cfg();
    const u64 f = Frame();
    const Role role = RoleOf(f);
    if (slot != 0 || (role != Role::FinalFirst && role != Role::FinalSecond)) {
        return;
    }
    const u64 pair = f / cfg.every;
    const bool test_pair = pair % 2 == 0;
    const std::string path = fmt::format("{}/final_p{}_{}_{}.png", cfg.dir, pair, role == Role::FinalFirst ? "a" : "b", kept_legacy ? "legacy" : "native");
    std::error_code ec;
    std::filesystem::create_directories(cfg.dir, ec);
    TlgCapture::RequestScreenshotTo(path); // (the next presented frame: this one when frames in flight is 1; the manifest keeps the present count)
    State& s = S();
    std::scoped_lock lock{s.m};
    ++s.final_counts[test_pair ? "test_pair_frames" : "aa_pair_frames"];
    s.manifest.push_back({{"pair", pair}, {"kind", test_pair ? "test" : "aa"}, {"frame", role == Role::FinalFirst ? "a" : "b"}, {"kept", kept_legacy ? "legacy" : "native"},
                          {"present_count", f}, {"path", path}});
    while (s.manifest.size() > 256) {
        s.manifest.pop_front();
    }
}

// ------------------------------------------------------------------------------------------------ light mask side
const char* ConsumerName(Consumer c) {
    constexpr const char* n[] = {"light_mask", "ao", "decal", "forward", "fur"};
    static_assert(std::size(n) == static_cast<size_t>(Consumer::Count));
    return static_cast<size_t>(c) < std::size(n) ? n[static_cast<size_t>(c)] : "?";
}
bool WantLightMask(u32 index) {
    return WantConsumer(Consumer::LightMask, index);
}
bool WantConsumer(Consumer c, u32 index) {
    if (index != 0 || !Cfg().downstream || c != Cfg().consumer) {
        return false;
    }
    State& s = S();
    std::scoped_lock lock{s.m};
    const auto it = s.slots.find(index);
    if (it != s.slots.end() && it->second.fill != nullptr) { // a reservation of this rendered frame, not yet used
        const Entry& e = it->second;
        return !e.consumed && e.handle != 0 && e.fd == Core::NativeRenderFrame::RenderFrameData() && Frame() <= e.frame + 1;
    }
    return RoleOf(Frame()) == Role::Downstream; // (the earlier flow)
}
void LightMaskDownstream(u32 index, u64 atlas_srv_view_id, std::span<const O::Target> targets, DrawFn draw, void* ctx) {
    ConsumerDownstream(Consumer::LightMask, index, atlas_srv_view_id, targets, draw, ctx, true);
}
void ConsumerDownstream(Consumer consumer, u32 index, u64 atlas_srv_view_id, std::span<const O::Target> targets, DrawFn draw, void* ctx, bool matrix_control) {
    RegisterEndpoint();
    const Config& cfg = Cfg();
    // r3g10: every copy of the dual run (the slot saves and puts, the clear, the probe, the outcheck's saves and compares) goes on the consumer's queue: the
    // caller's QueueScope (the AO hook: its async queue). On another queue than the consumer's work they were released at the other queue's submit, out of
    // stream order with the R / N dispatches (the uncontrolled AO differences).
    const u8 scope_queue = Core::Vkb::CurrentQueue();
    const u32 queue = scope_queue == Core::Vkb::NoQueue || scope_queue == Core::Vkb::UnknownQueue ? 0u : scope_queue;
    if (consumer != cfg.consumer) {
        return; // (another consumer holds this frame's reservation)
    }
    State& s = S();
    const u64 f = Frame();
    Entry e;
    {
        std::unique_lock lock{s.m};
        Entry& slot = s.slots[index];
        if (slot.fill != nullptr && DirectSnap() && !slot.consumed) { // main r3m1: wait (bounded) for the worker's direct snapshots
            const auto t0 = std::chrono::steady_clock::now();
            const u64 token = slot.token;
            const bool done = s.cv.wait_for(lock, std::chrono::microseconds(std::max<u64>(cfg.wait_us, 50000)), [&] {
                const Entry& x = s.slots[index];
                if (x.token != token) {
                    return true;
                }
                const u8 f8 = x.fill->load(std::memory_order_acquire);
                return f8 == static_cast<u8>(Fill::Skipped) || (f8 == static_cast<u8>(Fill::Taken) && (x.native_end == 0 || x.end_done));
            });
            const u64 us = static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
            ++s.waits, s.wait_us_total += us, s.wait_us_max = std::max(s.wait_us_max, us);
            if (!done || s.slots[index].token != token) {
                ++s.skipped[done ? "direct_entry_replaced" : "direct_wait_timeout"];
                return;
            }
        }
        if (slot.fill != nullptr) { // the preferred flow: reserved at ParKick, no wait
            if (slot.consumed || slot.handle == 0 || slot.fd != Core::NativeRenderFrame::RenderFrameData() || f > slot.frame + 1) {
                ++s.skipped["reservation_not_this_frame"];
                return;
            }
            if (slot.control != Control::RepeatNative && slot.fill->load(std::memory_order_acquire) == static_cast<u8>(Fill::Skipped)) { // (r3g11: A/A needs no legacy)
                ++s.skipped["legacy_skipped"];
                slot.consumed = true;
                O::SnapshotDrop(slot.handle);
                if (slot.native_end != 0) {
                    O::SnapshotDrop(slot.native_end);
                }
                if (slot.pre != 0) {
                    O::SnapshotDrop(slot.pre);
                }
                return;
            }
        } else {
            if (slot.frame != f) { // the earlier flow: wait (bounded) for the worker's snapshot of this frame
                const auto t0 = std::chrono::steady_clock::now();
                s.cv.wait_for(lock, std::chrono::microseconds(cfg.wait_us), [&] { return s.slots[index].frame == f; });
                const u64 us = static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
                ++s.waits, s.wait_us_total += us, s.wait_us_max = std::max(s.wait_us_max, us);
            }
            Entry& now = s.slots[index];
            if (now.frame != f) {
                ++s.skipped["snapshot_late"];
                return;
            }
            if (now.consumed) {
                ++s.skipped["second_consumer_call"];
                return;
            }
            if (now.handle == 0) {
                ++s.skipped["snapshot_missing"];
                now.consumed = true;
                return;
            }
        }
        Entry& now = s.slots[index];
        if (now.control == Control::WrongMatrix && !matrix_control) { // r3g6: this consumer has no matrix control: the sample is not taken
            ++s.skipped[fmt::format("wrong_matrix_unsupported_{}", ConsumerName(consumer))];
            now.consumed = true;
            O::SnapshotDrop(now.handle);
            if (now.native_end != 0) {
                O::SnapshotDrop(now.native_end);
            }
            if (now.pre != 0) {
                O::SnapshotDrop(now.pre);
            }
            return;
        }
        now.consumed = true;
        e = now;
    }
    const auto drop_legacy = [&] {
        O::SnapshotDrop(e.handle);
        if (e.native_end != 0) {
            O::SnapshotDrop(e.native_end);
        }
        if (e.pre != 0) {
            O::SnapshotDrop(e.pre);
        }
    };
    if (!O::SnapshotSameImage(e.handle, atlas_srv_view_id, false) && !O::SnapshotSameImage(e.handle, atlas_srv_view_id, true)) {
        Skip("atlas_image_differs"); // (the consumer samples another image than the slot the S1 view drew)
        drop_legacy();
        return;
    }
    const char* why = nullptr;
    const u64 native_save = O::SnapshotTake(e.dsv_view_id, true, queue, why); // the native slot contents (the frame's), to put back
    if (native_save == 0) {
        Skip(why != nullptr ? why : "native_save_refused");
        drop_legacy();
        return;
    }
    u64 slot_diff = 0;
    if (e.control == Control::None || e.control == Control::RemoveCaster) { // r3g12: its inputs compared (legacy slot against the slot at consumer time)
        // (milestone 2: also RemoveCaster, to show the consumer's two runs really received different slots)
        const char* dwhy = nullptr;
        slot_diff = O::SnapshotDiffRect(e.handle, native_save, e.rx, e.ry, e.rw, e.rh, queue, dwhy);
        if (slot_diff == 0) {
            Skip(dwhy != nullptr ? dwhy : "slot_diff_refused");
        }
    }
    u64 end_vs_ao = 0, legacy_vs_end = 0, pre_vs_legacy = 0, pre_vs_end = 0;
    // main r3m1 (m1ao: native end == legacy 14/14, while the slot at consumer time differs from both: another writer touches the atlas image after the
    // unit). The legacy/native comparison is therefore made at the unit (legacy snapshot against the native end), and R's input is the slot as the
    // consumer really sees it (native_save, which holds the later writes); N then differs from R only by the control.
    const bool unit_level = e.native_end != 0 && e.control != Control::RepeatNative;
    if (unit_level) {
        const char* dwhy = nullptr;
        legacy_vs_end = O::SnapshotDiffRect(e.native_end, e.handle, e.rx, e.ry, e.rw, e.rh, queue, dwhy);
        if (e.control == Control::None || e.control == Control::RemoveCaster) {
            end_vs_ao = O::SnapshotDiffRect(e.native_end, native_save, e.rx, e.ry, e.rw, e.rh, queue, dwhy);
        }
        if (e.pre != 0 && e.control != Control::ClearZero) { // (ClearZero: the slot is used for the isolated clear-diff test)
            pre_vs_legacy = O::SnapshotDiffRect(e.pre, e.handle, e.rx, e.ry, e.rw, e.rh, queue, dwhy);
            pre_vs_end = O::SnapshotDiffRect(e.pre, e.native_end, e.rx, e.ry, e.rw, e.rh, queue, dwhy);
        }
    }
    u64 tag = 0;
    {
        std::scoped_lock lock{s.m};
        tag = s.next_tag++;
        s.samples[tag] = Sample{.frame = f, .seq = e.seq, .slot = index, .control = e.control, .fill = e.fill, .legacy = e.handle, .slot_diff = slot_diff, .end_vs_ao = end_vs_ao, .legacy_vs_end = legacy_vs_end, .pre_vs_legacy = pre_vs_legacy, .pre_vs_end = pre_vs_end,
                                .rx = e.rx, .ry = e.ry, .rw = e.rw, .rh = e.rh};
        while (s.samples.size() > 64) {
            s.samples.erase(s.samples.begin());
        }
    }
    const O::Meta meta{.frame = f, .view = 0x30000u | index, .seq = e.seq, .control = e.control != Control::None, .queue = queue, .tolerant = &Tolerant,
                       .tag = tag, .restore_after = true};
    O::Check* const check = O::Begin(targets, meta, why);
    if (check == nullptr) {
        Skip(why != nullptr ? why : "begin_refused");
        O::SnapshotDrop(native_save);
        drop_legacy();
        return;
    }
    bool ok = true;
    const auto fail = [&](const char* reason) {
        ok = false;
        std::scoped_lock lock{s.m};
        if (auto it = s.samples.find(tag); it != s.samples.end()) {
            it->second.aborted = true, it->second.why = reason;
        }
        ++s.skipped[reason];
    };
    // R: the consumer over the legacy slot (RepeatNative: over the native slot too)
    // (r3g13: only the slot's rectangle: everything else of the atlas stays the native snapshot's, the same for R and N)
    // main r3.1 (review): R's input is the validated legacy capture L inside the slot rectangle, independent of the native side (the rest of the image is the
    // slot at consumer time, which equals the native end: end_vs_ao 16/16 in r31h); only RepeatNative runs both over the native slot
    if (!O::SnapshotPutRect(e.control == Control::RepeatNative ? native_save : e.handle, e.dsv_view_id, true, 0, 0, e.rx, e.ry, e.rw, e.rh, queue, why)) {
        fail("put_legacy_refused");
    } else if (!draw(ctx, false)) {
        fail("draw_failed_reference");
    }
    O::Reference(check); // (R; the targets get S0 back)
    // N: the consumer over the native slot; a control changes the slot or the lookup on purpose (N only)
    const s32 shift = e.control == Control::Shift ? cfg.shift : 0;
    bool restore = shift != 0;
    if (!O::SnapshotPut(native_save, e.dsv_view_id, true, 0, 0, queue, why)) { // (the whole native image back: R's rectangle undone)
        fail("put_native_refused");
    } else if (shift != 0 && !O::SnapshotPutRect(native_save, e.dsv_view_id, true, shift, 0, e.rx, e.ry, e.rw, e.rh, queue, why)) { // (the shift inside the slot)
        fail("put_shift_refused");
    }
    if (ok && (e.control == Control::ClearOne || e.control == Control::ClearZero)) {
        restore = true;
        const float value = e.control == Control::ClearOne ? 1.0f : 0.0f;
        const bool cleared = e.rw != 0 ? O::ImageFillDepthRect(e.dsv_view_id, value, e.rx, e.ry, e.rw, e.rh, queue, why) // r3g13: the slot only
                                       : O::ImageClearDepth(e.dsv_view_id, value, queue, why);
        if (!cleared) {
            fail("clear_refused");
        } else {
            // (P, r3p8) self-check: one texel of the slot image right after the clear (stream order: before the N draws); the compare reads it back
            const u64 probe = e.rw != 0 ? O::ImageProbeTexelXY(e.dsv_view_id, e.rx + e.rw / 2, e.ry + e.rh / 2, queue, why)
                                        : O::ImageProbeTexel(e.dsv_view_id, 32768, 32768, queue, why);
            std::scoped_lock lock{s.m};
            if (auto it = s.samples.find(tag); it != s.samples.end()) {
                it->second.probe = probe;
                std::memcpy(&it->second.probe_expect, &value, 4);
            }
            if (probe == 0) {
                ++s.skipped[why != nullptr ? fmt::format("probe_refused_{}", why) : std::string{"probe_refused"}];
            }
        }
        if (cleared && e.control == Control::ClearZero) { // main r3.1 isolated test: one thread, one queue, a known change (the clear) must show in a diff
            const char* cwhy = nullptr;
            const u64 after = O::SnapshotTake(e.dsv_view_id, true, queue, cwhy);
            if (after != 0) {
                const u64 dd = O::SnapshotDiffRect(after, native_save, e.rx, e.ry, e.rw, e.rh, queue, cwhy);
                O::SnapshotDrop(after);
                std::scoped_lock lock{s.m};
                if (auto it = s.samples.find(tag); it != s.samples.end()) {
                    it->second.pre_vs_end = dd; // (reported as pre_vs_end on this ClearZero check: after-clear against the native slot)
                }
            }
        }
    }
    if (ok && !draw(ctx, e.control == Control::WrongMatrix)) {
        fail("draw_failed_native");
    }
    O::Finish(check); // (N; the targets get S0 back: the real call runs on unchanged targets)
    if (restore && !O::SnapshotPut(native_save, e.dsv_view_id, true, 0, 0, queue, why)) {
        LOG_ERROR(Render_Vulkan, "c8 verify: the native slot could not be put back after the {} control ({})", ControlNames[static_cast<size_t>(e.control)],
                  why != nullptr ? why : "?");
        fail("restore_after_control_refused");
    }
    // milestone 2: the same-frame slot-influence probe of a Shift / RemoveCaster sample: R2 = the consumer over the native slot, N2 = the same with the slot
    // rectangle cleared to far (every caster removed). Within tolerance: the slot does not visibly reach this consumer in this frame, so neither control can
    // be seen here (reported apart, never dropped); over tolerance: the control's outcome counts. Independent of the capture (native slot on both sides).
    if (ok && (e.control == Control::Shift || e.control == Control::RemoveCaster) && e.rw != 0) {
        u64 ptag = 0;
        {
            std::scoped_lock lock{s.m};
            ptag = s.next_tag++;
            s.samples[ptag] = Sample{.frame = f, .seq = e.seq, .slot = index, .control = Control::ClearOne, .probe_for = tag, .rx = e.rx, .ry = e.ry, .rw = e.rw, .rh = e.rh};
            while (s.samples.size() > 64) {
                s.samples.erase(s.samples.begin());
            }
        }
        const O::Meta pmeta{.frame = f, .view = 0x30000u | index, .seq = e.seq, .control = true, .queue = queue, .tolerant = &Tolerant, .tag = ptag,
                            .restore_after = true};
        if (O::Check* const probe = O::Begin(targets, pmeta, why); probe != nullptr) {
            bool pok = draw(ctx, false); // (R2: the slot as it is, the native one)
            O::Reference(probe);
            u32 px = e.rx, py = e.ry, pw = e.rw, ph = e.rh;
            {
                std::scoped_lock lock{s.m};
                if (e.control == Control::RemoveCaster && s.rc_box[2] > s.rc_box[0]) { // regional: only the removal's region, cleared to far (its maximal effect)
                    px = s.rc_box[0], py = s.rc_box[1], pw = s.rc_box[2] - s.rc_box[0] + 1, ph = s.rc_box[3] - s.rc_box[1] + 1;
                    ++s.rc_box_probes;
                } else if (e.control == Control::RemoveCaster) {
                    ++s.rc_whole_probes;
                }
            }
            pok = pok && O::ImageFillDepthRect(e.dsv_view_id, 1.0f, px, py, pw, ph, queue, why) && draw(ctx, false);
            O::Finish(probe);
            if (!O::SnapshotPut(native_save, e.dsv_view_id, true, 0, 0, queue, why)) {
                fail("restore_after_probe_refused");
            }
            if (!pok) {
                std::scoped_lock lock{s.m};
                ++s.skipped["probe_failed"];
            }
        } else {
            std::scoped_lock lock{s.m};
            ++s.skipped["probe_begin_refused"];
        }
    }
    O::SnapshotDrop(native_save);
    drop_legacy();
}

void NoteSkipped(const char* why) {
    Skip(why);
}

nlohmann::json Report() {
    const Config& cfg = Cfg();
    State& s = S();
    std::scoped_lock lock{s.m};
    nlohmann::json last = nlohmann::json::array();
    for (const Record& r : s.last) {
        last.push_back({{"frame", r.frame}, {"seq", r.seq}, {"slot", r.slot}, {"control", ControlNames[static_cast<size_t>(r.control)]}, {"plane", r.plane},
                        {"mask_plane", r.mask}, {"eligible", r.eligible}, {"exact", r.exact}, {"pass", r.pass}, {"texels", r.texels}, {"differing", r.differing},
                        {"over_threshold", r.over}, {"max_abs", r.max_abs}, {"mean_abs", r.mean_abs}, {"consumer_changed_texels", r.changed_vs_before},
                        {"not_eligible", r.not_eligible != nullptr ? r.not_eligible : ""}, {"probe", r.probe},
                        {"heatmap", r.heatmap}});
    }
    nlohmann::json controls = nlohmann::json::object();
    const auto rate = [](u64 a, u64 b) { return b != 0 ? static_cast<double>(a) / static_cast<double>(b) : 0.0; };
    for (size_t i = 0; i < s.by_control.size(); ++i) {
        const ControlStats& c = s.by_control[i];
        controls[ControlNames[i]] = {{"mask_checks", c.checks}, {"eligible", c.eligible}, {"exact", c.exact}, {"differs_raw", c.caught_raw},
                                     {"fails_tolerance", c.caught_tol}, {"catch_rate", i == 0 ? 0.0 : rate(c.caught_tol, c.eligible)},
                                     {"mean_footprint", c.eligible ? c.footprint_sum / c.eligible : 0}};
    }
    const auto sensitive = [&](Control c) {
        const ControlStats& x = s.by_control[static_cast<size_t>(c)];
        return x.eligible >= 5 && rate(x.caught_tol, x.eligible) >= 0.8;
    };
    const ControlStats& one = s.by_control[static_cast<size_t>(Control::ClearOne)];
    const ControlStats& zero = s.by_control[static_cast<size_t>(Control::ClearZero)];
    const bool clear_ok = sensitive(Control::ClearOne) || sensitive(Control::ClearZero);
    // main r3m1: a consumer without a matrix control (AO): the unit-level comparison carries the legacy/native evidence (uncontrolled: all equal, >= 5;
    // RemoveCaster: caught in >= 80 %), the consumer's sensitivity to the slot comes from Shift and a clear
    const bool matrix = cfg.consumer == Consumer::LightMask;
    const UnitStats& u_none = s.unit_level[static_cast<size_t>(Control::None)];
    const UnitStats& u_rm = s.unit_level[static_cast<size_t>(Control::RemoveCaster)];
    const bool unit_ok = u_none.equal >= 5 && u_none.differ == 0 && u_rm.equal + u_rm.differ >= 5 && rate(u_rm.differ, u_rm.equal + u_rm.differ) >= 0.8;
    // milestone 2: RemoveCaster counted where the stream outcheck itself saw the removal change the slot (R != N): same thresholds
    const bool unit_ok_gated = u_none.equal >= 5 && u_none.differ == 0 && u_rm.stream_changed >= 5 && rate(u_rm.stream_changed_differ, u_rm.stream_changed) >= 0.8;
    const bool ready = matrix ? clear_ok && sensitive(Control::WrongMatrix) && sensitive(Control::Shift) : clear_ok && sensitive(Control::Shift) && unit_ok;
    // milestone 2: the same rule with Shift counted only where the same-frame probe shows the slot reaches the consumer (raw rule above kept and reported)
    // milestone 2: Shift / RemoveCaster at the consumer, gated by the same-frame influence probe (thresholds unchanged: >= 5 applicable, >= 80 % caught)
    nlohmann::json gated = nlohmann::json::object();
    std::array<std::array<u64, 4>, 16> gc{}; // applicable, caught, slot_invisible, unknown
    for (const auto& [tag, g] : s.gates) {
        if (g.caught < 0 || g.eligible != 1) {
            continue;
        }
        auto& c = gc[static_cast<size_t>(g.control)];
        if (g.influence == 1) {
            ++c[0];
            c[1] += g.caught == 1 ? 1 : 0;
        } else if (g.influence == 0) {
            ++c[2];
            // (the invisible ones' own outcome stays in the raw sensitivity numbers)
        } else {
            ++c[3];
        }
    }
    for (Control k : {Control::Shift, Control::RemoveCaster}) {
        const auto& c = gc[static_cast<size_t>(k)];
        gated[ControlNames[static_cast<size_t>(k)]] = {{"applicable", c[0]}, {"caught", c[1]}, {"rate", rate(c[1], c[0])}, {"slot_invisible", c[2]}, {"probe_unknown", c[3]}};
        if (k == Control::RemoveCaster) {
            gated[ControlNames[static_cast<size_t>(k)]]["probes_regional"] = s.rc_box_probes;
            gated[ControlNames[static_cast<size_t>(k)]]["probes_whole_slot"] = s.rc_whole_probes;
        }
    }
    const auto gated_ok = [&](Control k) {
        const auto& c = gc[static_cast<size_t>(k)];
        return c[0] >= 5 && rate(c[1], c[0]) >= 0.8;
    };
    nlohmann::json unit_level = nlohmann::json::object();
    for (size_t i = 0; i < s.unit_level.size() && i < std::size(ControlNames); ++i) {
        if (s.unit_level[i].equal + s.unit_level[i].differ != 0) {
            unit_level[ControlNames[i]] = {{"equal", s.unit_level[i].equal}, {"differ", s.unit_level[i].differ}, {"stream_changed", s.unit_level[i].stream_changed},
                                           {"stream_changed_and_captures_differ", s.unit_level[i].stream_changed_differ}};
        }
    }
    const ControlStats& none = s.by_control[0];
    u64 aborted = 0;
    for (const auto& [tag, smp] : s.samples) {
        aborted += smp.aborted ? 1 : 0;
    }
    nlohmann::json manifest = nlohmann::json::array();
    for (const auto& m : s.manifest) {
        manifest.push_back(m);
    }
    return {{"config", {{"downstream", cfg.downstream}, {"final", cfg.final_image}, {"readers", cfg.readers}, {"consumer", ConsumerName(cfg.consumer)},
                        {"every", cfg.every}, {"shift", cfg.shift},
                        {"min_footprint", cfg.min_footprint},
                        {"tolerance", {{"threshold", cfg.thr}, {"max_abs", cfg.max_abs}, {"fraction", cfg.fraction}, {"stencil", "exact"}}}, {"dir", cfg.dir}}},
            {"downstream",
             {{"evidence",
               {{"evidence_ready", ready},
                {"rule", matrix ? "WrongMatrix and Shift caught (over tolerance) in >= 80 % of >= 5 eligible checks, and ClearOne or ClearZero likewise"
                                : "unit level (legacy snapshot vs native end): uncontrolled all equal (>= 5) and RemoveCaster caught >= 80 %; consumer: Shift and ClearOne or ClearZero caught >= 80 % of >= 5 eligible"},
                {"unit_level", unit_level}, {"gated_by_influence_probe", gated},
                {"evidence_ready_gated", matrix ? false : clear_ok && gated_ok(Control::Shift) && unit_ok_gated},
                {"no_control_eligible", none.eligible}, {"no_control_eligible_exact", none.exact}, {"no_control_eligible_fail", none.caught_tol},
                {"clear_one_rate", rate(one.caught_tol, one.eligible)}, {"clear_zero_rate", rate(zero.caught_tol, zero.eligible)}}},
              {"sensitivity", controls},
              {"mask_footprint", {{"0", s.footprint_hist[0]}, {"lt_64", s.footprint_hist[1]}, {"lt_1024", s.footprint_hist[2]}, {"lt_16384", s.footprint_hist[3]},
                                  {"ge_16384", s.footprint_hist[4]}}},
              {"planes", s.planes}, {"exact", s.planes_exact}, {"pass", s.planes_pass}, {"fail", s.planes_fail},
              {"raw", {{"texels", s.texels}, {"differing_texels", s.differing}, {"over_threshold", s.over}, {"max_abs", s.max_abs},
                       {"histogram_largest_channel_diff", {{"0", s.histogram[0]}, {"le_1_1024", s.histogram[1]}, {"le_1_255", s.histogram[2]},
                                                           {"le_2_255", s.histogram[3]}, {"le_4_255", s.histogram[4]}, {"le_16_255", s.histogram[5]},
                                                           {"le_64_255", s.histogram[6]}, {"gt_64_255", s.histogram[7]}}}}},
              {"aborted_recent", aborted}, {"skipped", s.skipped}, {"heatmaps", s.heatmaps}, {"slot_diffs", s.slot_diffs},
              {"clear_self_check", {{"probe_ok", s.probe_ok}, {"probe_mismatch_clear_did_not_reach_image", s.probe_mismatch}, {"probe_pending", s.probe_pending},
                                    {"probe_lost", s.probe_lost}, {"clear_reached_but_mask_exact", s.clear_reached_mask_exact},
                                    {"clear_reached_and_mask_changed", s.clear_reached_mask_changed}}},
              {"checks", nlohmann::json(std::vector<nlohmann::json>(s.checks.begin(), s.checks.end()))},
              {"snapshot_wait_earlier_flow", {{"waits", s.waits}, {"mean_us", s.waits ? s.wait_us_total / s.waits : 0}, {"max_us", s.wait_us_max}}},
              {"last", last}}},
            {"final", {{"counts", s.final_counts}, {"manifest", manifest},
                       {"method", "consecutive frame pairs: test = (native, legacy) slot kept, A/A = (native, native); compare offline with c8r-tools/c8v_final_pairs.py"}}},
            {"snapshots", O::SnapshotReport()},
            {"atlas_readers", Core::Vkb::WatchReport()}, // r3g6: the bindings that read the S1 slot-0 image (the consumer search)
            {"outcheck_view", "the downstream checks are Outcheck view 0x30000 | slot (raw exact verdicts in /c8 outcheck by_view)"}};
}

} // namespace Core::C8::Verify
