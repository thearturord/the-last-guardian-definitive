// SPDX-License-Identifier: GPL-2.0-or-later
// C8 mode selector, coverage counters and differential checker: see native_c8.h. Off unless TLG_C8_MODE is set.
// Standalone check: g++ -std=c++20 -DC8_STANDALONE_TEST -I<port>/gpu -I<port>/gpu/shadps4 -I<nlohmann include> native_c8.cpp && ./a.out

#ifndef C8_STANDALONE_TEST
#include "native/native_c8_graph.h" // (rev3: the /c8_graph endpoint)
#include "native/native_c8_view.h"  // (rev3: the /c8_view endpoints)
#include "native/native_c8_verify.h" // (rev3: /c8_verify)
#endif
#include "native/native_c8.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <optional>
#include <thread>
#include <string>
#include <utility>
#include <nlohmann/json.hpp>

#ifndef C8_STANDALONE_TEST
#include "native/native_debug_server.h"
#endif

namespace Core::C8 {
namespace {

constexpr size_t PassCount = static_cast<size_t>(Pass::Count);
constexpr size_t CounterCount = static_cast<size_t>(Counter::Count);
constexpr size_t LegacyCount = static_cast<size_t>(LegacyKind::Count);
constexpr size_t ScopeCount = static_cast<size_t>(LegacyScope::Count);
constexpr size_t AdapterCount = static_cast<size_t>(AdapterKind::Count);
constexpr size_t ControlCount = static_cast<size_t>(Control::Count);
constexpr u32 FallbackSlots = 32;
constexpr u32 CoverageKinds = 16;
constexpr u32 LastMismatches = 4;
constexpr u64 ControlsEvery = 256;
constexpr size_t NotFound = static_cast<size_t>(-1);

constexpr const char* PassNames[] = {"decal", "spot", "light_mask", "gbuffer", "zpass", "tile_cull", "forward", "instancing", "post", "deferred_decal", "gbuffer_mode1", "skin", "wet", "particles", "a4f"};
constexpr const char* CounterNames[] = {"views_attempted", "views_eligible",  "views_fallback", "views_executed_native", "views_verified",  "views_mismatched",
                                        "views_unresolved", "draws_native",    "draws_reference", "controls_run",        "controls_caught", "controls_not_applicable"};
constexpr const char* LegacyNames[] = {"ctx_write",      "update_subresource", "find_variant", "set_index_buffer", "inline_draw_hook",
                                       "recapture",      "handle_lookup",      "forward_prologue", "engine_loop"};
constexpr const char* ScopeNames[] = {"native_instance", "fallback", "reference"};
constexpr const char* AdapterNames[] = {"find_variant", "default_lookup", "frame_ring", "update_subresource", "group_publish", "atlas_clear", "view_constants",
                                        "decompress_depth", "view_lookup", "resource_set", "group_bind", "ctx_setter",
                                        "forward_prologue", "special_token", "variant_cache", "clear_rtv", "texture_lookup", "context_wait",
                                        "pm4_packet", "readback", "special_table"};
constexpr const char* ControlNames[] = {"drop_draw", "stale_generation", "swap_draws", "flip_const_byte", "wrong_binding_offset", "flip_effect"};
constexpr const char* KindNames[] = {"none", "identity", "field", "reorder", "missing", "extra", "side_effect", "unresolved"};
static_assert(std::size(PassNames) == PassCount);
static_assert(std::size(CounterNames) == CounterCount);
static_assert(std::size(LegacyNames) == LegacyCount);
static_assert(std::size(ScopeNames) == ScopeCount);
static_assert(std::size(AdapterNames) == AdapterCount);
static_assert(std::size(ControlNames) == ControlCount);
static_assert(std::size(KindNames) == static_cast<size_t>(MismatchKind::Unresolved) + 1);

// ---- Configuration (read once).

struct Config {
    RunMode mode = RunMode::Off;
    u32 pass_mask = 0;
    bool mode_invalid = false;
    bool passes_set = false;
    std::string mode_env, passes_env;
    std::vector<std::string> unknown_passes;
};

std::string Lower(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}
std::string Trim(const std::string& s) {
    const size_t b = s.find_first_not_of(" \t");
    if (b == std::string::npos) {
        return {};
    }
    const size_t e = s.find_last_not_of(" \t");
    return s.substr(b, e - b + 1);
}

Config Load() {
    Config c;
    if (const char* e = std::getenv("TLG_C8_MODE")) {
        c.mode_env = e;
        const std::string v = Lower(Trim(c.mode_env));
        if (v == "verify") {
            c.mode = RunMode::Verify;
        } else if (v == "pilot") {
            c.mode = RunMode::Pilot;
        } else if (v == "outcheck") {
            c.mode = RunMode::Outcheck;
        } else if (!(v.empty() || v == "off" || v == "0")) {
            c.mode_invalid = true; // an unknown word keeps the mode off
        }
    }
    // `all`: every family but tile_cull (C8f: by name only until its pilot is verified, so that `all` runs stay the graphics evidence they were)
    // (C8g: forward too, until its pilot is verified)
    // (C8h: instancing too, until its pilot is verified)
    constexpr u32 all = ((1u << PassCount) - 1) & ~(1u << static_cast<u32>(Pass::TileCull)) & ~(1u << static_cast<u32>(Pass::Forward)) &
                        ~(1u << static_cast<u32>(Pass::Instancing)) & ~(1u << static_cast<u32>(Pass::Post)) & // (C8j: post too)
                        ~(1u << static_cast<u32>(Pass::DeferredDecal)) & // (C8k: the deferred decals too)
                        ~(1u << static_cast<u32>(Pass::GBufferMode1)) & ~(1u << static_cast<u32>(Pass::Skin)) & ~(1u << static_cast<u32>(Pass::Wet)) & // (C8l mode 1, C8 async families)
                        ~(1u << static_cast<u32>(Pass::Particles)) & // (C8p: the particle simulation tail)
                        ~(1u << static_cast<u32>(Pass::A4f)); // (C8r: the A4f render jobs, by name only)
    const char* p = std::getenv("TLG_C8_PASSES");
    if (p == nullptr) {
        c.pass_mask = 1u << static_cast<u32>(Pass::Decal); // (C8b's set: the C8c families only by name, so that a C8b run is unchanged)
        return c;
    }
    c.passes_set = true;
    c.passes_env = p;
    size_t start = 0;
    while (start <= c.passes_env.size()) {
        size_t comma = c.passes_env.find(',', start);
        if (comma == std::string::npos) {
            comma = c.passes_env.size();
        }
        const std::string name = Lower(Trim(c.passes_env.substr(start, comma - start)));
        start = comma + 1;
        if (name.empty()) {
            continue;
        }
        if (name == "all") {
            c.pass_mask = all;
            continue;
        }
        bool found = false;
        for (size_t i = 0; i < PassCount; ++i) {
            if (name == PassNames[i]) {
                c.pass_mask |= 1u << i;
                found = true;
            }
        }
        if (!found) {
            c.unknown_passes.push_back(name);
        }
    }
    return c;
}

const Config& Cfg() {
    static const Config config = Load();
    return config;
}

// ---- State.

struct FallbackEntry {
    std::atomic<const char*> name{nullptr};
    std::atomic<u64> n{0};
};

struct PassState {
    std::array<std::atomic<u64>, CounterCount> counters{};
    std::array<std::array<std::atomic<u64>, LegacyCount>, ScopeCount> legacy{};
    std::array<std::atomic<u64>, AdapterCount> adapters{};
    std::array<FallbackEntry, FallbackSlots> fallbacks{};
    std::atomic<u64> fallback_overflow{0};
    // Coverage by view type: attempted instances and their draws, eligible instances and their draws
    std::array<std::atomic<u64>, CoverageKinds> cov_views{}, cov_draws{}, cov_native_views{}, cov_native_draws{};
};

struct Slot {
    bool used = false;
    PassIdentity id;
    u64 seq = 0;
    std::optional<PassRecord> side[2];
};

struct State {
    std::array<PassState, PassCount> pass{};

