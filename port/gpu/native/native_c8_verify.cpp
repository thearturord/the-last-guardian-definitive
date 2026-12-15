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
#include <mutex>
#include <set>
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include "common/logging/log.h"
#include "native/native_capture.h"
#include "native/native_debug_server.h"

namespace Core::C8::Verify {
namespace {
namespace O = Core::Vkb::Stream::Outcheck;

// ------------------------------------------------------------------------------------------------ configuration
struct Config {
    bool downstream{}, final_image{};
    u32 every{8};       ///< frames per sample period (TLG_C8_VERIFY_EVERY)
    u32 wait_us{4000};  ///< the light mask's wait for the slot snapshot of its frame (TLG_C8_VERIFY_WAIT_US)
    float thr{2.0f / 255.0f}, max_abs{8.0f / 255.0f}, fraction{0.001f}; ///< TLG_C8_VERIFY_TOL=thr,max,fraction (normalized units)
    std::string dir{"log/c8_verify"}; ///< heat maps, screenshots, manifest (TLG_C8_VERIFY_DIR)
};
const Config& Cfg() {
    static const Config c = [] {
        Config k;
        const char* e = std::getenv("TLG_C8_VERIFY");
        const std::string mode = e != nullptr ? e : "";
        k.downstream = mode.find("downstream") != std::string::npos || mode == "all";
        k.final_image = mode.find("final") != std::string::npos || mode == "all";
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
/// The frame's role. Downstream: phase 0 of each period. Final image: phases 2 and 3 (a pair of consecutive frames). The downstream sample number d
/// = frame / every picks the control: d % 6 == 3 WrongMatrix, 4 Shift, 5 RemoveCaster (others none).
enum class Role : u8 { None, Downstream, FinalFirst, FinalSecond };
Role RoleOf(u64 frame) {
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
enum class Control : u8 { None, WrongMatrix, Shift, RemoveCaster, Count };
constexpr const char* ControlNames[] = {"none", "wrong_matrix", "shift_8", "remove_caster"};
Control ControlOf(u64 frame) {
    const u64 d = frame / Cfg().every;
    return d % 6 == 3 ? Control::WrongMatrix : d % 6 == 4 ? Control::Shift : d % 6 == 5 ? Control::RemoveCaster : Control::None;
}

// ------------------------------------------------------------------------------------------------ state
struct Entry {
    u64 frame{};
    u64 handle{};        ///< the legacy snapshot (0: skipped)
    u64 dsv_view_id{};
    u64 seq{};
    Control control{};
    bool consumed{};
    const char* skipped{};
};
struct Record {
    u64 tag{}, frame{}, seq{};
    u32 slot{};
    Control control{};
    std::string plane;
    bool exact{}, pass{};
    u64 texels{}, differing{}, over{}, changed_vs_before{};
    float max_abs{}, mean_abs{};
    std::string heatmap;
};
struct Sample {
    u64 frame{}, seq{};
    u32 slot{};
    Control control{};
    bool aborted{};
    const char* why{};
    u32 planes{}, planes_failed{};
};
struct State {
    std::mutex m;
    std::condition_variable cv;
    std::map<u32, Entry> slots; ///< by slot: the newest legacy snapshot
    std::map<u64, Sample> samples; ///< by tag, until its planes were compared (bounded)
    u64 next_tag{1};
    std::map<std::string, u64> skipped;
    std::array<u64, 8> histogram{}; ///< largest channel difference: 0, <=1/1024, <=1/255, <=2/255, <=4/255, <=16/255, <=64/255, more
    u64 planes{}, planes_exact{}, planes_pass{}, planes_fail{}, texels{}, differing{}, over{}, heatmaps{};
    float max_abs{};
    std::array<std::array<u64, 4>, static_cast<size_t>(Control::Count)> by_control{}; ///< per control: checks, failing (caught), passing (missed), exact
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
    for (u64 i = 0; i < count; ++i) {
        const u8* r = v.ref + i * v.texel;
        const u8* n = v.native + i * v.texel;
        rec.changed_vs_before += std::memcmp(r, v.before + i * v.texel, v.texel) != 0 ? 1 : 0;
        if (std::memcmp(r, n, v.texel) == 0) {
            ++hist[0];
            continue;
        }
        ++rec.differing;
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
    const float max_allowed = v.stencil ? 0.0f : cfg.max_abs;
    const double frac_allowed = v.stencil ? 0.0 : cfg.fraction;
    rec.pass = rec.exact || (decodable && rec.max_abs <= max_allowed && static_cast<double>(rec.over) <= frac_allowed * static_cast<double>(count));
    std::scoped_lock lock{s.m};
    auto it = s.samples.find(rec.tag);
    const bool aborted = it != s.samples.end() && it->second.aborted;
    rec.control = it != s.samples.end() ? it->second.control : Control::None;
    if (aborted) {
        ++s.skipped["aborted_compare_ignored"];
        return;
    }
    if (!rec.pass && s.heatmaps < 16 && !heat.empty()) {
        rec.heatmap = fmt::format("{}/heat_f{}_s{}_{}_{}.pgm", cfg.dir, rec.frame, rec.seq, ControlNames[static_cast<size_t>(rec.control)], v.stencil ? "stencil" : "plane");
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
    auto& bc = s.by_control[static_cast<size_t>(rec.control)];
    ++bc[0];
    ++bc[rec.pass ? 2 : 1];
    bc[3] += rec.exact ? 1 : 0;
    if (it != s.samples.end()) {
        ++it->second.planes;
        it->second.planes_failed += rec.pass ? 0 : 1;
    }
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
                                    "dual run (legacy slot vs native slot), raw and toleranced differences, controls, heat maps; final-image frame pairs manifest",
                                    [](const Core::DebugServer::Params&) -> nlohmann::json { return Report(); });
    });
}

// ------------------------------------------------------------------------------------------------ spot outcheck side
bool WantSlot(u32 slot) {
    if (slot != 0 || (!Cfg().downstream && !Cfg().final_image)) {
        return false;
    }
    RegisterEndpoint();
    return RoleOf(Frame()) != Role::None;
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
        Entry& e = s.slots[slot];
        if (e.handle != 0 && !e.consumed) {
            O::SnapshotDrop(e.handle); // (an older snapshot the light mask never took)
            ++s.skipped["snapshot_not_consumed"];
        }
        e = Entry{.frame = f, .handle = handle, .dsv_view_id = dsv_view_id, .seq = version_seq,
                  .control = control == SpotControl::RemoveCaster ? Control::RemoveCaster
                             : ControlOf(f) == Control::RemoveCaster ? Control::None // (the spot side did not apply it: no control claimed)
                                                                     : ControlOf(f),
                  .skipped = handle == 0 ? why : nullptr};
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
        Entry& e = s.slots[slot];
        if (e.handle != 0 && !e.consumed) {
            O::SnapshotDrop(e.handle);
        }
        e = Entry{.frame = Frame(), .skipped = why != nullptr ? why : "spot_outcheck_skipped"};
        ++s.skipped[e.skipped];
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
bool WantLightMask(u32 index) {
    return index == 0 && Cfg().downstream && RoleOf(Frame()) == Role::Downstream;
}
void LightMaskDownstream(u32 index, u64 atlas_srv_view_id, std::span<const O::Target> targets, DrawFn draw, void* ctx) {
    RegisterEndpoint();
    const Config& cfg = Cfg();
    State& s = S();
    const u64 f = Frame();
    Entry e;
    {
        std::unique_lock lock{s.m};
        Entry& slot = s.slots[index];
        if (slot.frame != f) { // the worker's spot outcheck of this frame has not registered yet: a bounded wait (verification runs only)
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
            ++s.skipped["second_consumer_call"]; // (one dual run per frame and slot: the first call)
            return;
        }
        if (now.handle == 0) {
            ++s.skipped["snapshot_missing"];
            now.consumed = true;
            return;
        }
        now.consumed = true;
        e = now;
    }
    const auto drop_legacy = [&] { O::SnapshotDrop(e.handle); };
    if (!O::SnapshotSameImage(e.handle, atlas_srv_view_id, false) && !O::SnapshotSameImage(e.handle, atlas_srv_view_id, true)) {
        Skip("atlas_image_differs"); // (the consumer samples another image than the slot the S1 view drew: index != slot, or the SRV is not resolvable)
        drop_legacy();
        return;
    }
    const char* why = nullptr;
    const u64 native_save = O::SnapshotTake(e.dsv_view_id, true, 0, why); // the native slot contents (the frame's), to put back
    if (native_save == 0) {
        Skip(why != nullptr ? why : "native_save_refused");
        drop_legacy();
        return;
    }
    u64 tag = 0;
    {
        std::scoped_lock lock{s.m};
        tag = s.next_tag++;
        s.samples[tag] = Sample{.frame = f, .seq = e.seq, .slot = index, .control = e.control};
        while (s.samples.size() > 64) {
            s.samples.erase(s.samples.begin());
        }
    }
    const O::Meta meta{.frame = f, .view = 0x30000u | index, .seq = e.seq, .control = e.control != Control::None, .tolerant = &Tolerant, .tag = tag,
                       .restore_after = true};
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
    // R: the consumer over the legacy slot
    if (!O::SnapshotPut(e.handle, e.dsv_view_id, true, 0, 0, 0, why)) {
        fail("put_legacy_refused");
    } else if (!draw(ctx, false)) {
        fail("draw_failed_reference");
    }
    O::Reference(check); // (R; the targets get S0 back)
    // N: the consumer over the native slot (a control changes it on purpose)
    const s32 shift = e.control == Control::Shift ? 8 : 0;
    if (!O::SnapshotPut(native_save, e.dsv_view_id, true, shift, 0, 0, why)) {
        fail("put_native_refused");
    } else if (ok && !draw(ctx, e.control == Control::WrongMatrix)) {
        fail("draw_failed_native");
    }
    O::Finish(check); // (N; the targets get S0 back: the real call runs on unchanged targets)
    if (shift != 0 && !O::SnapshotPut(native_save, e.dsv_view_id, true, 0, 0, 0, why)) {
        LOG_ERROR(Render_Vulkan, "c8 verify: the native slot could not be put back after the shift control ({})", why != nullptr ? why : "?");
        fail("restore_after_shift_refused");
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
                        {"exact", r.exact}, {"pass", r.pass}, {"texels", r.texels}, {"differing", r.differing}, {"over_threshold", r.over},
                        {"max_abs", r.max_abs}, {"mean_abs", r.mean_abs}, {"consumer_changed_texels", r.changed_vs_before}, {"heatmap", r.heatmap}});
    }
    nlohmann::json controls = nlohmann::json::object();
    for (size_t i = 0; i < s.by_control.size(); ++i) {
        const auto& b = s.by_control[i];
        if (i == 0) {
            controls["none"] = {{"planes", b[0]}, {"fail", b[1]}, {"pass", b[2]}, {"exact", b[3]}};
        } else {
            controls[ControlNames[i]] = {{"planes", b[0]}, {"caught_fail", b[1]}, {"missed_pass", b[2]}, {"exact_missed", b[3]}};
        }
    }
    u64 aborted = 0;
    for (const auto& [tag, smp] : s.samples) {
        aborted += smp.aborted ? 1 : 0;
    }
    nlohmann::json manifest = nlohmann::json::array();
    for (const auto& m : s.manifest) {
        manifest.push_back(m);
    }
    return {{"config", {{"downstream", cfg.downstream}, {"final", cfg.final_image}, {"every", cfg.every}, {"wait_us", cfg.wait_us},
                        {"tolerance", {{"threshold", cfg.thr}, {"max_abs", cfg.max_abs}, {"fraction", cfg.fraction}, {"stencil", "exact"}}}, {"dir", cfg.dir}}},
            {"downstream",
             {{"planes", s.planes}, {"exact", s.planes_exact}, {"pass", s.planes_pass}, {"fail", s.planes_fail},
              {"raw", {{"texels", s.texels}, {"differing_texels", s.differing}, {"over_threshold", s.over}, {"max_abs", s.max_abs},
                       {"histogram_largest_channel_diff", {{"0", s.histogram[0]}, {"le_1_1024", s.histogram[1]}, {"le_1_255", s.histogram[2]},
                                                           {"le_2_255", s.histogram[3]}, {"le_4_255", s.histogram[4]}, {"le_16_255", s.histogram[5]},
                                                           {"le_64_255", s.histogram[6]}, {"gt_64_255", s.histogram[7]}}}}},
              {"by_control", controls}, {"aborted_recent", aborted}, {"skipped", s.skipped}, {"heatmaps", s.heatmaps},
              {"snapshot_wait", {{"waits", s.waits}, {"mean_us", s.waits ? s.wait_us_total / s.waits : 0}, {"max_us", s.wait_us_max}}},
              {"last", last}}},
            {"final", {{"counts", s.final_counts}, {"manifest", manifest},
                       {"method", "consecutive frame pairs: test = (native, legacy) slot kept, A/A = (native, native); compare offline with c8r-tools/c8v_final_pairs.py"}}},
            {"snapshots", O::SnapshotReport()},
            {"outcheck_view", "the downstream checks are Outcheck view 0x30000 | slot (raw exact verdicts in /c8 outcheck by_view)"}};
}

} // namespace Core::C8::Verify