    std::mutex sink_mutex; // guards slots and next_seq
    std::array<Slot, MaxOutstanding> slots{};
    u64 next_seq = 0;
    std::atomic<u64> submitted_ref{0}, submitted_cand{0}, ignored{0}, compared{0}, duplicates{0}, abandoned{0};
    std::atomic<u64> evicted_waiting_ref{0}, evicted_waiting_cand{0}; // dropped at the cap: which side never came
    std::atomic<u64> verified_pairs{0};
    std::atomic<u64> effects_compared{0}; // boundary entries in verified-or-compared reference records
    std::atomic<u64> verified_empty{0}; // equal because both sides issued no draw: not evidence, never a control sample

    std::mutex result_mutex; // guards the fields below
    std::array<Mismatch, LastMismatches> last{};
    u32 last_count = 0, last_next = 0;
    // per family (one family's mismatches cannot push out another's): its first LastMismatches (kept) and its newest LastMismatches (a ring)
    std::array<std::array<Mismatch, LastMismatches>, PassCount> fam_first{}, fam_last{};
    std::array<u32, PassCount> fam_first_count{}, fam_last_count{}, fam_last_next{};
    std::optional<SelfTestResult> synthetic, real;
    PassIdentity real_id;
    u64 self_tests = 0;
    bool self_tests_ok = true; // every self test so far
};

State& S() {
    static State state;
    return state;
}

PassState& P(Pass pass) {
    const size_t i = static_cast<size_t>(pass);
    return S().pass[i < PassCount ? i : 0];
}

std::string Hex(u64 v) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(v));
    return buf;
}

// ---- Compare helpers.

struct Diff {
    const char* field = nullptr;
    u32 index = 0;
    u64 ref = 0, cand = 0;
};

/// The first content field that differs (identity and ordinal not looked at).
bool FieldDiff(const DrawRecord& a, const DrawRecord& b, Diff& d) {
    const auto set = [&d](const char* field, u32 index, u64 r, u64 c) {
        d = Diff{field, index, r, c};
        return true;
    };
    if (a.vs != b.vs) {
        return set("vs", 0, a.vs, b.vs);
    }
    if (a.ps != b.ps) {
        return set("ps", 0, a.ps, b.ps);
    }
    if (a.state_count != b.state_count) {
        return set("state.count", 0, a.state_count, b.state_count);
    }
    const u32 words = std::min<u32>(a.state_count, MaxStateWords);
    for (u32 i = 0; i < words; ++i) {
        if (a.state[i] != b.state[i]) {
            return set("state.word", i, a.state[i], b.state[i]);
        }
    }
    if (a.state_total != b.state_total) {
        return set("state.total", 0, a.state_total, b.state_total);
    }
    if (a.state_hash != b.state_hash) {
        return set("state.hash", 0, a.state_hash, b.state_hash);
    }
    if (a.binding_count != b.binding_count) {
        return set("binding.count", 0, a.binding_count, b.binding_count);
    }
    const u32 binds = std::min<u32>(a.binding_count, MaxBindings);
    for (u32 i = 0; i < binds; ++i) {
        const Binding& x = a.bindings[i];
        const Binding& y = b.bindings[i];
        if (x.slot != y.slot) {
            return set("binding.slot", i, x.slot, y.slot);
        }
        if (x.kind != y.kind) {
            return set("binding.kind", i, x.kind, y.kind);
        }
        if (x.handle != y.handle) {
            return set("binding.handle", i, x.handle, y.handle);
        }
        if (x.generation != y.generation) {
            return set("binding.generation", i, x.generation, y.generation);
        }
        if (x.offset != y.offset) {
            return set("binding.offset", i, x.offset, y.offset);
        }
        if (x.size != y.size) {
            return set("binding.size", i, x.size, y.size);
        }
    }
    if (a.const_size != b.const_size) {
        return set("constants.size", 0, a.const_size, b.const_size);
    }
    const u32 head = std::min<u32>(a.const_size, ConstHeadBytes);
    for (u32 i = 0; i < head; ++i) {
        if (a.const_head[i] != b.const_head[i]) {
            return set("constants.byte", i, a.const_head[i], b.const_head[i]);
        }
    }
    if (a.const_hash != b.const_hash) {
        if (a.range_count != 0 && a.range_count == b.range_count) { // C8d: the first range whose hash differs (its offset: Locate names it)
            for (u32 r = 0; r < a.range_count; ++r) {
                if (a.range_at[r] != b.range_at[r]) {
                    break;
                }
                if (a.range_hash[r] != b.range_hash[r]) {
                    return set("constants.hash", a.range_at[r] + 4, a.const_hash, b.const_hash);
                }
            }
        }
        return set("constants.hash", 0, a.const_hash, b.const_hash);
    }
    if (a.args.vertices != b.args.vertices) {
        return set("args.vertices", 0, a.args.vertices, b.args.vertices);
    }
    if (a.args.instances != b.args.instances) {
        return set("args.instances", 0, a.args.instances, b.args.instances);
    }
    if (a.args.first != b.args.first) {
        return set("args.first", 0, a.args.first, b.args.first);
    }
    if (a.args.groups_z != b.args.groups_z) { // C8f: dispatches (draws keep 0 on both sides)
        return set("args.groups_z", 0, a.args.groups_z, b.args.groups_z);
    }
    if (a.args.kind != b.args.kind) {
        return set("args.kind", 0, static_cast<u64>(a.args.kind), static_cast<u64>(b.args.kind));
    }
    if (a.overflow != b.overflow) {
        return set("overflow", 0, a.overflow ? 1 : 0, b.overflow ? 1 : 0);
    }
    return false;
}

/// True when the next draws (up to 4) of `a` from `ai` and of `b` from `bi` have the same content.
bool Aligned(const std::vector<DrawRecord>& a, size_t ai, const std::vector<DrawRecord>& b, size_t bi) {
    if (ai >= a.size() || bi >= b.size()) {
        return false;
    }
    const size_t n = std::min<size_t>({4, a.size() - ai, b.size() - bi});
    for (size_t t = 0; t < n; ++t) {
        if (!SameContent(a[ai + t], b[bi + t])) {
            return false;
        }
    }
    return true;
}

size_t Find(const std::vector<DrawRecord>& v, const DrawRecord& d, size_t skip) {
    for (size_t j = 0; j < v.size(); ++j) {
        if (j != skip && SameContent(v[j], d)) {
            return j;
        }
    }
    return NotFound;
}

// ---- Controls.

struct Expect {
    MismatchKind kind;
    const char* field_prefix; // nullptr: any field
};
constexpr Expect Expected[] = {
    {MismatchKind::Missing, nullptr},             // drop_draw
    {MismatchKind::Field, "binding.generation"},  // stale_generation
    {MismatchKind::Reorder, nullptr},             // swap_draws
    {MismatchKind::Field, "constants."},          // flip_const_byte
    {MismatchKind::Field, "binding.offset"},      // wrong_binding_offset
    {MismatchKind::SideEffect, "effects."},       // flip_effect (the pass boundary)
};
static_assert(std::size(Expected) == ControlCount);

bool Caught(Control control, const Mismatch& m) {
    const Expect& e = Expected[static_cast<size_t>(control)];
    if (m.kind != e.kind) {
        return false;
    }
    return e.field_prefix == nullptr || std::strncmp(m.field, e.field_prefix, std::strlen(e.field_prefix)) == 0;
}

nlohmann::json SelfTestJson(const SelfTestResult& r) {
    nlohmann::json controls = nlohmann::json::array();
    for (size_t i = 0; i < ControlCount; ++i) {
        const ControlResult& c = r.controls[i];
        nlohmann::json j = {{"control", ControlNames[i]}, {"applied", c.applied}, {"detected", c.detected}, {"caught", c.caught}};
        if (c.applied) {
            j["mismatch"] = ToJson(c.mismatch);
        }
        controls.push_back(std::move(j));
    }
    return {{"ok", r.ok}, {"baseline_equal", r.baseline_equal}, {"run", r.run}, {"caught", r.caught}, {"not_applicable", r.not_applicable}, {"controls", controls}};
}

nlohmann::json IdJson(const PassIdentity& id) {
    return {{"pass", PassName(id.pass)}, {"image", id.image}, {"epoch", id.epoch}, {"frame", id.frame}, {"view", Hex(id.view)}, {"pass_index", id.pass_index}};
}

// ---- Sink.

void CompareAndNote(const PassRecord& ref, const PassRecord& cand) {
    State& s = S();
    const Pass pass = ref.id.pass;
    s.compared.fetch_add(1, std::memory_order_relaxed);
    const Mismatch m = Compare(ref, cand);
    s.effects_compared.fetch_add(ref.effects.size(), std::memory_order_relaxed);
    if (m.kind == MismatchKind::None && ref.draws.empty() && cand.draws.empty()) {
        // Equal because neither side drew (the effects, if any, were equal too): not evidence, and never a control sample (a control on it would run nothing)
        s.verified_empty.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (m.kind == MismatchKind::None) {
        Count(pass, Counter::ViewsVerified);
        // The controls on a copy of a real record: the first verified pair of the launch and every 256th after it.
        if (s.verified_pairs.fetch_add(1, std::memory_order_relaxed) % ControlsEvery == 0) {
            SelfTest(&ref);
        }
        return;
    }
    if (m.kind == MismatchKind::Unresolved) {
        Count(pass, Counter::ViewsUnresolved);
        return;
    }
    Count(pass, Counter::ViewsMismatched);
    std::scoped_lock lock{s.result_mutex};
    s.last[s.last_next] = m;
    s.last_next = (s.last_next + 1) % LastMismatches;
    s.last_count = std::min(s.last_count + 1, LastMismatches);
    if (const size_t f = static_cast<size_t>(pass); f < PassCount) {
        if (s.fam_first_count[f] < LastMismatches) {
            s.fam_first[f][s.fam_first_count[f]++] = m;
        }
        s.fam_last[f][s.fam_last_next[f]] = m;
        s.fam_last_next[f] = (s.fam_last_next[f] + 1) % LastMismatches;
        s.fam_last_count[f] = std::min(s.fam_last_count[f] + 1, LastMismatches);
    }
}

void SubmitImpl(Side side, PassRecord&& record) {
    State& s = S();
    const u32 si = side == Side::Reference ? 0 : 1;
    (si == 0 ? s.submitted_ref : s.submitted_cand).fetch_add(1, std::memory_order_relaxed);
    std::optional<PassRecord> ref, cand;
    {
        std::scoped_lock lock{s.sink_mutex};
        Slot* match = nullptr;
        Slot* free_slot = nullptr;
        Slot* oldest = nullptr;
        for (Slot& slot : s.slots) {
            if (!slot.used) {
                if (free_slot == nullptr) {
                    free_slot = &slot;
                }
                continue;
            }
            if (slot.id == record.id) {
                match = &slot;
                break;
            }
            if (oldest == nullptr || slot.seq < oldest->seq) {
                oldest = &slot;
            }
        }
        if (match != nullptr) {
            if (match->side[si].has_value()) {
                s.duplicates.fetch_add(1, std::memory_order_relaxed); // the same side twice for one instance: the second is dropped
                return;
            }
            match->side[si] = std::move(record);
            if (match->side[0].has_value() && match->side[1].has_value()) {
                ref = std::move(match->side[0]);
                cand = std::move(match->side[1]);
                *match = Slot{};
            }
        } else {
            if (free_slot == nullptr) {
                // At the cap: the oldest waiting instance is dropped (its other side never came).
                (oldest->side[0].has_value() ? s.evicted_waiting_cand : s.evicted_waiting_ref).fetch_add(1, std::memory_order_relaxed);
                *oldest = Slot{};
                free_slot = oldest;
            }
            free_slot->used = true;
            free_slot->id = record.id;
            free_slot->seq = s.next_seq++;
            free_slot->side[si] = std::move(record);
        }
    }
    if (ref.has_value() && cand.has_value()) {
        CompareAndNote(*ref, *cand); // outside the sink lock
    }
}

} // namespace

// ---------------------------------------------------------------------------------------------------------------------------------------------------------
// Mode selector.

RunMode Mode() {
    static const RunMode mode = [] {
        const RunMode m = Cfg().mode;
#ifndef C8_STANDALONE_TEST
        const bool view_on = Core::C8::View::On();
#else
        const bool view_on = false;
#endif
        if (m != RunMode::Off || view_on) { // (rev3: the spot view's endpoints with TLG_C8_SPOT_VIEW=1 alone too)
            RegisterEndpoint();
        }
        return m;
    }();
    return mode;
}

const char* ModeName(RunMode mode) {
    switch (mode) {
    case RunMode::Verify:
        return "verify";
    case RunMode::Pilot:
        return "pilot";
    case RunMode::Outcheck:
        return "outcheck";
    default:
        return "off";
    }
}

bool PassOn(Pass pass) {
    const size_t i = static_cast<size_t>(pass);
    return Mode() != RunMode::Off && i < PassCount && (Cfg().pass_mask & (1u << i)) != 0;
}
bool VerifyOn(Pass pass) {
    return (Mode() == RunMode::Verify || Mode() == RunMode::Outcheck) && PassOn(pass);
}
bool PilotOn(Pass pass) {
    return Mode() == RunMode::Pilot && PassOn(pass);
}
bool OutcheckOn(Pass pass) {
    return Mode() == RunMode::Outcheck && PassOn(pass);
}
namespace {
std::atomic<nlohmann::json (*)()> g_outcheck_report{nullptr};
} // namespace

namespace {
std::atomic<bool> g_live{true};
} // namespace
void SetLive(bool on) {
    g_live.store(on, std::memory_order_relaxed);
}
bool Live() {
    return g_live.load(std::memory_order_relaxed);
}
void SetOutcheckReport(nlohmann::json (*report)()) {
    g_outcheck_report.store(report, std::memory_order_release);
}
const char* PassName(Pass pass) {
    const size_t i = static_cast<size_t>(pass);
    return i < PassCount ? PassNames[i] : "invalid";
}

// ---------------------------------------------------------------------------------------------------------------------------------------------------------
// Counters.

void Count(Pass pass, Counter counter, u64 n) {
    const size_t c = static_cast<size_t>(counter);
    if (c < CounterCount) {
        P(pass).counters[c].fetch_add(n, std::memory_order_relaxed);
    }
}
u64 Get(Pass pass, Counter counter) {
    const size_t c = static_cast<size_t>(counter);
    return c < CounterCount ? P(pass).counters[c].load(std::memory_order_relaxed) : 0;
}
void NoteLegacy(Pass pass, LegacyKind kind, u64 n, LegacyScope scope) {
    const size_t k = static_cast<size_t>(kind), sc = static_cast<size_t>(scope);
    if (k < LegacyCount && sc < ScopeCount) {
        P(pass).legacy[sc][k].fetch_add(n, std::memory_order_relaxed);
    }
}
u64 GetLegacy(Pass pass, LegacyKind kind, LegacyScope scope) {
    const size_t k = static_cast<size_t>(kind), sc = static_cast<size_t>(scope);
    return k < LegacyCount && sc < ScopeCount ? P(pass).legacy[sc][k].load(std::memory_order_relaxed) : 0;
}
void NoteAdapter(Pass pass, AdapterKind kind, u64 n) {
    const size_t k = static_cast<size_t>(kind);
    if (k < AdapterCount) {
        P(pass).adapters[k].fetch_add(n, std::memory_order_relaxed);
    }
}
u64 GetAdapter(Pass pass, AdapterKind kind) {
    const size_t k = static_cast<size_t>(kind);
    return k < AdapterCount ? P(pass).adapters[k].load(std::memory_order_relaxed) : 0;
}

void Fallback(Pass pass, const char* reason) {
    if (reason == nullptr) {
        reason = "unspecified";
    }
    PassState& ps = P(pass);
    ps.counters[static_cast<size_t>(Counter::ViewsFallback)].fetch_add(1, std::memory_order_relaxed);
    for (FallbackEntry& e : ps.fallbacks) {
        const char* cur = e.name.load(std::memory_order_acquire);
        if (cur == nullptr) {
            // Claim the free entry; when another thread wins, `cur` holds its reason and is checked below.
            if (e.name.compare_exchange_strong(cur, reason, std::memory_order_acq_rel, std::memory_order_acquire)) {
                e.n.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        if (cur == reason || std::strcmp(cur, reason) == 0) {
            e.n.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    ps.fallback_overflow.fetch_add(1, std::memory_order_relaxed);
}

void NoteCoverage(Pass pass, u32 kind, u64 draws, bool native, u64 native_draws) {
    PassState& ps = P(pass);
    const u32 k = std::min(kind, CoverageKinds - 1);
    ps.cov_views[k].fetch_add(1, std::memory_order_relaxed);
    ps.cov_draws[k].fetch_add(draws, std::memory_order_relaxed);
    if (native) {
        ps.cov_native_views[k].fetch_add(1, std::memory_order_relaxed);
        ps.cov_native_draws[k].fetch_add(native_draws, std::memory_order_relaxed);
    }
}

u64 GetFallback(Pass pass, const char* reason) {
    if (reason == nullptr) {
        reason = "unspecified";
    }
    for (const FallbackEntry& e : P(pass).fallbacks) {
        const char* cur = e.name.load(std::memory_order_acquire);
        if (cur == nullptr) {
            break;
        }
        if (cur == reason || std::strcmp(cur, reason) == 0) {
            return e.n.load(std::memory_order_relaxed);
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------------------------------------------------------------------------------------
// Records.

u64 Hash64(const void* data, size_t size, u64 seed) {
    const auto* b = static_cast<const u8*>(data);
    u64 h = seed;
    for (size_t i = 0; i < size; ++i) {
        h ^= b[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

void DrawRecord::SetState(const u32* words, u32 count) {
    if (words == nullptr) {
        count = 0;
    }
    state_total = count;
    state_hash = Hash64(words, static_cast<size_t>(count) * sizeof(u32));
    state_count = static_cast<u8>(std::min<u32>(count, MaxStateWords));
    state.fill(0);
    if (state_count != 0) {
        std::memcpy(state.data(), words, state_count * sizeof(u32));
    }
}

void DrawRecord::SetConstants(const void* data, u32 size) {
    if (data == nullptr) {
        size = 0;
    }
    const_size = size;
    const_hash = Hash64(data, size);
    const_head.fill(0);
    const u32 n = std::min<u32>(size, ConstHeadBytes);
    if (n != 0) {
        std::memcpy(const_head.data(), data, n);
    }
    // C8d: the ranges, when the bytes are exactly a sequence of [u32 size][bytes]
    range_count = 0;
    const u8* p = static_cast<const u8*>(data);
    u32 at = 0, count = 0;
    std::array<u32, MaxConstRanges> ats{};
    std::array<u64, MaxConstRanges> hashes{};
    while (p != nullptr && at < size && count < MaxConstRanges && size - at >= 4) {
        u32 len;
        std::memcpy(&len, p + at, 4);
        if (len > size - at - 4) {
            break;
        }
        ats[count] = at;
        hashes[count] = Hash64(p + at, 4 + len);
        ++count;
        at += 4 + len;
    }
    if (p != nullptr && size != 0 && at == size) {
        range_count = static_cast<u8>(count);
        range_at = ats;
        range_hash = hashes;
        const_hash = Hash64(range_hash.data(), count * sizeof(u64)); // (with the size: every byte covered once, through its range)
    }
}

bool DrawRecord::MixRangeIdentity(u32 r, u64 id) {
    if (r >= range_count) {
        return false;
    }
    range_hash[r] = Hash64(&id, sizeof(id), range_hash[r]);
    const_hash = Hash64(range_hash.data(), range_count * sizeof(u64));
    return true;
}

bool DrawRecord::AdoptRange(const DrawRecord& from, u32 r) {
    if (r >= range_count || range_count != from.range_count || range_at[r] != from.range_at[r] || const_size != from.const_size) {
        return false;
    }
    const u32 at = range_at[r];
    const u32 end = r + 1 < range_count ? range_at[r + 1] : const_size;
    if (end - at < 4) {
        return false;
    }
    if (at < ConstHeadBytes) {
        const u32 word_end = std::min<u32>(at + 4, ConstHeadBytes);
        if (std::memcmp(const_head.data() + at, from.const_head.data() + at, word_end - at) != 0) {
            return false; // (a different size word: not the same range)
        }
    }
    if (range_hash[r] == from.range_hash[r]) {
        return false;
    }
    range_hash[r] = from.range_hash[r];
    if (at < ConstHeadBytes) {
        const u32 head_end = std::min<u32>(end, ConstHeadBytes);
        std::memcpy(const_head.data() + at, from.const_head.data() + at, head_end - at);
    }
    const_hash = Hash64(range_hash.data(), range_count * sizeof(u64));
    return true;
}

bool DrawRecord::AddBinding(const Binding& binding) {
    if (binding_count >= MaxBindings) {
        overflow = true;
        return false;
    }
    bindings[binding_count++] = binding;
    return true;
}

DrawRecord& PassRecord::AddDraw() {
    DrawRecord& d = draws.emplace_back();
    d.epoch = id.epoch;
    d.frame = id.frame;
    d.view = id.view;
    d.pass_index = id.pass_index;
    d.ordinal = static_cast<u32>(draws.size() - 1);
    return d;
}

bool SameContent(const DrawRecord& a, const DrawRecord& b) {
    Diff d;
    return !FieldDiff(a, b, d);
}

const char* KindName(MismatchKind kind) {
    const size_t k = static_cast<size_t>(kind);
    return k < std::size(KindNames) ? KindNames[k] : "invalid";
}

/// C8c: where a Field difference sits in the reference's record (see Mismatch::located)
static void Locate(const DrawRecord& a, Mismatch& m) {
    const u32 binds = std::min<u32>(a.binding_count, MaxBindings);
    if (std::strncmp(m.field, "binding.", 8) == 0 && m.index < binds) {
        const Binding& b = a.bindings[m.index];
        m.located = true, m.bind_slot = b.slot, m.bind_kind = b.kind, m.range_size = static_cast<u32>(b.size);
        return;
    }
    const bool range_only = std::strcmp(m.field, "constants.hash") == 0;
    if (std::strcmp(m.field, "constants.byte") != 0 && !(range_only && m.index != 0)) {
        return;
    }
    u64 at = 0;
    for (u32 i = 0; i < binds; ++i) {
        const Binding& b = a.bindings[i];
        if (b.kind != static_cast<u8>(BindKind::UniformBuffer)) {
            continue;
        }
        const u64 end = at + 4 + b.size;
        if (m.index < end) {
            m.located = true, m.bind_slot = b.slot, m.bind_kind = b.kind, m.range_size = static_cast<u32>(b.size);
            m.range_offset = m.index < at + 4 ? ~0u : static_cast<u32>(m.index - at - 4);
            m.range_only = range_only;
            return;
        }
        at = end;
    }
}

Mismatch Compare(const PassRecord& ref, const PassRecord& cand) {
    Mismatch m;
    m.id = ref.id;
    m.ref_draws = static_cast<u32>(ref.draws.size());
    m.cand_draws = static_cast<u32>(cand.draws.size());
    const auto fail = [&m](MismatchKind kind, size_t ordinal, const char* field, u32 index, u64 r, u64 c) {
        m.kind = kind;
        m.ordinal = static_cast<u32>(ordinal);
        m.field = field;
        m.index = index;
        m.ref = r;
        m.cand = c;
        return m;
    };

    // The instance identity.
    if (ref.id.pass != cand.id.pass) {
        return fail(MismatchKind::Identity, 0, "id.pass", 0, static_cast<u64>(ref.id.pass), static_cast<u64>(cand.id.pass));
    }
    if (ref.id.image != cand.id.image) {
        return fail(MismatchKind::Identity, 0, "id.image", 0, ref.id.image, cand.id.image);
    }
    if (ref.id.epoch != cand.id.epoch) {
        return fail(MismatchKind::Identity, 0, "id.epoch", 0, ref.id.epoch, cand.id.epoch);
    }
    if (ref.id.frame != cand.id.frame) {
        return fail(MismatchKind::Identity, 0, "id.frame", 0, ref.id.frame, cand.id.frame);
    }
    if (ref.id.view != cand.id.view) {
        return fail(MismatchKind::Identity, 0, "id.view", 0, ref.id.view, cand.id.view);
    }
    if (ref.id.pass_index != cand.id.pass_index) {
        return fail(MismatchKind::Identity, 0, "id.pass_index", 0, ref.id.pass_index, cand.id.pass_index);
    }

    // The draws in order. At the first content difference: an inserted draw (the candidate is longer and realigns one later), a missing draw (shorter,
    // realigns one earlier), a reorder (both draws exist at other positions), else the first differing field.
    const size_t rn = ref.draws.size();
    const size_t cn = cand.draws.size();
    const size_t n = std::min(rn, cn);
    for (size_t i = 0; i < n; ++i) {
        const DrawRecord& a = ref.draws[i];
        const DrawRecord& b = cand.draws[i];
        Diff d;
        if (FieldDiff(a, b, d)) {
            if (cn > rn && Aligned(ref.draws, i, cand.draws, i + 1)) {
                return fail(MismatchKind::Extra, i, "draw_extra", 0, i, i);
            }
            if (rn > cn && Aligned(ref.draws, i + 1, cand.draws, i)) {
                return fail(MismatchKind::Missing, i, "draw_missing", 0, i, i);
            }
            const size_t j = Find(cand.draws, a, i);
            const size_t k = Find(ref.draws, b, i);
            if (j != NotFound && k != NotFound) {
                return fail(MismatchKind::Reorder, i, "draw_order", 0, i, j);
            }
            fail(MismatchKind::Field, i, d.field, d.index, d.ref, d.cand);
            Locate(a, m);
            return m;
        }
        if (a.ordinal != b.ordinal) {
            return fail(MismatchKind::Identity, i, "draw.ordinal", 0, a.ordinal, b.ordinal);
        }
        if (a.epoch != b.epoch) {
            return fail(MismatchKind::Identity, i, "draw.epoch", 0, a.epoch, b.epoch);
        }
        if (a.frame != b.frame) {
            return fail(MismatchKind::Identity, i, "draw.frame", 0, a.frame, b.frame);
        }
        if (a.view != b.view) {
            return fail(MismatchKind::Identity, i, "draw.view", 0, a.view, b.view);
        }
        if (a.pass_index != b.pass_index) {
            return fail(MismatchKind::Identity, i, "draw.pass_index", 0, a.pass_index, b.pass_index);
        }
    }
    if (rn > cn) {
        return fail(MismatchKind::Missing, n, "draw_count", 0, rn, cn);
    }
    if (cn > rn) {
        return fail(MismatchKind::Extra, n, "draw_count", 0, rn, cn);
    }

    // The side effects in order.
    if (ref.effects.size() != cand.effects.size()) {
        return fail(MismatchKind::SideEffect, n, "effects.count", 0, ref.effects.size(), cand.effects.size());
    }
    for (size_t i = 0; i < ref.effects.size(); ++i) {
        const SideEffect& x = ref.effects[i];
        const SideEffect& y = cand.effects[i];
        if (x.kind != y.kind) {
            return fail(MismatchKind::SideEffect, n, "effects.kind", static_cast<u32>(i), static_cast<u64>(x.kind), static_cast<u64>(y.kind));
        }
        if (x.value != y.value) {
            return fail(MismatchKind::SideEffect, n, "effects.value", static_cast<u32>(i), x.value, y.value);
        }
    }

    // Equal, but a value could not be canonicalized on one side: not a verification.
    bool unresolved = ref.unresolved || cand.unresolved;
    for (size_t i = 0; i < n && !unresolved; ++i) {
        unresolved = ref.draws[i].overflow || cand.draws[i].overflow;
    }
    if (unresolved) {
        return fail(MismatchKind::Unresolved, 0, "unresolved", 0, ref.unresolved ? 1 : 0, cand.unresolved ? 1 : 0);
    }
    return m;
}

nlohmann::json ToJson(const Mismatch& m) {
    nlohmann::json j = IdJson(m.id);
    j["kind"] = KindName(m.kind);
    j["ordinal"] = m.ordinal;
    j["field"] = m.field != nullptr ? m.field : "";
    j["index"] = m.index;
    j["ref"] = Hex(m.ref);
    j["cand"] = Hex(m.cand);
    j["ref_draws"] = m.ref_draws;
    j["cand_draws"] = m.cand_draws;
    if (m.located) {
        static constexpr const char* kinds[] = {"none", "texture", "sampler", "uniform_buffer", "storage_buffer", "vertex_buffer", "index_buffer", "color_target",
                                                "depth_target", "other"};
        j["at"] = {{"stage", m.bind_slot >> 8}, {"slot", m.bind_slot & 0xff}, {"class", m.bind_kind < std::size(kinds) ? kinds[m.bind_kind] : "?"},
                   {"range_size", m.range_size}};
        if (std::strcmp(m.field, "constants.byte") == 0) {
            j["at"]["offset"] = m.range_offset == ~0u ? nlohmann::json("size_word") : nlohmann::json(m.range_offset);
        } else if (m.range_only) {
            j["at"]["offset"] = "range_hash"; // (past the kept head: the range is known, not the byte)
        }
    }
    return j;
}

// ---------------------------------------------------------------------------------------------------------------------------------------------------------
// Negative controls.

const char* ControlName(Control control) {
    const size_t c = static_cast<size_t>(control);
    return c < ControlCount ? ControlNames[c] : "invalid";
}

PassRecord Perturb(PassRecord copy, Control control, bool* applied) {
    bool done = false;
    std::vector<DrawRecord>& d = copy.draws;
    switch (control) {
    case Control::DropDraw:
        if (!d.empty()) {
            d.erase(d.begin() + static_cast<std::ptrdiff_t>(d.size() / 2));
            done = true;
        }
        break;
    case Control::StaleGeneration:
        for (DrawRecord& draw : d) {
            if (draw.binding_count != 0) {
                Binding& b = draw.bindings[0];
                b.generation = b.generation != 0 ? b.generation - 1 : 1;
                done = true;
                break;
            }
        }
        break;
    case Control::SwapDraws:
        for (size_t i = 0; i + 1 < d.size(); ++i) {
            if (!SameContent(d[i], d[i + 1])) { // identical neighbours would hide the swap
                std::swap(d[i], d[i + 1]);
                done = true;
                break;
            }
        }
        break;
    case Control::FlipConstByte:
        for (DrawRecord& draw : d) {
            if (draw.const_size != 0) {
                draw.const_head[0] ^= 0x01;
                draw.const_hash ^= 0x9e3779b97f4a7c15ull; // the bytes changed, so their hash would too
                done = true;
                break;
            }
        }
        break;
    case Control::FlipEffect:
        if (!copy.effects.empty()) {
            copy.effects[copy.effects.size() / 2].value ^= 1; // one boundary entry (a context word, counter delta or block hash) off by one bit
            done = true;
        }
        break;
    case Control::WrongBindingOffset:
        for (DrawRecord& draw : d) {
            if (draw.binding_count != 0) {
                draw.bindings[0].offset += 0x100;
                done = true;
                break;
            }
        }
        break;
    default:
        break;
    }
    // A candidate stamps ordinals by position, so the mutated copy does too.
    for (size_t i = 0; i < d.size(); ++i) {
        d[i].ordinal = static_cast<u32>(i);
    }
    if (applied != nullptr) {
        *applied = done;
    }
    return copy;
}

SelfTestResult RunControls(const PassRecord& record, bool count) {
    SelfTestResult r;
    const MismatchKind base = Compare(record, record).kind;
    r.baseline_equal = base == MismatchKind::None || base == MismatchKind::Unresolved;
    for (size_t i = 0; i < ControlCount; ++i) {
        const Control control = static_cast<Control>(i);
        ControlResult& c = r.controls[i];
        const PassRecord mutated = Perturb(record, control, &c.applied);
        if (!c.applied) {
            ++r.not_applicable;
            continue;
        }
        ++r.run;
        c.mismatch = Compare(record, mutated);
        c.detected = c.mismatch.kind != MismatchKind::None && c.mismatch.kind != MismatchKind::Unresolved;
        c.caught = c.detected && Caught(control, c.mismatch);
        r.caught += c.caught ? 1 : 0;
    }
    r.ok = r.baseline_equal && r.run > 0 && r.caught == r.run;
    if (count) {
        Count(record.id.pass, Counter::ControlsRun, r.run);
        Count(record.id.pass, Counter::ControlsCaught, r.caught);
        Count(record.id.pass, Counter::ControlsNotApplicable, r.not_applicable);
    }
    return r;
}

PassRecord MakeSyntheticRecord(Pass pass, u32 draws) {
    PassRecord rec;
    rec.id = PassIdentity{pass, 0, 7, 1234, 0x51, 2};
    draws = std::max<u32>(draws, 3);
    for (u32 i = 0; i < draws; ++i) {
        DrawRecord& d = rec.AddDraw();
        d.vs = 0x1000 + i;
        d.ps = 0x2000 + (i % 2);
        std::array<u32, 12> words{};
        for (u32 k = 0; k < words.size(); ++k) {
            words[k] = i * 31 + k;
        }
        d.SetState(words.data(), static_cast<u32>(words.size()));
        d.AddBinding({0, static_cast<u8>(BindKind::Texture), 0xa000 + i, 5, 0, 0x10000});
        d.AddBinding({1, static_cast<u8>(BindKind::UniformBuffer), 0xb000, 9, 0x100ull * i, 0x100});
        d.AddBinding({2, static_cast<u8>(BindKind::VertexBuffer), 0xc000, 3, 0x40ull * i, 0x40});
        std::array<u8, 0x300> bytes{};
        for (u32 k = 0; k < bytes.size(); ++k) {
            bytes[k] = static_cast<u8>(i * 7 + k);
        }
        d.SetConstants(bytes.data(), static_cast<u32>(bytes.size()));
        d.args = DrawArgs{6 * (i + 1), 1, i * 6};
    }
    rec.effects = {{Effect::Clear, 0}, {Effect::Barrier, 1}, {Effect::Release, 2}};
    return rec;
}

bool SelfTest(const PassRecord* real) {
    const SelfTestResult synthetic = RunControls(MakeSyntheticRecord(Pass::Decal), false);
    bool ok = synthetic.ok && synthetic.not_applicable == 0;
    std::optional<SelfTestResult> real_result;
    if (real != nullptr) {
        real_result = RunControls(*real, true);
        ok = ok && real_result->ok;
    }
    State& s = S();
    std::scoped_lock lock{s.result_mutex};
    s.synthetic = synthetic;
    if (real_result.has_value()) {
        s.real = real_result;
        s.real_id = real->id;
    }
    ++s.self_tests;
    s.self_tests_ok = s.self_tests_ok && ok;
    return ok;
}

// ---------------------------------------------------------------------------------------------------------------------------------------------------------
// Sink.

void Submit(Side side, PassRecord&& record) {
    if (Mode() != RunMode::Verify && Mode() != RunMode::Outcheck) {
        S().ignored.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    SubmitImpl(side, std::move(record));
}

void Abandon(const PassIdentity& id) {
    State& s = S();
    std::scoped_lock lock{s.sink_mutex};
    for (Slot& slot : s.slots) {
        if (slot.used && slot.id == id) {
            slot = Slot{};
            s.abandoned.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------------------------------------------------
// Report.

nlohmann::json Report() {
    // The checker's own proof: the controls on a synthetic record once per launch, even before any real record.
    static std::once_flag synthetic_once;
    std::call_once(synthetic_once, [] { SelfTest(nullptr); });

    const Config& c = Cfg();
    State& s = S();
    nlohmann::json out = nlohmann::json::object();
    out["mode"] = ModeName(Mode());
    out["mode_env"] = c.mode_env;
    out["mode_env_invalid"] = c.mode_invalid;
    out["passes_env"] = c.passes_set ? nlohmann::json(c.passes_env) : nlohmann::json(nullptr);
    out["unknown_passes"] = c.unknown_passes;

    nlohmann::json selected = nlohmann::json::array();
    nlohmann::json families = nlohmann::json::object();
    bool controls_valid = true;
    for (size_t p = 0; p < PassCount; ++p) {
        const Pass pass = static_cast<Pass>(p);
        const PassState& ps = s.pass[p];
        if (PassOn(pass)) {
            selected.push_back(PassNames[p]);
        }
        nlohmann::json j = nlohmann::json::object();
        j["selected"] = PassOn(pass);
        nlohmann::json counters = nlohmann::json::object();
        for (size_t i = 0; i < CounterCount; ++i) {
            counters[CounterNames[i]] = ps.counters[i].load(std::memory_order_relaxed);
        }
        j["counters"] = counters;
        // The original calls by scope. legacy_calls_on_native_instances is the pilot gate: it must be 0 (adapters and fallbacks are counted apart).
        nlohmann::json legacy = nlohmann::json::object();
        u64 on_native = 0;
        for (size_t sc = 0; sc < ScopeCount; ++sc) {
            nlohmann::json kinds = nlohmann::json::object();
            u64 total = 0;
            for (size_t i = 0; i < LegacyCount; ++i) {
                const u64 v = ps.legacy[sc][i].load(std::memory_order_relaxed);
                kinds[LegacyNames[i]] = v;
                total += v;
            }
            kinds["total"] = total;
            legacy[ScopeNames[sc]] = kinds;
            if (sc == static_cast<size_t>(LegacyScope::NativeInstance)) {
                on_native = total;
            }
        }
        j["legacy_calls_reached"] = legacy;
        j["legacy_calls_on_native_instances"] = on_native;
        nlohmann::json adapters = nlohmann::json::object();
        for (size_t i = 0; i < AdapterCount; ++i) {
            adapters[AdapterNames[i]] = ps.adapters[i].load(std::memory_order_relaxed);
        }
        j["adapter_calls"] = adapters;
        nlohmann::json fallbacks = nlohmann::json::object();
        for (const FallbackEntry& e : ps.fallbacks) {
            const char* name = e.name.load(std::memory_order_acquire);
            if (name == nullptr) {
                break;
            }
            fallbacks[name] = e.n.load(std::memory_order_relaxed);
        }
        j["fallback_by_reason"] = fallbacks;
        j["fallback_overflow"] = ps.fallback_overflow.load(std::memory_order_relaxed);
        nlohmann::json coverage = nlohmann::json::object();
        for (u32 k = 0; k < CoverageKinds; ++k) {
            const u64 views = ps.cov_views[k].load(std::memory_order_relaxed);
            if (views == 0) {
                continue;
            }
            coverage[std::to_string(k)] = {{"views", views},
                                           {"draws", ps.cov_draws[k].load(std::memory_order_relaxed)},
                                           {"native_views", ps.cov_native_views[k].load(std::memory_order_relaxed)},
                                           {"native_draws", ps.cov_native_draws[k].load(std::memory_order_relaxed)}};
        }
        j["coverage_by_kind"] = coverage;
        // Every attempted view is either eligible or fell back; a nonzero difference means a path that neither counts.
        const u64 attempted = ps.counters[static_cast<size_t>(Counter::ViewsAttempted)].load(std::memory_order_relaxed);
        const u64 eligible = ps.counters[static_cast<size_t>(Counter::ViewsEligible)].load(std::memory_order_relaxed);
        const u64 fallback = ps.counters[static_cast<size_t>(Counter::ViewsFallback)].load(std::memory_order_relaxed);
        j["attempted_minus_eligible_minus_fallback"] = static_cast<s64>(attempted) - static_cast<s64>(eligible) - static_cast<s64>(fallback);
        const u64 run = ps.counters[static_cast<size_t>(Counter::ControlsRun)].load(std::memory_order_relaxed);
        const u64 caught = ps.counters[static_cast<size_t>(Counter::ControlsCaught)].load(std::memory_order_relaxed);
        // A selected family in verify mode needs at least one control run on a real record (with draws), and every run caught
        if (VerifyOn(pass)) {
            controls_valid = controls_valid && run > 0 && caught == run;
        } else {
            controls_valid = controls_valid && caught == run;
        }
        families[PassNames[p]] = std::move(j);
    }
    out["passes"] = selected;
    out["families"] = families;

    out["sink"] = {{"submitted_reference", s.submitted_ref.load(std::memory_order_relaxed)},
                   {"submitted_candidate", s.submitted_cand.load(std::memory_order_relaxed)},
                   {"ignored_not_verify", s.ignored.load(std::memory_order_relaxed)},
                   {"compared", s.compared.load(std::memory_order_relaxed)},
                   {"verified_empty", s.verified_empty.load(std::memory_order_relaxed)},
                   {"effects_compared", s.effects_compared.load(std::memory_order_relaxed)},
                   {"duplicate_side", s.duplicates.load(std::memory_order_relaxed)},
                   {"abandoned", s.abandoned.load(std::memory_order_relaxed)},
                   {"dropped_waiting_reference", s.evicted_waiting_ref.load(std::memory_order_relaxed)},
                   {"dropped_waiting_candidate", s.evicted_waiting_cand.load(std::memory_order_relaxed)},
                   {"max_outstanding", MaxOutstanding}};
    {
        std::scoped_lock lock{s.sink_mutex};
        u32 outstanding = 0;
        for (const Slot& slot : s.slots) {
            outstanding += slot.used ? 1 : 0;
        }
        out["sink"]["outstanding"] = outstanding;
    }

    std::scoped_lock lock{s.result_mutex};
    nlohmann::json last = nlohmann::json::array();
    for (u32 k = 0; k < s.last_count; ++k) { // newest first
        const u32 i = (s.last_next + LastMismatches - 1 - k) % LastMismatches;
        last.push_back(ToJson(s.last[i]));
    }
    out["last_mismatches"] = last;
    nlohmann::json by_family = nlohmann::json::object();
    for (size_t f = 0; f < PassCount; ++f) {
        if (s.fam_first_count[f] == 0) {
            continue;
        }
        nlohmann::json first = nlohmann::json::array(), newest = nlohmann::json::array();
        for (u32 k = 0; k < s.fam_first_count[f]; ++k) {
            first.push_back(ToJson(s.fam_first[f][k]));
        }
        for (u32 k = 0; k < s.fam_last_count[f]; ++k) { // newest first
            newest.push_back(ToJson(s.fam_last[f][(s.fam_last_next[f] + LastMismatches - 1 - k) % LastMismatches]));
        }
        by_family[PassNames[f]] = {{"first", first}, {"last", newest}};
    }
    out["mismatches_by_family"] = by_family; // (C8e: per family, the first and the newest LastMismatches)
    nlohmann::json st = nlohmann::json::object();
    st["runs"] = s.self_tests;
    st["all_ok"] = s.self_tests_ok;
    st["synthetic"] = s.synthetic.has_value() ? SelfTestJson(*s.synthetic) : nlohmann::json(nullptr);
    if (s.real.has_value()) {
        st["real"] = SelfTestJson(*s.real);
        st["real_id"] = IdJson(s.real_id);
    } else {
        st["real"] = nullptr;
    }
    out["self_test"] = st;
    const auto outcheck = g_outcheck_report.load(std::memory_order_acquire);
    out["outcheck"] = outcheck != nullptr ? outcheck() : nlohmann::json(nullptr);
    // A launch whose real-record controls were not all caught has no valid verify result.
    out["controls_valid"] = controls_valid && s.self_tests_ok;
    return out;
}

#ifndef C8_STANDALONE_TEST
void RegisterEndpoint() {
    static std::once_flag once;
    std::call_once(once, [] {
        Core::DebugServer::Register("/c8",
                                    "C8 native front end (TLG_C8_MODE=off|verify|pilot|outcheck, TLG_C8_PASSES=decal|spot|light_mask|gbuffer|zpass|tile_cull|forward|instancing|post|all (all: but tile_cull, forward, instancing and post)): mode, coverage counters, fallbacks by reason, original "
                                    "calls reached, the last first mismatches, negative controls; ?selftest=1 runs the controls on a synthetic record",
                                    [](const Core::DebugServer::Params& params) -> nlohmann::json {
                                        const auto it = params.find("selftest");
                                        if (it != params.end() && it->second == "1") {
                                            SelfTest(nullptr);
                                        }
                                        return Report();
                                    });
        Core::DebugServer::Register("/c8_view_selftest", "C8 rev3 spot view (native_c8_view): the private fixtures (ring advance, stale generation, slot reuse, load cancel, read guard, negative builder cases)",
                                    [](const Core::DebugServer::Params&) -> nlohmann::json { return Core::C8::View::SelfTest(); });
        Core::DebugServer::Register("/c8_view", "C8 rev3 spot view (TLG_C8_SPOT_VIEW=1): publication by reason, material store, live inputs, guest reads in the producer; ?selftest=1 adds the fixtures",
                                    [](const Core::DebugServer::Params& params) -> nlohmann::json {
                                        nlohmann::json out = Core::C8::View::Report();
                                        if (const auto it = params.find("selftest"); it != params.end() && it->second == "1") {
                                            out["selftest"] = Core::C8::View::SelfTest();
                                        }
                                        return out;
                                    });
        Core::C8::Verify::RegisterEndpoint();
        Core::C8::Bench::RegisterEndpoint(); // (rev3: /c8_bench, the paired comparison counters) // (C8v: /c8_verify; also registered at its first use)
        Core::DebugServer::Register("/c8_graph", "C8 rev3 graph units (TLG_C8_SPOT_VIEW=1): readiness, assignment, recording, retirement trace; ?selftest=1 runs the offline cases",
                                    [](const Core::DebugServer::Params& params) -> nlohmann::json {
                                        nlohmann::json out = Core::C8::Graph::Report();
                                        const auto it = params.find("selftest");
                                        if (it != params.end() && it->second == "1") {
                                            out["selftest"] = Core::C8::Graph::SelfTest();
                                        }
                                        return out;
                                    });
    });
}
#else
void RegisterEndpoint() {}
#endif

// ---------------------------------------------------------------------------------------------------------------------------------------------------------
// Standalone checks.

bool RunSelfTests() {
    bool ok = true;
    const auto check = [&ok](bool cond, const char* what) {
        if (!cond) {
            std::fprintf(stderr, "C8 self test FAILED: %s\n", what);
            ok = false;
        }
    };
    const auto kind_of = [](const PassRecord& a, const PassRecord& b) { return Compare(a, b).kind; };

    const PassRecord base = MakeSyntheticRecord(Pass::Decal, 6);
    check(kind_of(base, base) == MismatchKind::None, "identical records compare equal");

    // Identity.
    {
        PassRecord other = base;
        other.id.frame += 1;
        const Mismatch m = Compare(base, other);
        check(m.kind == MismatchKind::Identity && std::strcmp(m.field, "id.frame") == 0, "identity difference");
    }
    // A field difference names the field, the draw and the sub-index.
    {
        PassRecord other = base;
        other.draws[2].state[5] ^= 0x10;
        const Mismatch m = Compare(base, other);
        check(m.kind == MismatchKind::Field && m.ordinal == 2 && std::strcmp(m.field, "state.word") == 0 && m.index == 5, "state word difference");
        other = base;
        other.draws[4].bindings[2].handle = 0xdead;
        const Mismatch h = Compare(base, other);
        check(h.kind == MismatchKind::Field && h.ordinal == 4 && std::strcmp(h.field, "binding.handle") == 0 && h.index == 2, "binding handle difference");
        other = base;
        other.draws[1].args.instances = 2;
        check(std::strcmp(Compare(base, other).field, "args.instances") == 0, "draw args difference");
        other = base;
        other.draws[1].args.groups_z = 3; // C8f: a dispatch's third group count
        check(std::strcmp(Compare(base, other).field, "args.groups_z") == 0, "dispatch groups difference");
        other = base;
        other.draws[1].args.kind = ArgsKind::Dispatch;
        check(std::strcmp(Compare(base, other).field, "args.kind") == 0, "draw / dispatch kind difference");
    }
    // Inserted draw in the middle and at the end; missing tail draw.
    {
        PassRecord other = base;
        DrawRecord extra = MakeSyntheticRecord(Pass::Decal, 9).draws[8];
        other.draws.insert(other.draws.begin() + 3, extra);
        const Mismatch m = Compare(base, other);
        check(m.kind == MismatchKind::Extra && m.ordinal == 3 && std::strcmp(m.field, "draw_extra") == 0, "extra draw in the middle");
        other = base;
        other.draws.push_back(extra);
        const Mismatch t = Compare(base, other);
        check(t.kind == MismatchKind::Extra && std::strcmp(t.field, "draw_count") == 0 && t.ref == 6 && t.cand == 7, "extra draw at the end");
        other = base;
        other.draws.pop_back();
        const Mismatch p = Compare(base, other);
        check(p.kind == MismatchKind::Missing && std::strcmp(p.field, "draw_count") == 0, "missing draw at the end");
    }
    // Reorder over a distance (not adjacent).
    {
        PassRecord other = base;
        std::swap(other.draws[1], other.draws[4]);
        const Mismatch m = Compare(base, other);
        check(m.kind == MismatchKind::Reorder && m.ordinal == 1 && m.cand == 4, "distant reorder");
    }
    // Side effects and unresolved records.
    {
        PassRecord other = base;
        other.effects[1].value = 9;
        const Mismatch m = Compare(base, other);
        check(m.kind == MismatchKind::SideEffect && std::strcmp(m.field, "effects.value") == 0 && m.index == 1, "side effect difference");
        other = base;
        other.unresolved = true;
        check(kind_of(base, other) == MismatchKind::Unresolved, "unresolved record");
    }
    // A change beyond the kept constant head is still caught by the hash.
    {
        PassRecord other = base;
        std::array<u8, 0x300> bytes{};
        for (u32 k = 0; k < bytes.size(); ++k) {
            bytes[k] = static_cast<u8>(k); // draw 0 of the synthetic record
        }
        bytes[0x2ff] ^= 0xff;
        other.draws[0].SetConstants(bytes.data(), static_cast<u32>(bytes.size()));
        check(std::strcmp(Compare(base, other).field, "constants.hash") == 0, "constant change past the head");
    }

    // Controls: every one caught on the synthetic record and on a small "real" one; one draw without bindings or constants leaves four not applicable,
    // and a record with no draws cannot pass.
    check(SelfTest(nullptr), "controls on the synthetic record");
    for (size_t i = 0; i < ControlCount; ++i) {
        bool applied = false;
        const PassRecord mutated = Perturb(base, static_cast<Control>(i), &applied);
        const Mismatch m = Compare(base, mutated);
        check(applied && Caught(static_cast<Control>(i), m), ControlNames[i]);
    }
    {
        PassRecord small;
        small.id = PassIdentity{Pass::Decal, 0, 1, 2, 3, 0};
        small.AddDraw().vs = 1;
        const SelfTestResult r = RunControls(small, false);
        check(r.ok && r.run == 1 && r.not_applicable == 4, "controls on a one-draw record");
        PassRecord empty;
        check(!RunControls(empty, false).ok, "controls on an empty record do not pass");
    }
    {
        const u64 run0 = Get(Pass::Decal, Counter::ControlsRun);
        const u64 caught0 = Get(Pass::Decal, Counter::ControlsCaught);
        check(SelfTest(&base), "controls on a real record copy");
        check(Get(Pass::Decal, Counter::ControlsRun) - run0 == ControlCount && Get(Pass::Decal, Counter::ControlsCaught) - caught0 == ControlCount,
              "control counters");
    }

    // Fallback table.
    {
        const u64 before = GetFallback(Pass::Decal, Reason::EmptyView);
        Fallback(Pass::Decal, Reason::EmptyView);
        Fallback(Pass::Decal, "empty_view"); // same text, maybe another address
        check(GetFallback(Pass::Decal, Reason::EmptyView) - before == 2, "fallback by reason");
    }

    // Sink: pairs in either order, a mismatch kept, the cap.
    {
        State& s = S();
        const u64 verified0 = Get(Pass::Decal, Counter::ViewsVerified);
        const u64 mismatched0 = Get(Pass::Decal, Counter::ViewsMismatched);
        PassRecord a = base;
        PassRecord b = base;
        SubmitImpl(Side::Candidate, std::move(b));
        SubmitImpl(Side::Reference, std::move(a));
        check(Get(Pass::Decal, Counter::ViewsVerified) - verified0 == 1, "sink: equal pair verified");

        PassRecord c = base;
        c.id.frame = 99;
        PassRecord d = c;
        d.draws[3].bindings[1].offset += 4;
        SubmitImpl(Side::Reference, std::move(c));
        SubmitImpl(Side::Candidate, std::move(d));
        check(Get(Pass::Decal, Counter::ViewsMismatched) - mismatched0 == 1, "sink: mismatch counted");
        {
            std::scoped_lock lock{s.result_mutex};
            const Mismatch& m = s.last[(s.last_next + LastMismatches - 1) % LastMismatches];
            check(s.last_count >= 1 && m.id.frame == 99 && m.ordinal == 3 && std::strcmp(m.field, "binding.offset") == 0, "sink: last mismatch kept");
        }

        const u64 dropped0 = s.evicted_waiting_cand.load();
        for (u32 i = 0; i < MaxOutstanding + 2; ++i) {
            PassRecord orphan = base;
            orphan.id.frame = 1000 + i;
            SubmitImpl(Side::Reference, std::move(orphan));
        }
        check(s.evicted_waiting_cand.load() - dropped0 == 2, "sink: cap of MaxOutstanding outstanding");
        for (u32 i = 0; i < MaxOutstanding + 2; ++i) {
            PassIdentity id = base.id;
            id.frame = 1000 + i;
            Abandon(id);
        }
        std::scoped_lock lock{s.sink_mutex};
        bool empty = true;
        for (const Slot& slot : s.slots) {
            empty = empty && !slot.used;
        }
        check(empty, "sink: abandon clears the waiting instances");
    }

    // C8c: the two sides of a spot instance from two threads (a P1 worker submits both today; the pairing must not depend on it), and two instances that
    // differ only in the view (atlas slot) stay apart.
    {
        const u64 verified0 = Get(Pass::Spot, Counter::ViewsVerified);
        PassRecord spot = MakeSyntheticRecord(Pass::Spot, 4);
        spot.id = PassIdentity{Pass::Spot, 0, 0, 7, 1, 0};
        PassRecord other = spot;
        other.id.view = 2;
        std::thread ta{[r = spot]() mutable { SubmitImpl(Side::Reference, std::move(r)); }};
        std::thread tb{[r = other]() mutable { SubmitImpl(Side::Reference, std::move(r)); }};
        ta.join(), tb.join();
        std::thread tc{[r = spot]() mutable { SubmitImpl(Side::Candidate, std::move(r)); }};
        std::thread td{[r = other]() mutable { SubmitImpl(Side::Candidate, std::move(r)); }};
        tc.join(), td.join();
        check(Get(Pass::Spot, Counter::ViewsVerified) - verified0 == 2, "sink: spot pairs across threads, by view");
    }

    const nlohmann::json report = Report();
    check(report.contains("families") && report["families"].contains("decal") && report.contains("self_test"), "report keys");
    return ok;
}

} // namespace Core::C8

#ifdef C8_STANDALONE_TEST
int main() {
    const bool ok = Core::C8::RunSelfTests();
    std::printf("%s\n", Core::C8::Report().dump(2).c_str());
    std::printf("C8 self tests: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
#endif
