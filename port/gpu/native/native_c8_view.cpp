// SPDX-License-Identifier: GPL-2.0-or-later
// C8 revision 3, milestone S1: the published spotlight view input, its pure pass plan and the read-site guard. See native_c8_view.h and
// native plan/c8/c8t-spot-publication.md (the publication trace every field below follows).

#include "native/native_c8_view.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <nlohmann/json.hpp>

#include "native/native_c8.h"
#include "native/native_draw.h"
#include "native/native_vkb_objects.h"
#include "native/shadps4/core/guest_heap.h"

namespace Core::C8::View {
namespace {

// ------------------------------------------------------------------------------------------------------------------------------------------ counters
struct Counters {
    std::atomic<u64> guest_read_violations{0};
    std::array<std::atomic<u64>, static_cast<size_t>(PublishWhy::Count)> publish{};
    std::atomic<u64> published_casters{0}, published_bytes{0}, published_empty{0}, unproven_views{0};
    std::atomic<u64> live_inputs{0}, live_bytes{0}, peak_live_inputs{0};
    std::atomic<u64> pass_object_vsharp_differs{0}, material_selected{0};
    std::atomic<u64> material_live_same{0}, material_live_ahead{0}, views_live_same{0}, views_live_differs{0}, matrices_first_seen{0}, matrices_changed{0};
    std::array<std::atomic<u64>, 4> unproven_bit{};
    // CopyCb: where the bytes were read (0 frame ring, 1 guest ring, 2 guest memory) and each refusal by condition (and by ConstSource)
    std::array<std::atomic<u64>, 3> const_from{};
    std::atomic<u64> const_address_zero{0}, const_size_zero{0}, const_size_too_big{0}, const_straddle{0}, const_unresolvable{0};
    std::array<std::atomic<u64>, 8> const_by_source{};
    std::atomic<u64> const_last_address{0}, const_last_size{0};
    std::atomic<u64> builds{0}, build_failed{0}, built_draws{0};
    // (r3p9) publication / build cost: resource-set blocks made and reused (same bytes as the previous one), group CBs copied from the cached source instead of
    // the frame ring, the plan's accesses before and after the merge, the plan's owned constant bytes
    std::atomic<u64> rs_blocks{0}, rs_reused{0}, const_cached_instead_of_frame_ring{0}, plan_accesses_raw{0}, plan_accesses{0}, plan_constant_bytes{0};
    // (r3p10) sub-phase time (ns, cumulative). Publication: PubPhase; build: BuildPhase. CB slots left out because the stage's shader does not read them.
    std::array<std::atomic<u64>, 8> pub_ns{}, build_ns{};
    std::atomic<u64> cb_slots_unread_skipped{0}, cb_slots_bound{0}, cb_mask_unknown{0};
    // (r3p11) shared blocks made at publication; build / publication templates (the previous caster's bindings reused)
    std::atomic<u64> shared_blocks{0}, build_template_draws{0}, build_template_bindings_remade{0}, publish_template_casters{0};
    // (r3p12) TSC ticks inside the build's access merge (add) and the publication's object resolution (R); publication slot words reused unchanged
    std::atomic<u64> build_add_ticks{0}, publish_ref_ticks{0}, publish_slot_words_reused{0}, publish_slot_words_resolved{0};
    // (r3p14) binding classes published; slot sets made / reused by the build (per unit)
    std::atomic<u64> binding_classes{0}, slot_sets_made{0}, slot_sets_reused{0};
    // (r3p16) publication bindings by loop (TSC ticks; the CB loop includes CopyCb), the reference table's hits / misses and the misses' Ref cost; build
    // bindings sub-parts (TSC): the template copy, the compare-and-skip, the remade bindings without their access merge, the per-unit interned path
    std::atomic<u64> pub_ref_hits{0}, pub_ref_misses{0}, pub_ref_new_ticks{0}, pub_srv_ticks{0}, pub_sampler_ticks{0}, pub_cb_ticks{0};
    std::atomic<u64> build_copy_ticks{0}, build_shared_check_ticks{0}, build_loop_ticks{0}, build_intern_hits{0}, build_intern_misses{0};
    std::array<std::atomic<u64>, static_cast<size_t>(AdmitWhy::Count)> admit{};
};
Counters& C() {
    static Counters c;
    return c;
}

// ------------------------------------------------------------------------------------------------------------------ (r3p10) sub-phase timers
enum PubPhase : u32 { PubSetup, PubResourceSet, PubMaterial, PubFixed, PubBindings, PubCbCopy, PubSeal, PubCount };
constexpr const char* PubPhaseNames[] = {"setup_and_batches", "resource_set", "material", "fixed_state", "bindings", "cb_copy_inclusive", "seal_hash"};
enum BuildPhase : u32 { BuildDesc, BuildConstants, BuildBindings, BuildAccessesFinal, BuildCount };
constexpr const char* BuildPhaseNames[] = {"desc_fields", "constant_copies", "bindings_and_reads_exclusive", "accesses_merge_sort"};
inline u64 NowNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
/// TLG_C8_VIEW_CB_MASK=0: every CB slot the context binds is published and planned (as before r3p10); default: only the slots the stage's shader reads (the
/// engine's own constant-buffer mask, shader block +0xb0: the slots its constant update engine fills; the others hold stale packet memory on the PS4, so the
/// shader cannot depend on them). A shader with an empty mask keeps every bound slot.
bool CbMaskOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_C8_VIEW_CB_MASK"); return e == nullptr || e[0] != '0'; }();
    return on;
}

/// TLG_C8_VIEW_SLOTSET=1: one shared slot set (Graphics::MakeSlotSet) per binding class. Default 0 (r3p15): rejected after the r3p14 run (146,287 classes
/// for 146,623 draws: lists are unique per draw; build bindings 2.14 s against 0.90 s); every draw keeps its own slot list and no class is computed.
bool SlotSetOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_C8_VIEW_SLOTSET"); return e != nullptr && e[0] == '1'; }();
    return on;
}
/// TLG_C8_VIEW_INTERN=1 (r3p16, default off): the build interns bindings per unit (see BuildSpotPlan)
bool InternOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_C8_VIEW_INTERN"); return e != nullptr && e[0] == '1'; }();
    return on;
}
bool SameBinding(const Binding& p, const Binding& b) {
    return p.stage == b.stage && p.kind == b.kind && p.slot == b.slot && p.object.object == b.object.object && p.object.id == b.object.id &&
           p.object.pointer_gen == b.object.pointer_gen && p.block == b.block && p.producer == b.producer;
}
bool SameBindings(const std::vector<Binding>& a, const std::vector<Binding>& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (!SameBinding(a[i], b[i])) {
            return false;
        }
    }
    return true;
}
u64 BindingsHash(const std::vector<Binding>& v) {
    u64 h = 0x9e3779b97f4a7c15ull ^ v.size();
    for (const Binding& b : v) {
        const u64 w0 = u64{b.stage} | u64{b.kind} << 8 | u64{b.slot} << 16 | u64{static_cast<u8>(b.producer)} << 24 | u64{b.block} << 32;
        for (const u64 w : {w0, b.object.object, b.object.id ^ (u64{b.object.pointer_gen} << 40)}) {
            h = (h ^ w) * 0x9e3779b97f4a7c15ull;
            h ^= h >> 29;
        }
    }
    return h;
}

// ----------------------------------------------------------------------------------------------------- guest reads at publication (instrumented)
template <class T>
T GR(u64 address) {
    NoteGuestRead(address, "c8_view_publish");
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}
void GCopy(void* dst, u64 src, size_t bytes) {
    NoteGuestRead(src, "c8_view_publish");
    std::memcpy(dst, reinterpret_cast<const void*>(src), bytes);
}
G::ObjectRef Ref(u64 object) {
    if (object == 0) {
        return {};
    }
    return {.object = object, .id = GR<u64>(object + 0x10), .pointer_gen = Core::Vkb::ObjectPointerGen(object)};
}

// --------------------------------------------------------------------------------------------------- the material constant version store
/// Per (light object, group): the last Keep fills, each with the material epoch it was made in. The engine's ring is three deep; one more version
/// is kept so that a view published right before a lap still finds its version (older ones are evicted: a stale selection is refused, never replaced).
struct MatVersion {
    u64 epoch{}, seq{};
    u32 ring_index{};
    u64 buffer_object{}, buffer_id{};
    std::vector<u8> bytes;
    // group 0 only: the light object's texture views as this fill left them (its dirty path refreshes them; c8t-spot-publication.md §2): the nine PS views
    // (+0x450, 0x48 bytes), the secondary's nine (+0x498, 0x48 bytes, when `second`), then [u32 n][n views] of the VS list (+0x4f0 / +0x4f8, at most 62)
    // and of the PS list (+0x4e0 / +0x4e8, at most 72)
    std::vector<u8> views;
    bool second{false}; ///< +0x444 after the fill (the secondary group exists)
    // (r3p16, the publication boundary audit) where the fill landed: steady ns, its thread, the SceneDraw begins and ends counted at that moment, and whether
    // the frame of the epoch before it (the newest stamped frame) had already been published (its S1 kick)
    u64 fill_ns{}, fill_thread{}, begun_at_fill{}, ends_at_fill{};
    bool after_kick_of_prev{false};
};

class MaterialStore {
public:
    static constexpr u32 Keep = 4;
    static constexpr u32 MaxBytes = 0x1000;
    enum class Sel : u8 { Found, Missing, Evicted };

    void Note(u64 light, u32 group, u32 ring_index, u64 buffer_object, u64 buffer_id, const void* bytes, u32 size, std::vector<u8>* views = nullptr,
              bool second = false, u64 begun = 0) {
        if (size == 0 || size > MaxBytes || bytes == nullptr || group > 1) {
            rejected_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        const u64 now = NowNs();
        const u64 thread = ThreadTag();
        std::scoped_lock lock{m_};
        Ring& r = map_[light | group];
        // (r3p16) fills per epoch per block: the previous epoch's count goes to the histogram when this block's first fill of a new epoch arrives
        if (r.count_epoch != epoch_) {
            if (r.fills_in_epoch != 0) {
                ++fills_per_epoch_[std::min<u64>(r.fills_in_epoch, fills_per_epoch_.size() - 1)];
            }
            r.count_epoch = epoch_, r.fills_in_epoch = 0;
        }
        ++r.fills_in_epoch;
        // where the fill lands: inside a SceneDraw (begun > ends) or between one's end and the next one's begin; on the SceneDraw thread or another; before
        // or after the S1 kick of the newest stamped frame (epoch_ - 1)
        const bool in_scene = begun > ends_;
        const bool on_scene_thread = thread == scene_thread_;
        const bool after_kick = last_pub_epoch_.load(std::memory_order_acquire) + 1 >= epoch_;
        ++fill_where_[(in_scene ? 4 : 0) | (on_scene_thread ? 2 : 0) | (after_kick ? 1 : 0)];
        MatVersion& v = r.v[r.head];
        if (r.count == Keep) {
            r.evicted_max_epoch = std::max(r.evicted_max_epoch, v.epoch);
            r.evicted = true;
            ++evictions_;
        } else {
            ++r.count;
        }
        v.epoch = epoch_, v.seq = ++seq_, v.ring_index = ring_index, v.buffer_object = buffer_object, v.buffer_id = buffer_id;
        v.bytes.assign(static_cast<const u8*>(bytes), static_cast<const u8*>(bytes) + size);
        v.second = second;
        v.fill_ns = now, v.fill_thread = thread, v.begun_at_fill = begun, v.ends_at_fill = ends_, v.after_kick_of_prev = after_kick;
        if (views != nullptr) {
            v.views.swap(*views);
        } else {
            v.views.clear();
        }
        r.newest_epoch = epoch_;
        r.head = (r.head + 1) % Keep;
        ++fills_;
    }
    /// The end of SceneDraw for `fd`: fills made so far belong to its frame; later ones to the next frame
    void SceneDrawEnd(u64 fd, u64 begun = 0) {
        std::scoped_lock lock{m_};
        ++ends_;
        frames_[frame_head_] = {fd, epoch_, begun};
        frame_head_ = (frame_head_ + 1) % frames_.size();
        ++epoch_;
        if ((epoch_ & 63) == 0) { // bounded memory: lights not filled for 64 epochs are dropped
            for (auto it = map_.begin(); it != map_.end();) {
                it = it->second.newest_epoch + 64 < epoch_ ? map_.erase(it) : std::next(it);
            }
        }
    }
    /// The epoch `fd` was stamped with at its last SceneDraw end
    bool FrameEpoch(u64 fd, u64& epoch, u64* begun = nullptr) {
        std::scoped_lock lock{m_};
        bool found = false;
        u64 best = 0, best_begun = 0;
        for (const FrameStamp& f : frames_) {
            if (f.fd == fd && fd != 0 && (!found || f.epoch > best)) {
                best = f.epoch, best_begun = f.begun, found = true;
            }
        }
        epoch = best;
        if (begun != nullptr) {
            *begun = best_begun;
        }
        return found;
    }
    /// The version the frame of epoch `epoch` logically uses: the newest fill made in an epoch <= `epoch`. Copies it into `out` (host memory only under
    /// the lock: no guest read can fault while it is held).
    Sel Select(u64 light, u32 group, u64 epoch, MatVersion& out) {
        std::scoped_lock lock{m_};
        const auto it = map_.find(light | group);
        if (it == map_.end()) {
            ++sel_missing_;
            return Sel::Missing;
        }
        const Ring& r = it->second;
        const MatVersion* best = nullptr;
        for (u32 i = 0; i < r.count; ++i) {
            const MatVersion& v = r.v[i];
            if (v.epoch <= epoch && (best == nullptr || v.seq > best->seq)) {
                best = &v;
            }
        }
        if (best == nullptr) {
            const bool evicted = r.evicted && r.evicted_max_epoch <= epoch;
            ++(evicted ? sel_evicted_ : sel_missing_);
            return evicted ? Sel::Evicted : Sel::Missing;
        }
        out.epoch = best->epoch, out.seq = best->seq, out.ring_index = best->ring_index;
        out.buffer_object = best->buffer_object, out.buffer_id = best->buffer_id;
        out.bytes = best->bytes;
        out.views = best->views, out.second = best->second;
        ++sel_found_;
        return Sel::Found;
    }
    /// (P, r3p8) bytes of another stored version of (light, group) than the one the frame of `epoch` selects: `newer` true: the newest version filled after
    /// `epoch` (the legacy N+1 binding); false: any stored version whose bytes differ from the selected one. False: none stored.
    bool OtherBytes(u64 light, u32 group, u64 epoch, bool newer, std::vector<u8>& out) {
        std::scoped_lock lock{m_};
        const auto it = map_.find(light | group);
        if (it == map_.end()) {
            return false;
        }
        const Ring& r = it->second;
        const MatVersion* sel = nullptr;
        for (u32 i = 0; i < r.count; ++i) {
            if (r.v[i].epoch <= epoch && (sel == nullptr || r.v[i].seq > sel->seq)) {
                sel = &r.v[i];
            }
        }
        const MatVersion* pick = nullptr;
        for (u32 i = 0; i < r.count; ++i) {
            const MatVersion& v = r.v[i];
            if (newer ? (v.epoch > epoch && (pick == nullptr || v.seq > pick->seq)) : (sel != nullptr && v.bytes != sel->bytes)) {
                pick = &v;
            }
        }
        if (pick == nullptr || (sel != nullptr && pick->bytes == sel->bytes)) {
            return false;
        }
        out = pick->bytes;
        return true;
    }
    bool NewerMatches(u64 light, u32 group, u64 epoch, u64 range_hash) {
        std::scoped_lock lock{m_};
        const auto it = map_.find(light | group);
        if (it == map_.end()) {
            return false;
        }
        for (u32 i = 0; i < it->second.count; ++i) {
            const MatVersion& v = it->second.v[i];
            if (v.epoch <= epoch) {
                continue;
            }
            std::vector<u8> sized(4 + v.bytes.size());
            const u32 n = static_cast<u32>(v.bytes.size());
            std::memcpy(sized.data(), &n, 4);
            std::memcpy(sized.data() + 4, v.bytes.data(), n);
            if (Core::C8::Hash64(sized.data(), sized.size()) == range_hash) {
                return true;
            }
        }
        return false;
    }
    u64 EpochNow() {
        std::scoped_lock lock{m_};
        return epoch_;
    }
    /// (r3p16) the fill sequence now (a publication records it: a version with a higher sequence was filled after that publication)
    u64 SeqNow() {
        std::scoped_lock lock{m_};
        return seq_;
    }
    void SceneDrawBegin() {
        std::scoped_lock lock{m_};
        scene_thread_ = ThreadTag();
    }
    void NotePublished(u64 epoch) {
        u64 cur = last_pub_epoch_.load(std::memory_order_relaxed);
        while (epoch > cur && !last_pub_epoch_.compare_exchange_weak(cur, epoch)) {
        }
    }
    /// (r3p16) The publication-boundary class of a reference binding a newer version than the frame's (epoch `epoch`, published when the store's sequence
    /// was `pub_seq`, its SceneDraw having seen `frame_begun` begins): the newer stored version whose described range hash matches `range_hash` decides.
    ///   AfterPublication: filled after the unit was published (the legacy reference only saw it because it read the live ring later): class (a).
    ///   NextSceneDraw: filled before the publication, but inside a later SceneDraw (its begins > the frame's): the next frame's update: class (a).
    ///   Boundary: filled before the publication and outside any later SceneDraw (between the frame's SceneDraw end and the next begin): it may be the
    ///             frame's own late update that the stamp left out: class (b).
    ///   Unclear: no stored newer version matches (evicted, or the difference is not a version): class (c).
    N1Info ClassifyNewer(u64 light, u32 group, u64 epoch, u64 range_hash, u64 pub_seq, u64 frame_begun) {
        std::scoped_lock lock{m_};
        N1Info out{.cls = N1Class::Unclear};
        const auto it = map_.find(light | group);
        if (it == map_.end()) {
            return out;
        }
        const MatVersion* match = nullptr;
        for (u32 i = 0; i < it->second.count; ++i) {
            const MatVersion& v = it->second.v[i];
            if (v.epoch <= epoch) {
                continue;
            }
            std::vector<u8> sized(4 + v.bytes.size());
            const u32 n = static_cast<u32>(v.bytes.size());
            std::memcpy(sized.data(), &n, 4);
            std::memcpy(sized.data() + 4, v.bytes.data(), n);
            if (Core::C8::Hash64(sized.data(), sized.size()) == range_hash && (match == nullptr || v.seq < match->seq)) {
                match = &v;
            }
        }
        if (match == nullptr) {
            return out;
        }
        out.version_seq = match->seq, out.version_epoch = match->epoch, out.fill_ns = match->fill_ns, out.fill_thread = match->fill_thread;
        out.begun_at_fill = match->begun_at_fill, out.ends_at_fill = match->ends_at_fill, out.scene_thread = match->fill_thread == scene_thread_;
        out.cls = pub_seq != 0 && match->seq > pub_seq       ? N1Class::AfterPublication
                  : match->begun_at_fill > frame_begun        ? N1Class::NextSceneDraw
                  : pub_seq != 0                              ? N1Class::Boundary
                                                              : N1Class::Unclear;
        return out;
    }
    nlohmann::json BoundaryReport() {
        std::scoped_lock lock{m_};
        nlohmann::json where = nlohmann::json::object();
        for (u32 i = 0; i < 8; ++i) {
            where[fmt::format("{}:{}:{}", (i & 4) != 0 ? "inside_scene_draw" : "between_scene_draws", (i & 2) != 0 ? "scene_draw_thread" : "other_thread",
                              (i & 1) != 0 ? "after_kick_of_stamped_frame" : "before_kick_of_stamped_frame")] = fill_where_[i];
        }
        nlohmann::json per_epoch = nlohmann::json::object();
        for (u32 i = 1; i < fills_per_epoch_.size(); ++i) {
            per_epoch[i + 1 == fills_per_epoch_.size() ? fmt::format("{}+", i) : fmt::format("{}", i)] = fills_per_epoch_[i];
        }
        return {{"fills_by_position", where}, {"fills_per_epoch_per_block_histogram", per_epoch}, {"scene_draw_ends", ends_}};
    }
    void Cancel() {
        std::scoped_lock lock{m_};
        map_.clear();
        frames_ = {};
        ++cancels_;
        ++epoch_;
    }
    nlohmann::json Report() {
        std::scoped_lock lock{m_};
        return {{"lights", map_.size()}, {"fills", fills_}, {"rejected", rejected_.load()}, {"evictions", evictions_}, {"epoch", epoch_},
                {"epoch_now", epoch_}, {"select_found", sel_found_}, {"select_missing", sel_missing_}, {"select_evicted", sel_evicted_}, {"cancels", cancels_}};
    }

private:
    static u64 ThreadTag() {
        return static_cast<u64>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
    }
    std::array<u64, 8> fill_where_{};
    std::array<u64, 6> fills_per_epoch_{};
    u64 ends_{0}, scene_thread_{0};
    std::atomic<u64> last_pub_epoch_{0};
    struct Ring {
        u64 count_epoch{0}, fills_in_epoch{0};
        std::array<MatVersion, Keep> v{};
        u32 head{0}, count{0};
        bool evicted{false};
        u64 evicted_max_epoch{0}, newest_epoch{0};
    };
    std::mutex m_;
    std::unordered_map<u64, Ring> map_;
    struct FrameStamp {
        u64 fd{}, epoch{}, begun{}; ///< begun: SceneDraw starts counted when this one ended
    };
    std::array<FrameStamp, 8> frames_{};
    u32 frame_head_{0};
    u64 epoch_{1}, seq_{0}, fills_{0}, evictions_{0}, sel_found_{0}, sel_missing_{0}, sel_evicted_{0}, cancels_{0};
    std::atomic<u64> rejected_{0};
};
MaterialStore& Store() {
    static MaterialStore s;
    return s;
}

// ------------------------------------------------------------------------------------------------------------------- slot ledger and load epoch
struct SlotLedger {
    std::atomic<u64> load_epoch{1};
    std::atomic<u64> scene_draws_begun{0};
    std::array<std::atomic<u64>, 8> published{}, committed{};
};
SlotLedger& Ledger() {
    static SlotLedger l;
    return l;
}
AdmitWhy AdmitWith(const SlotLedger& l, const SpotViewInput& in) {
    if (in.version.load_epoch != l.load_epoch.load(std::memory_order_acquire)) {
        return AdmitWhy::StaleLoad;
    }
    if (l.committed[in.slot & 7].load(std::memory_order_acquire) > in.version.seq) {
        return AdmitWhy::SlotReused;
    }
    return AdmitWhy::Ok;
}
void CommitWith(SlotLedger& l, const SpotViewInput& in) {
    std::atomic<u64>& c = l.committed[in.slot & 7];
    u64 now = c.load(std::memory_order_relaxed);
    while (now < in.version.seq && !c.compare_exchange_weak(now, in.version.seq, std::memory_order_acq_rel)) {
    }
}

// ----------------------------------------------------------------------------------------------------------------------------------- hashing
struct Hasher {
    u64 h{0xcbf29ce484222325ull};
    template <class T>
    void Add(const T& v) {
        h = Core::C8::Hash64(&v, sizeof(T), h);
    }
    /// (r3p9) bulk bytes 8 at a time (the byte-wise FNV of Hash64 cost ~4 cycles a byte: the publication's and the plan's constant bytes dominated)
    void Bytes(const std::vector<u8>& b) {
        Add(b.size());
        const u8* p = b.data();
        size_t n = b.size();
        for (; n >= 8; p += 8, n -= 8) {
            u64 w;
            std::memcpy(&w, p, 8);
            h = (h ^ w) * 0x9e3779b97f4a7c15ull;
            h ^= h >> 29;
        }
        for (; n != 0; ++p, --n) {
            h = (h ^ *p) * 0x100000001b3ull;
        }
    }
    void Ref(const G::ObjectRef& r) {
        Add(r.object), Add(r.id), Add(r.pointer_gen);
    }
    void RectOf(const Rect& r) {
        Add(r.x), Add(r.y), Add(r.w), Add(r.h);
    }
};

/// TLG_C8_VIEW_SHARED=0: the plan copies every block into each draw (Owned, as before r3p11); default: one shared block per published block
bool SharedOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_C8_VIEW_SHARED"); return e == nullptr || e[0] != '0'; }();
    return on;
}
std::shared_ptr<const SpotViewInput> Seal(std::unique_ptr<SpotViewInput> in, bool fingerprint = true) {
    u64 bytes = 0;
    for (BufferBytes& b : in->constants) {
        bytes += b.bytes.size();
        if (SharedOn() && !b.bytes.empty()) {
            b.shared = G::MakeConstBlock(b.bytes); // (r3p11: once per published block; the draws refer to it)
            C().shared_blocks.fetch_add(1, std::memory_order_relaxed);
        }
    }
    in->bytes_hash = fingerprint ? InputHash(*in) : 0; // (r3p9: only where a later check compares it: the delayed-worker sample, verify, outcheck)
    Counters& c = C();
    const u64 live = c.live_inputs.fetch_add(1, std::memory_order_relaxed) + 1;
    c.live_bytes.fetch_add(bytes, std::memory_order_relaxed);
    u64 peak = c.peak_live_inputs.load(std::memory_order_relaxed);
    while (live > peak && !c.peak_live_inputs.compare_exchange_weak(peak, live)) {
    }
    return std::shared_ptr<const SpotViewInput>(in.release(), [bytes](const SpotViewInput* p) {
        C().live_inputs.fetch_sub(1, std::memory_order_relaxed);
        C().live_bytes.fetch_sub(bytes, std::memory_order_relaxed);
        delete p;
    });
}

// ----------------------------------------------------------------------------------------------- material+0x178 change census (per load)
struct MatrixCensus {
    std::mutex m;
    std::unordered_map<u64, u64> first; ///< material -> hash of its +0x178 bytes when first seen in this load
};
MatrixCensus& Matrices() {
    static MatrixCensus c;
    return c;
}
bool MatricesChanged(u64 material, const u8* bytes, u32 size) {
    const u64 h = Core::C8::Hash64(bytes, size, size);
    MatrixCensus& c = Matrices();
    std::scoped_lock lock{c.m};
    const auto [it, inserted] = c.first.try_emplace(material, h);
    if (inserted) {
        C().matrices_first_seen.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (it->second != h) {
        C().matrices_changed.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    return false;
}

// -------------------------------------------------------------------------------------------------------------------------------- publication
constexpr u32 ParStageBytes = 4096; // the resource-set staging block's size bound (as the generator's)

/// The engine's reader lock word (FUN_0120d030: the low half counts readers while the high half, the writer flag, is clear), as the generator takes it
void ReaderLock(u64 address) {
    NoteGuestRead(address, "c8_view_publish");
    auto* word = reinterpret_cast<std::atomic<u32>*>(address);
    for (;;) {
        u32 expected = word->load(std::memory_order_relaxed) & 0xffff;
        if (word->compare_exchange_strong(expected, expected + 1, std::memory_order_acquire)) {
            return;
        }
        std::this_thread::yield();
    }
}
void ReaderUnlock(u64 address) {
    reinterpret_cast<std::atomic<u32>*>(address)->fetch_sub(1, std::memory_order_release);
}

struct Publisher {
    const PublishPoint& at;
    SpotViewInput& in;
    u64 material_epoch{};
    u64 pub_store_seq{}; ///< (r3p16) the material store's fill sequence when this publication began
    PublishWhy why{PublishWhy::Ok};
    std::unordered_map<u64, u32> cb_memo;                  // engine CB object -> block (bytes at its V# at publication)
    struct RefSlot {
        u32 stamp{};
        u64 object{};
        G::ObjectRef ref{};
    };
    struct RefTable {
        std::vector<RefSlot> slots = std::vector<RefSlot>(4096);
        u32 stamp{0};
        size_t used{0};
    };
    static RefTable& Refs() {
        thread_local RefTable t;
        return t;
    }
    static size_t RefHash(u64 object) {
        const u64 h = (object >> 4) * 0x9e3779b97f4a7c15ull;
        return static_cast<size_t>(h ^ (h >> 29));
    }
    bool refs_stamped{false};
    u64 ref_hits{0}, ref_misses{0}, ref_new_ticks{0};
    u64 srv_loop_ticks{0}, sampler_loop_ticks{0}, cb_loop_ticks{0};
    struct ShaderMasks {
        std::array<u64, 2> srv{};
        u64 sampler{};
        u64 cb{}; ///< (r3p10) the engine's CB slot mask (UsedSlotsOf type 22)
    };
    std::unordered_map<u64, ShaderMasks> masks; // (r3p9) per shader object: its SRV / sampler masks, read once per publication
    std::array<u64, PubCount> pub_ns{};         // (r3p10) this publication's sub-phase time
    std::unordered_map<u64, std::vector<u32>> twin_map; // (r3p14) binding list hash -> the first casters of their classes
    u64 binding_classes{0};
    // (r3p12) per binding slot (SRV 2 x 128, samplers 2 x 16, CBs 2 x 16): the word last resolved there and its reference
    std::array<u64, 320> slot_word{};
    std::array<G::ObjectRef, 320> slot_ref{};
    std::array<bool, 320> slot_valid{};
    u64 slot_reused{0}, slot_resolved{0}, ref_ticks{0};
    G::ObjectRef SlotRef(u32 slot, u64 object) {
        if (slot_valid[slot] && slot_word[slot] == object) {
            ++slot_reused;
            return slot_ref[slot];
        }
        ++slot_resolved;
        const u64 t0 = __builtin_ia32_rdtsc();
        const G::ObjectRef r = R(object);
        ref_ticks += __builtin_ia32_rdtsc() - t0;
        slot_word[slot] = object, slot_ref[slot] = r, slot_valid[slot] = true;
        return r;
    }
    u32 last_rs_block{NoBlock};                 // (r3p9) the newest resource-set block (a step with the same bytes reuses it)
    const ShaderMasks& MasksOf(u64 shader) {
        const auto [it, inserted] = masks.try_emplace(shader);
        if (inserted) {
            it->second.srv = Core::NativeDraw::UsedSlotsOf(shader, 19);
            it->second.sampler = Core::NativeDraw::UsedSlotsOf(shader, 21)[0];
            it->second.cb = Core::NativeDraw::UsedSlotsOf(shader, 22)[0];
        }
        return it->second;
    }

    bool Fail(PublishWhy w) {
        why = w;
        return false;
    }
    G::ObjectRef R(u64 object) {
        if (object == 0) {
            return {};
        }
        // (r3p16) an open-addressed table per thread (stamped per publication) in place of std::unordered_map: no node allocation per object
        RefTable& t = Refs();
        if (!refs_stamped) {
            refs_stamped = true;
            if (++t.stamp == 0) {
                std::fill(t.slots.begin(), t.slots.end(), RefSlot{});
                t.stamp = 1;
            }
            t.used = 0;
        }
        if ((t.used + 1) * 2 > t.slots.size()) {
            std::vector<RefSlot> old;
            old.swap(t.slots);
            t.slots.assign(old.size() * 2, RefSlot{});
            for (const RefSlot& o : old) {
                if (o.stamp == t.stamp) {
                    size_t i = RefHash(o.object) & (t.slots.size() - 1);
                    while (t.slots[i].stamp == t.stamp) {
                        i = (i + 1) & (t.slots.size() - 1);
                    }
                    t.slots[i] = o;
                }
            }
        }
        const size_t mask = t.slots.size() - 1;
        size_t i = RefHash(object) & mask;
        while (t.slots[i].stamp == t.stamp) {
            if (t.slots[i].object == object) {
                ++ref_hits;
                return t.slots[i].ref;
            }
            i = (i + 1) & mask;
        }
        const u64 t0 = __builtin_ia32_rdtsc();
        const G::ObjectRef r = Ref(object);
        ref_new_ticks += __builtin_ia32_rdtsc() - t0;
        ++ref_misses;
        t.slots[i] = {t.stamp, object, r};
        ++t.used;
        return r;
    }
    u32 AddBlock(ConstSource source, u64 object, std::vector<u8>&& bytes, u32 ring_index = ~0u, u64 version = 0, u64 id = 0) {
        BufferBytes b;
        b.source = source, b.engine_object = object, b.id = id != 0 ? id : (object != 0 ? GR<u64>(object + 0x10) : 0);
        b.ring_index = ring_index, b.version = version, b.bytes = std::move(bytes);
        in.constants.push_back(std::move(b));
        return static_cast<u32>(in.constants.size() - 1);
    }
    /// The bytes an engine constant buffer object presents to the GPU now: [V# base (+0x60, +0x64 low byte), + size (+0x180)). `cached`: guest memory that
    /// holds the same bytes now (the group's staged double buffer ParPublishGroups copied the frame-ring block from on this thread): read instead of the
    /// frame ring (device memory, uncached for the CPU)
    u32 CopyCb(u64 object, ConstSource source, u64 cached = 0) {
        if (const auto it = cb_memo.find(object); it != cb_memo.end()) {
            return it->second;
        }
        struct Timer {
            u64 t0 = NowNs();
            ~Timer() { C().pub_ns[PubCbCopy].fetch_add(NowNs() - t0, std::memory_order_relaxed); }
        } timer;
        const u64 address = static_cast<u64>(GR<u32>(object + 0x60)) | static_cast<u64>(GR<u32>(object + 0x64) & 0xffu) << 32;
        const u32 size = GR<u32>(object + 0x180);
        // the V# base resolved by the same ranges the draw uses (R3a frame ring in device memory, C8 guest ring, guest memory); each refusal by condition
        Counters& c = C();
        const auto refuse = [&](std::atomic<u64>& counter) {
            counter.fetch_add(1, std::memory_order_relaxed);
            c.const_by_source[static_cast<size_t>(source) & 7].fetch_add(1, std::memory_order_relaxed);
            c.const_last_address.store(address, std::memory_order_relaxed);
            c.const_last_size.store(size, std::memory_order_relaxed);
            why = PublishWhy::ConstSize;
            return NoBlock;
        };
        if (address == 0) {
            return refuse(c.const_address_zero);
        }
        if (size == 0) {
            return refuse(c.const_size_zero);
        }
        if (size > 65536) {
            return refuse(c.const_size_too_big);
        }
        switch (Core::Vkb::ConstantHostRange(address, size)) {
        case Core::Vkb::HostRange::FrameRing:
            c.const_from[0].fetch_add(1, std::memory_order_relaxed);
            break;
        case Core::Vkb::HostRange::GuestRing:
            c.const_from[1].fetch_add(1, std::memory_order_relaxed);
            break;
        case Core::Vkb::HostRange::GuestMemory:
            c.const_from[2].fetch_add(1, std::memory_order_relaxed);
            break;
        case Core::Vkb::HostRange::Straddle:
            return refuse(c.const_straddle);
        case Core::Vkb::HostRange::None:
            return refuse(c.const_unresolvable);
        }
        if (source == ConstSource::PassObject && GR<u64>(object + 0x30) != address) {
            C().pass_object_vsharp_differs.fetch_add(1, std::memory_order_relaxed); // (the writer 0x01e03e40 targets + 0x30; the draw reads the V#)
        }
        std::vector<u8> bytes(size);
        u64 from = address;
        if (cached != 0 && Core::Vkb::ConstantHostRange(address, size) == Core::Vkb::HostRange::FrameRing &&
            Core::Vkb::ConstantHostRange(cached, size) == Core::Vkb::HostRange::GuestMemory) {
            from = cached;
            c.const_cached_instead_of_frame_ring.fetch_add(1, std::memory_order_relaxed);
        }
        GCopy(bytes.data(), from, size);
        const u32 block = AddBlock(source, object, std::move(bytes));
        cb_memo.emplace(object, block);
        return block;
    }
    /// Material CB 2 / 3 of light object `light` for this frame's material epoch (version store; the live ring is read only for its identity)
    struct MatPick {
        std::array<u32, 2> blocks{NoBlock, NoBlock};
        std::vector<u8> views;
        bool second{false};
    };
    std::unordered_map<u64, MatPick> mat_pick; // light object -> its selected version (one per publication)
    /// Material CB 2 / 3 and the texture views of light object `light` for this frame's material epoch (version store; the live ring is read only for its
    /// identity and the run metric). `second`, `views`: as the selected fill left them.
    bool Material(u64 light, std::array<u32, 2>& blocks, std::array<u64, 2>& objects, bool& second, const std::vector<u8>*& views) {
        if (const auto it = mat_pick.find(light); it != mat_pick.end()) {
            blocks = it->second.blocks;
            second = it->second.second;
            views = &it->second.views;
            objects = {blocks[0] != NoBlock ? in.constants[blocks[0]].engine_object : 0, blocks[1] != NoBlock ? in.constants[blocks[1]].engine_object : 0};
            return true;
        }
        MatPick pick;
        blocks = {NoBlock, NoBlock};
        objects = {0, 0};
        for (u32 group = 0; group < (group == 0 || pick.second ? 2u : 1u); ++group) {
            MatVersion v;
            switch (Store().Select(light, group, material_epoch, v)) {
            case MaterialStore::Sel::Missing:
                return Fail(PublishWhy::MaterialMissing);
            case MaterialStore::Sel::Evicted:
                return Fail(PublishWhy::MaterialEvicted);
            case MaterialStore::Sel::Found:
                break;
            }
            // identity: the ring entry the version was written to must still hold the same buffer object (a released and remade light object fails here)
            const u64 live = v.ring_index < 3 ? GR<u64>(light + (group == 0 ? 0xc0 : 0x2d0) + u64{v.ring_index} * 0xb0) : 0;
            if (live == 0 || live != v.buffer_object || GR<u64>(live + 0x10) != v.buffer_id) {
                return Fail(PublishWhy::MaterialIdentity);
            }
            if (group == 0) {
                pick.second = v.second;
                pick.views = std::move(v.views);
                // run metric: has the live ring already moved past the frame's version (what a live reader at this moment would bind)?
                const u32 live_index = GR<u32>(light + 0x440);
                (live_index == v.ring_index ? C().material_live_same : C().material_live_ahead).fetch_add(1, std::memory_order_relaxed);
            }
            blocks[group] = AddBlock(group == 0 ? ConstSource::Material : ConstSource::MaterialSecond, v.buffer_object, std::move(v.bytes), v.ring_index, v.seq,
                                     v.buffer_id);
            in.constants[blocks[group]].owner = light;
            in.constants[blocks[group]].epoch = v.epoch;
            in.constants[blocks[group]].store_seq_at_publication = pub_store_seq; // (r3p16: a version filled later has a higher sequence)
            objects[group] = v.buffer_object;
            C().material_selected.fetch_add(1, std::memory_order_relaxed);
        }
        pick.blocks = blocks;
        const auto [it, inserted] = mat_pick.emplace(light, std::move(pick));
        second = it->second.second;
        views = &it->second.views;
        return true;
    }

    bool Run();
};

bool Publisher::Run() {
    const u64 ctx = at.ctx, rd = at.rd;
    const auto sw = [&](u32 offset) { return GR<u64>(ctx + offset); };
    const auto sw32 = [&](u32 offset) { return GR<u32>(ctx + offset); };
    if (GR<u32>(at.fd + 0x31ef8) != 2) {
        return Fail(PublishWhy::FrameState); // the render thread must own the frame data (state 2): its records and per-object slots are sealed (E1..state 3)
    }
    if (sw(0x4680) != 0 || sw(0x4688) != 0 || sw32(0x130c8) == 0x200) {
        return Fail(PublishWhy::SpecialStage);
    }
    // ---- the slot words the pass writes, seeded from the A4h context (translation image: lives only during publication)
    std::array<u8, 0xd80> words{};
    GCopy(words.data(), ctx, words.size());
    const auto put = [&](u32 offset, const void* bytes, u32 size) { std::memcpy(words.data() + offset, bytes, size); };
    const auto put64 = [&](u32 offset, u64 value) { std::memcpy(words.data() + offset, &value, 8); };
    const auto word = [&](u32 offset) {
        u64 v;
        std::memcpy(&v, words.data() + offset, 8);
        return v;
    };
    // explicit constant blocks per (stage, CB slot); NoBlock: the word image's object, copied at its V# (memo)
    std::array<std::array<u32, 16>, 2> cb_block{};
    for (auto& s : cb_block) {
        s.fill(NoBlock);
    }
    // ---- the resource set's staging block (rd+0x2910+0xe80, render-thread memory, sealed at A4h)
    std::array<u8, ParStageBytes> stage{};
    const u64 rs_buffer = GR<u64>(rd + 0x2910 + 0xef0);
    u32 rs_size = 0;
    if (rs_buffer != 0) {
        rs_size = std::min<u32>(GR<u32>(rs_buffer + 0x180), ParStageBytes);
        GCopy(stage.data(), rd + 0x2910 + 0xe80, rs_size);
    }
    // ---- fixed inputs A4h left (the pass writes none of them)
    const u64 blend = sw(0x46f0), depth_stencil = sw(0x46e0), dsv = sw(0x44d0), target7 = sw(0x130e0);
    in.rtv_count = std::min<u32>(sw32(0x4484), 7);
    for (u32 i = 0; i < 7; ++i) {
        in.rtv[i] = i < in.rtv_count ? R(sw(0x4488 + i * 8)) : G::ObjectRef{};
    }
    in.dsv = R(dsv);
    in.target7 = R(target7);
    std::array<u32, 4> blend_factor{};
    for (u32 i = 0; i < 4; ++i) {
        blend_factor[i] = sw32(0x46f8 + i * 4);
    }
    for (u32 i = 0; i < 6; ++i) {
        in.viewport[i] = sw32(0x44ec + i * 4);
    }
    {
        std::array<float, 4> f{};
        std::memcpy(f.data(), in.viewport.data(), 16);
        const auto u = [](float v, bool up) { return v <= 0.0f || v != v ? 0u : static_cast<u32>(up ? std::ceil(v) : std::floor(v)); };
        in.atlas_rect = {u(f[0], false), u(f[1], false), u(f[2], true), u(f[3], true)};
    }
    const u8 stencil_ref = GR<u8>(ctx + 0x46e8);
    std::array<u64, 32> sampler{};
    for (u32 s = 0; s < 2; ++s) {
        for (u32 i = 0; i < 16; ++i) {
            sampler[s * 16 + i] = sw(0x1d80 + s * 0x80 + i * 8);
        }
    }
    in.effects.stamp = sw32(0x47ac);
    in.view_cb_object = GR<u64>(rd + 0x2910 + 0x2b0); // (identity only: the per-view constants buffer UpdateViewConstants uploads; the outcheck's matrix control)
    u64 raster_object = sw(0x46c8);
    bool raster_flag = false;
    u32 instance_word = sw32(0x4724);
    const auto stamp_once = [&](u64 object) {
        auto& v = in.effects.stamp_objects;
        if (object != 0 && std::find(v.begin(), v.end(), object) == v.end()) {
            v.push_back(object);
        }
    };

    put64(0x68, 0);
    for (u32 bi = 0; bi < at.batches.size(); ++bi) {
        const ScanBatch& level = at.batches[bi];
        if (level.special != 0) {
            return Fail(PublishWhy::SpecialStage); // (the legacy worker skips such a batch: a unit that drops draws is not published)
        }
        put64(0x580, level.value_580);
        if (level.only_580) {
            continue;
        }
        bool group_bound = false;
        if (level.group) {
            const u64 uploader = GR<u64>(level.group_object + 0xf0);
            if (uploader != 0) {
                const u64 node = GR<u64>(uploader);
                const u64 buffer = GR<u64>(node + 0x10);
                if (buffer == 0 || buffer != level.g340 || GR<s32>(buffer + 0x124) != 1 || (GR<u8>(buffer + 0x188) & 4) == 0 || GR<u32>(buffer + 0x180) == 0) {
                    return Fail(PublishWhy::Group);
                }
            }
            put64(0x70, level.g70);
            put64(0x78, level.g78);
            put(0x170, &level.g170, 4);
            put(0x174, &level.g174, 4);
            put64(0x1f0, 0);
            if (uploader != 0) {
                // the group CB as ParPublishGroups published it for this frame (the render-order point the engine's own group bind occupies)
                // (r3p9) its bytes are the uploader's node value ParPublishGroups made the block from (guest memory) when the block is in the frame ring
                const u32 block = CopyCb(level.g340, ConstSource::Group, GR<u64>(GR<u64>(uploader)));
                if (block == NoBlock) {
                    return false;
                }
                in.constants[block].source = ConstSource::Group;
                cb_block[1][8] = block;
                group_bound = true;
                put64(0x340, level.g340);
            }
            put(0x800, level.gtable.data(), std::min<u32>(level.table_dwords, 64) * 8);
        }
        put64(0x58, level.view_58);
        put64(0x60, 0x39);
        put64(0x288, level.pass_object_288);
        put64(0x308, level.pass_object_288);
        if (level.pass_object_288 != 0) {
            const u32 block = CopyCb(level.pass_object_288, ConstSource::PassObject); // per-object constants: sealed at E1 in this frame data's slot
            if (block == NoBlock) {
                return false;
            }
            in.constants[block].source = ConstSource::PassObject;
        }
        for (u32 i = std::min<u32>(level.table_count, 16); i-- > 0;) {
            put64(0x6c0 + level.table[i].first * 8, level.table[i].second);
        }
        for (u32 s = level.first_step; s < level.first_step + level.step_count; ++s) {
            if (s >= at.steps.size()) {
                return Fail(PublishWhy::Fault);
            }
            const ScanStep& step = at.steps[s];
            if (step.variant == 0 || GR<u64>(step.variant + 8) == 0 || GR<u64>(step.variant + 0x18) == 0) {
                return Fail(PublishWhy::Unlearned);
            }
            const u64 material = step.material;
            bool step_failed = false;
            u64 tp = NowNs();
            const auto lap = [&](PubPhase ph) {
                const u64 now = NowNs();
                pub_ns[ph] += now - tp;
                tp = now;
            };
            // ---- resource set (FUN_01c92f30's effect): textures into PS SRV 24-31 / VS SRV 56-63, matrices into the staging block, the block as CB 12
            if (step.flag != 0 && !level.bvar54 && (GR<s32>(material + 0x1bc) != 0 || GR<u64>(material + 0x48) != 0)) {
                if (rs_buffer == 0 || GR<s32>(rs_buffer + 0x124) != 1 || (GR<u8>(rs_buffer + 0x188) & 4) == 0 || GR<u32>(rs_buffer + 0x180) < 112 ||
                    GR<u32>(rs_buffer + 0x180) > ParStageBytes) {
                    step_failed = true;
                } else {
                    bool lookup_failed = false;
                    const auto render_data = [&](u64 object) -> u64 {
                        if (object == 0) {
                            return 0;
                        }
                        const u64 texture = GR<u64>(object + 0x38);
                        if (GR<s32>(object + 0x20) != 0 || texture == 0) {
                            lookup_failed = true;
                            return 0;
                        }
                        return GR<u64>(texture + 0x48);
                    };
                    std::array<u64, 8> slot;
                    slot.fill(render_data(GR<u64>(at.object_list + 0x30)));
                    const u32 n = std::min<u32>(7, GR<u32>(material + 0x180));
                    std::array<u8, 112> matrices{};
                    if (n != 0) {
                        GCopy(matrices.data(), GR<u64>(material + 0x178), n * 16);
                        // the primitive's resource set (descriptor pairs, KB notes 814 / 1013: built with the material): marked only when this material's bytes
                        // changed since first seen in this load (then a runtime writer exists that is not traced)
                        if (MatricesChanged(material, matrices.data(), n * 16)) {
                            in.unproven |= UnprovenMaterialMatrices;
                        }
                    }
                    auto* lock = reinterpret_cast<std::atomic<s32>*>(material + 0x1a4);
                    for (;;) {
                        s32 expected = 0;
                        if (lock->compare_exchange_strong(expected, 1)) {
                            break;
                        }
                        std::this_thread::yield();
                    }
                    const u32 count = std::min<u32>(8, GR<u32>(material + 0x198));
                    const u64 entries = GR<u64>(material + 400);
                    for (u32 i = 0; i < count; ++i) {
                        u64 data = render_data(GR<u64>(entries + u64{i} * 8));
                        if (data == 0) {
                            data = render_data(GR<u64>(at.object_list + 0x38));
                        }
                        slot[i] = data;
                    }
                    {
                        s32 expected = 1;
                        lock->compare_exchange_strong(expected, 0);
                    }
                    if (lookup_failed) {
                        step_failed = true;
                    } else {
                        const u32 mask = GR<u32>(material + 0x170);
                        if ((mask & 1) != 0) {
                            put(0xa40, slot.data(), 64);
                        }
                        if ((mask & 2) != 0) {
                            put(0x740, slot.data(), 64);
                        }
                        if (n != 0) {
                            std::memcpy(stage.data(), matrices.data(), n * 16);
                        }
                        const u32 size = GR<u32>(rs_buffer + 0x180);
                        // (r3p9) one block per distinct content: a step whose staging bytes equal the newest block's reuses it (the draws bind the same bytes)
                        u32 block = last_rs_block;
                        if (block == NoBlock || in.constants[block].bytes.size() != size || std::memcmp(in.constants[block].bytes.data(), stage.data(), size) != 0) {
                            block = AddBlock(ConstSource::ResourceSet, rs_buffer, std::vector<u8>(stage.begin(), stage.begin() + size));
                            last_rs_block = block;
                            C().rs_blocks.fetch_add(1, std::memory_order_relaxed);
                        } else {
                            C().rs_reused.fetch_add(1, std::memory_order_relaxed);
                        }
                        cb_block[0][12] = cb_block[1][12] = block;
                        put64(0x2e0, rs_buffer);
                        put64(0x360, rs_buffer);
                    }
                }
            }
            lap(PubResourceSet);
            // ---- material views and constants (views under the reader lock; constant bytes from the version store)
            u64 light = 0;
            std::array<u8, 0x48> live_views{};
            ReaderLock(material + 0x1e0);
            light = GR<u64>(material + 0x38);
            GCopy(live_views.data(), light + 0x450, 0x48); // (diagnostic only: compared with the version's)
            ReaderUnlock(material + 0x1e0);
            bool second = false;
            const std::vector<u8>* mat_views = nullptr;
            std::array<u32, 2> mat_blocks{};
            std::array<u64, 2> mat_objects{};
            if (!Material(light, mat_blocks, mat_objects, second, mat_views)) {
                return false;
            }
            // the texture views as the selected fill left them (the producer event: the fill's dirty path writes them), not as the light object holds them now
            {
                const std::vector<u8>& v = *mat_views;
                const size_t fixed = second ? 0x90 : 0x48;
                if (v.size() < fixed + 8) {
                    return Fail(PublishWhy::MaterialMissing); // (a version stored without its views: the producer hook predates this build)
                }
                put(0x980, v.data(), 0x48);
                (std::memcmp(v.data(), live_views.data(), 0x48) == 0 ? C().views_live_same : C().views_live_differs).fetch_add(1, std::memory_order_relaxed);
                size_t at = 0x48;
                if (second) {
                    put(0x9d0, v.data() + at, 0x48);
                    at += 0x48;
                }
                for (const u32 dst : {0x790u, 0xb38u}) {
                    u32 n = 0;
                    std::memcpy(&n, v.data() + at, 4);
                    at += 4;
                    if (at + n * 8ull > v.size()) {
                        return Fail(PublishWhy::MaterialMissing);
                    }
                    if (n != 0) {
                        put(dst, v.data() + at, n * 8);
                    }
                    at += n * 8ull;
                }
            }
            put64(0x290, mat_objects[0]);
            put64(0x310, mat_objects[0]);
            cb_block[0][2] = cb_block[1][2] = mat_blocks[0];
            if (second) {
                put64(0x298, mat_objects[1]);
                put64(0x318, mat_objects[1]);
                cb_block[0][3] = cb_block[1][3] = mat_blocks[1];
            }
            in.effects.variant_stores.push_back({GR<u64>(step.record + 0x28), step.variant}); // E3
            const u64 vs = GR<u64>(step.variant + 8), ps = GR<u64>(step.variant + 0x18);
            const bool raster = (GR<u32>(material + 0xd4) & 0x2e) != 0;
            if (raster != raster_flag) {
                raster_flag = raster;
                raster_object = GR<u64>(rd + (raster ? 0x3bf8 : 0x3bf0));
            }
            if (level.visibility && step.culled) {
                continue; // (the engine skips a culled primitive: not a dropped draw)
            }
            if (step_failed) {
                return Fail(PublishWhy::ResourceSet);
            }
            if (GR<u64>(vs + 0x420) != 0) {
                return Fail(PublishWhy::SpecialStage);
            }
            const s32 triangles = GR<s32>(step.record + 0x14);
            lap(PubMaterial);
            // ---- fixed state of (raster, pixel shader), interned once per view
            u32 fixed_index = static_cast<u32>(in.fixed.size());
            for (u32 i = 0; i < in.fixed.size(); ++i) {
                if (in.fixed[i].raster == raster_object && in.fixed[i].ps == ps) {
                    fixed_index = i;
                    break;
                }
            }
            if (fixed_index == in.fixed.size()) {
                Core::NativeDraw::FixedInputs fi;
                fi.blend = blend, fi.raster = raster_object, fi.depth_stencil = depth_stencil;
                fi.dsv = dsv, fi.ps = ps, fi.topology = 4, fi.target7 = target7 != 0, fi.stencil_ref = stencil_ref;
                fi.blend_factor = blend_factor;
                fi.viewport = in.viewport;
                FixedEntry e{.raster = raster_object, .ps = ps};
                e.fixed = Core::NativeDraw::FixedStateFrom(fi, &e.key);
                if (e.fixed == nullptr) {
                    return Fail(PublishWhy::FixedNull);
                }
                in.fixed.push_back(e);
            }
            lap(PubFixed);
            SpotCaster c;
            c.step = s, c.batch = bi, c.triangles = triangles, c.fixed = fixed_index;
            c.vs = R(vs), c.ps = R(ps);
            c.material_id = in.constants[mat_blocks[0]].id;
            if (level.group) {
                c.kind = 2;
                c.args = {.ref = R(level.indirect_buffer), .producer = Producer::InstanceCompute};
                c.args_offset = static_cast<u32>((u64{step.index} * 9 + at.view_type) * 0x18);
                c.instances = instance_word;
            } else {
                c.kind = 0;
                c.count = static_cast<u32>(triangles * 3);
                c.first = GR<u32>(step.record + 0x10);
                c.base_vertex = 0;
                c.instances = 1;
                instance_word = 1;
            }
            u32 index_format = 0, index_type = 0;
            std::memcpy(&index_format, words.data() + 0x60, 4);
            std::memcpy(&index_type, words.data() + 0x64, 4);
            c.index = {.view = R(word(0x58)), .format = index_format, .type = index_type};
            c.bindings.reserve(64);
            // (r3p12) the r3p11 caster template is gone: it never matched (r3p11 run: 0), since every caster changes a few slot words (its material's
            // views at PS 0x980.., its resource set's textures, VS slot 0's vertex data). Instead each slot word keeps its resolved reference while it stays
            // the same from one caster to the next (SlotRef): only the changed words are resolved again.
            u64 cb_bound = 0, cb_unread = 0, cb_unknown = 0;
            // ---- bindings, sorted by (stage, kind, slot), as the typed entry wants them
            for (u8 st = 0; st < 2; ++st) {
                const u64 shader = st == 0 ? vs : ps;
                const ShaderMasks& sm = MasksOf(shader);
                const std::array<u64, 2> srv_mask = sm.srv;
                const u64 sampler_mask = sm.sampler;
                u64 tl = __builtin_ia32_rdtsc();
                const auto lap_t = [&](u64& acc_ticks) {
                    const u64 now = __builtin_ia32_rdtsc();
                    acc_ticks += now - tl;
                    tl = now;
                };
                for (u32 i = 0; i < 128; ++i) {
                    const u64 object = word(0x580 + st * 0x400 + i * 8);
                    const bool named = ((srv_mask[i >> 6] >> (i & 63)) & 1) != 0;
                    if (object != 0 || named) {
                        // VS slot 0 (vertex data), 40-55 (mesh table) and 80+ (group table) may be this frame's GPU output (skinning, instancing)
                        const bool frame_gpu = st == 0 && (i == 0 || (i >= 40 && i < 56) || i >= 80);
                        c.bindings.push_back({.stage = st, .kind = 1, .slot = static_cast<u8>(i), .object = SlotRef(st * 128 + i, object),
                                              .producer = frame_gpu ? (i >= 80 ? Producer::InstanceCompute : Producer::FrameGpu) : Producer::Load});
                        c.alpha_test = c.alpha_test || (st == 1 && named);
                    }
                }
                lap_t(srv_loop_ticks);
                for (u32 i = 0; i < 16; ++i) {
                    const u64 object = sampler[st * 16 + i];
                    if (object != 0 || ((sampler_mask >> i) & 1) != 0) {
                        c.bindings.push_back({.stage = st, .kind = 2, .slot = static_cast<u8>(i), .object = SlotRef(256 + st * 16 + i, object)});
                    }
                }
                lap_t(sampler_loop_ticks);
                const bool masked = CbMaskOn() && sm.cb != 0;
                cb_unknown += CbMaskOn() && sm.cb == 0 ? 1 : 0;
                for (u32 i = 0; i < 16; ++i) {
                    const u64 object = word(0x280 + st * 0x80 + i * 8);
                    if (masked && ((sm.cb >> i) & 1) == 0) {
                        // (r3p10) the shader does not read this slot: no binding, no copy (the backend binds only the slots the stage reads)
                        cb_unread += object != 0 || cb_block[st][i] != NoBlock ? 1 : 0;
                        continue;
                    }
                    ++cb_bound;
                    Binding b{.stage = st, .kind = 3, .slot = static_cast<u8>(i), .object = SlotRef(288 + st * 16 + i, object), .producer = Producer::Owned};
                    if (cb_block[st][i] != NoBlock) {
                        b.block = cb_block[st][i];
                    } else if (object != 0) {
                        b.block = CopyCb(object, ConstSource::Inherited);
                        if (b.block == NoBlock) {
                            return false;
                        }
                    }
                    c.bindings.push_back(b);
                }
                lap_t(cb_loop_ticks);
            }
            C().cb_slots_bound.fetch_add(cb_bound, std::memory_order_relaxed);
            C().cb_slots_unread_skipped.fetch_add(cb_unread, std::memory_order_relaxed);
            C().cb_mask_unknown.fetch_add(cb_unknown, std::memory_order_relaxed);
            lap(PubBindings);
            in.effects.triangles += triangles;
            ++in.effects.draws;
            for (const u64 object : {vs, ps, blend, raster_object, depth_stencil}) {
                stamp_once(object);
            }
            if (SlotSetOn()) {
                // (r3p14) the binding class: one per distinct binding list in this publication (hash, then exact compare). Outside the step timers: this was
                // the r3p14 rise of setup_and_batches (0.23 -> 0.42 s); off with the slot sets (r3p15)
                const u64 bh = BindingsHash(c.bindings);
                std::vector<u32>& cands = twin_map[bh];
                for (const u32 j : cands) {
                    if (SameBindings(in.casters[j].bindings, c.bindings)) {
                        c.twin = j;
                        break;
                    }
                }
                if (c.twin == ~0u) {
                    c.twin = static_cast<u32>(in.casters.size());
                    cands.push_back(c.twin);
                    ++binding_classes;
                }
            }
            in.casters.push_back(std::move(c));
        }
        if (level.group) {
            const std::array<u8, 0x30> zeros{};
            put(0x70, zeros.data(), 16);
            put64(0x170, 0);
            put64(0x1f0, 0);
            put64(0x340, 0);
            if (group_bound) {
                cb_block[1][8] = NoBlock;
            }
            put(0x800, zeros.data(), 0x30);
        }
    }
    // ---- shared atlas operations around the unit (A4h, render thread): the clear before, the decompress after, the first lighting read (light mask S11)
    in.external.push_back({.kind = ExternalKind::AtlasClear, .resource = in.dsv, .rect = {}, .order = -1, .site = 0x024860c0});
    in.external.push_back({.kind = ExternalKind::DepthDecompress, .resource = in.dsv, .rect = {}, .order = 1, .site = 0x0247c680});
    if (const u64 lighting_view = GR<u64>(rd + 0x4188 + 8ull * (at.slot & 3)); lighting_view != 0) {
        in.external.push_back({.kind = ExternalKind::LightingRead, .resource = R(lighting_view), .rect = in.atlas_rect, .order = 2, .site = 0x01c6ed40});
        // (r3p14) the S15 shadowed AO samples the same view (rd+0x4188 for slot 0) on the async queue: a declared read after the unit (enforced by the AO
        // edge at its hook: the newest slot-0 task is in the stream before the AO dispatch)
        in.external.push_back({.kind = ExternalKind::AoRead, .resource = R(lighting_view), .rect = in.atlas_rect, .order = 3, .site = 0x01c63c52});
    }
    return true;
}

struct PublishArgs {
    Publisher* p;
    bool ok;
};

} // namespace

bool On() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_C8_SPOT_VIEW");
        return e != nullptr && e[0] == '1';
    }();
    return on;
}

void NoteGuestReadViolation(u64, const char*) {
    C().guest_read_violations.fetch_add(1, std::memory_order_relaxed);
}
u64 GuestReadViolations() {
    return C().guest_read_violations.load(std::memory_order_relaxed);
}

const char* PublishWhyName(PublishWhy why) {
    static constexpr const char* names[] = {"ok", "off", "no_frame_epoch", "frame_state", "load_cancelled", "special_stage", "unlearned", "resource_set", "group",
                                            "material_missing", "material_evicted", "material_identity", "const_size", "fixed_null", "fault"};
    static_assert(std::size(names) == static_cast<size_t>(PublishWhy::Count));
    return static_cast<size_t>(why) < std::size(names) ? names[static_cast<size_t>(why)] : "?";
}

std::shared_ptr<const SpotViewInput> PublishSpot(const PublishPoint& at, PublishWhy* why_out) {
    PublishWhy why = PublishWhy::Ok;
    std::shared_ptr<const SpotViewInput> result;
    auto in = std::make_unique<SpotViewInput>();
    if (!On()) {
        why = PublishWhy::Off;
    } else if (at.ctx == 0 || at.rd == 0 || at.fd == 0) {
        why = PublishWhy::Fault;
    } else if (u64 epoch = 0, begun = 0; !Store().FrameEpoch(at.fd, epoch, &begun)) {
        why = PublishWhy::NoFrameEpoch; // (NoteSceneDrawEnd not wired, or a load cancelled after this frame's SceneDraw)
    } else {
        SlotLedger& l = Ledger();
        in->version = {.load_epoch = l.load_epoch.load(std::memory_order_acquire), .frame = at.frame, .seq = 0, .material_epoch = epoch};
        in->view = at.view, in->slot = at.slot;
        in->scene_draws_begun_at_stamp = begun; // (r3p16: the SceneDraw begins counted when this frame's SceneDraw ended)
        Publisher p{.at = at, .in = *in, .material_epoch = epoch, .pub_store_seq = Store().SeqNow()};
        Store().NotePublished(epoch); // (r3p16: fills from now on land after this frame's kick)
        PublishArgs a{&p, false};
        const u64 run0 = NowNs();
        const bool guarded = Core::NativeDraw::GuardedCall([](void* v) { auto* a = static_cast<PublishArgs*>(v); a->ok = a->p->Run(); }, &a);
        {
            // (r3p10) sub-phases: the step sections measured inside Run; the rest of Run (frame words, staging, batches) is setup
            Counters& c = C();
            const u64 run = NowNs() - run0;
            u64 steps = 0;
            c.publish_slot_words_reused.fetch_add(p.slot_reused, std::memory_order_relaxed);
            c.pub_ref_hits.fetch_add(p.ref_hits, std::memory_order_relaxed), c.pub_ref_misses.fetch_add(p.ref_misses, std::memory_order_relaxed);
            c.pub_ref_new_ticks.fetch_add(p.ref_new_ticks, std::memory_order_relaxed);
            c.pub_srv_ticks.fetch_add(p.srv_loop_ticks, std::memory_order_relaxed), c.pub_sampler_ticks.fetch_add(p.sampler_loop_ticks, std::memory_order_relaxed);
            c.pub_cb_ticks.fetch_add(p.cb_loop_ticks, std::memory_order_relaxed);
            c.binding_classes.fetch_add(p.binding_classes, std::memory_order_relaxed);
            c.publish_slot_words_resolved.fetch_add(p.slot_resolved, std::memory_order_relaxed);
            c.publish_ref_ticks.fetch_add(p.ref_ticks, std::memory_order_relaxed);
            for (u32 ph = PubResourceSet; ph <= PubBindings; ++ph) {
                c.pub_ns[ph].fetch_add(p.pub_ns[ph], std::memory_order_relaxed);
                steps += p.pub_ns[ph];
            }
            c.pub_ns[PubSetup].fetch_add(run > steps ? run - steps : 0, std::memory_order_relaxed);
        }
        if (!guarded) {
            why = PublishWhy::Fault;
        } else if (!a.ok) {
            why = p.why != PublishWhy::Ok ? p.why : PublishWhy::Fault;
        } else if (in->version.load_epoch != l.load_epoch.load(std::memory_order_acquire)) {
            why = PublishWhy::LoadCancelled; // (a CancelLoad raced the publication)
        } else {
            // the next SceneDraw began before the copies ended: its scene slot writes could reach a slot this frame took after the group switch (the
            // margin-1 scene slots of writers-per-frame-evidence); the per-object bytes are kept but marked, never silently trusted
            if (l.scene_draws_begun.load(std::memory_order_acquire) > begun) {
                in->unproven |= UnprovenPerObjectOverlap;
            }
            in->version.seq = l.published[at.slot & 7].fetch_add(1, std::memory_order_acq_rel) + 1;
            Counters& c = C();
            c.published_casters.fetch_add(in->casters.size(), std::memory_order_relaxed);
            c.published_empty.fetch_add(in->casters.empty() ? 1 : 0, std::memory_order_relaxed);
            c.unproven_views.fetch_add(in->unproven != 0 ? 1 : 0, std::memory_order_relaxed);
            for (u32 b = 0; b < c.unproven_bit.size(); ++b) {
                c.unproven_bit[b].fetch_add((in->unproven >> b) & 1u, std::memory_order_relaxed);
            }
            u64 bytes = 0;
            for (const BufferBytes& b : in->constants) {
                bytes += b.bytes.size();
            }
            c.published_bytes.fetch_add(bytes, std::memory_order_relaxed);
            const u64 seal0 = NowNs();
            result = Seal(std::move(in), at.fingerprint);
            c.pub_ns[PubSeal].fetch_add(NowNs() - seal0, std::memory_order_relaxed);
        }
    }
    C().publish[static_cast<size_t>(why)].fetch_add(1, std::memory_order_relaxed);
    if (why_out != nullptr) {
        *why_out = why;
    }
    return result;
}

void NoteMaterialConstants(u64 light_object, u32 group, u32 ring_index, u64 buffer_object, const void* bytes, u32 size) {
    if (!On() || light_object == 0 || buffer_object == 0) {
        return;
    }
    std::vector<u8> views;
    bool second = false;
    if (group == 0) {
        // the texture views the fill's dirty path just wrote (the producer event of the views as of the constants): see MatVersion::views
        second = GR<u32>(light_object + 0x444) != 0;
        const size_t fixed = second ? 0x90 : 0x48;
        views.resize(fixed);
        GCopy(views.data(), light_object + 0x450, fixed);
        for (const auto [list, count, max] : {std::array<u32, 3>{0x4f0, 0x4f8, 62}, std::array<u32, 3>{0x4e0, 0x4e8, 72}}) {
            const u64 at = GR<u64>(light_object + list);
            const u32 n = at != 0 ? std::min<u32>(GR<u32>(light_object + count), max) : 0;
            const size_t pos = views.size();
            views.resize(pos + 4 + n * 8ull);
            std::memcpy(views.data() + pos, &n, 4);
            if (n != 0) {
                GCopy(views.data() + pos + 4, at, n * 8ull);
            }
        }
    }
    Store().Note(light_object, group, ring_index, buffer_object, GR<u64>(buffer_object + 0x10), bytes, size, group == 0 ? &views : nullptr, second,
                 Ledger().scene_draws_begun.load(std::memory_order_acquire));
}
void NoteSceneDrawBegin(u64) {
    if (On()) {
        Ledger().scene_draws_begun.fetch_add(1, std::memory_order_acq_rel);
        Store().SceneDrawBegin();
    }
}
void NoteSceneDrawEnd(u64 fd) {
    if (On()) {
        Store().SceneDrawEnd(fd, Ledger().scene_draws_begun.load(std::memory_order_acquire));
    }
}
bool OtherMaterialBytes(u64 light, u32 group, u64 epoch, bool newer, std::vector<u8>& out) {
    return Store().OtherBytes(light, group, epoch, newer, out);
}
bool NewerMaterialMatches(u64 light, u32 group, u64 epoch, u64 range_hash) {
    return Store().NewerMatches(light, group, epoch, range_hash);
}
N1Info ClassifyNewerMaterial(const SpotViewInput& in, const BufferBytes& blk, u32 group, u64 range_hash) {
    return Store().ClassifyNewer(blk.owner, group, blk.epoch, range_hash, blk.store_seq_at_publication, in.scene_draws_begun_at_stamp);
}
const char* N1ClassName(N1Class c) {
    static constexpr const char* names[] = {"none", "a_after_publication", "a_next_scene_draw", "b_boundary", "c_unclear"};
    return static_cast<size_t>(c) < std::size(names) ? names[static_cast<size_t>(c)] : "?";
}
u32 SealCheck(const SpotViewInput& in, u32& checked) {
    u32 bad = 0;
    checked = 0;
    for (const BufferBytes& b : in.constants) {
        if (b.shared == nullptr) {
            continue;
        }
        ++checked;
        const u64 h = G::ConstBlockHash(b.shared->bytes);
        if (h != b.shared->hash || b.shared->bytes.size() != b.bytes.size() || G::ConstBlockHash(b.bytes) != h) {
            ++bad;
        }
    }
    return bad;
}
nlohmann::json MaterialBoundaryReport() {
    return Store().BoundaryReport();
}
void CancelLoad() {
    Ledger().load_epoch.fetch_add(1, std::memory_order_acq_rel);
    Store().Cancel();
    std::scoped_lock lock{Matrices().m};
    Matrices().first.clear();
}
u64 MaterialEpochNow() {
    return Store().EpochNow();
}
u64 LoadEpoch() {
    return Ledger().load_epoch.load(std::memory_order_acquire);
}

u64 InputHash(const SpotViewInput& in) {
    Hasher h;
    h.Add(in.version.load_epoch), h.Add(in.version.frame), h.Add(in.version.material_epoch), h.Add(in.view), h.Add(in.slot);
    h.Ref(in.dsv), h.Ref(in.target7), h.Add(in.rtv_count);
    for (const auto& r : in.rtv) {
        h.Ref(r);
    }
    h.RectOf(in.atlas_rect);
    h.Add(in.viewport), h.Add(in.clear_depth);
    for (const FixedEntry& f : in.fixed) {
        h.Add(f.key), h.Add(f.raster), h.Add(f.ps);
    }
    for (const BufferBytes& b : in.constants) {
        h.Add(b.source), h.Add(b.engine_object), h.Add(b.id), h.Add(b.ring_index), h.Add(b.version), h.Bytes(b.bytes), h.Add(b.owner), h.Add(b.epoch);
    }
    for (const SpotCaster& c : in.casters) {
        h.Add(c.step), h.Add(c.batch), h.Add(c.kind), h.Add(c.count), h.Add(c.first), h.Add(c.instances), h.Add(c.base_vertex), h.Add(c.triangles);
        h.Ref(c.index.view), h.Add(c.index.format), h.Add(c.index.type), h.Ref(c.args.ref), h.Add(c.args.producer), h.Add(c.args_offset);
        h.Ref(c.vs), h.Ref(c.ps), h.Add(c.fixed), h.Add(c.material_id), h.Add(c.alpha_test);
        for (const Binding& b : c.bindings) {
            h.Add(b.stage), h.Add(b.kind), h.Add(b.slot), h.Ref(b.object), h.Add(b.block), h.Add(b.producer);
        }
    }
    for (const ExternalOp& e : in.external) {
        h.Add(e.kind), h.Ref(e.resource), h.RectOf(e.rect), h.Add(e.order), h.Add(e.site);
    }
    h.Add(in.effects.triangles), h.Add(in.effects.draws), h.Add(in.effects.stamp);
    for (const u64 o : in.effects.stamp_objects) {
        h.Add(o);
    }
    for (const auto& [a, b] : in.effects.variant_stores) {
        h.Add(a), h.Add(b);
    }
    h.Add(in.unproven);
    return h.h;
}

void DropShared(SpotViewInput& in) {
    for (BufferBytes& b : in.constants) {
        b.shared.reset();
    }
}

// ------------------------------------------------------------------------------------------------------------------------------------- the plan
BuildResult BuildSpotPlan(const SpotViewInput& in, ViewPlan& out) {
    Counters& cnt = C();
    cnt.builds.fetch_add(1, std::memory_order_relaxed);
    const auto fail = [&](const char* reason) {
        cnt.build_failed.fetch_add(1, std::memory_order_relaxed);
        return BuildResult{false, reason, 0};
    };
    out.version = in.version;
    out.view = in.view, out.slot = in.slot;
    out.atlas_load = LoadOp::ClearExternal; // A4h's ClearDepthStencilView (0x024860c0, depth 1.0) runs before the unit (external, ordered)
    out.clear_depth = in.clear_depth;
    out.atlas_rect = in.atlas_rect;
    out.dsv = in.dsv;
    out.depth_store = StoreOp::StoreThenDecompressExternal;
    out.external = in.external;
    out.effects = in.effects;
    out.unproven = in.unproven;
    out.accesses.clear();
    if (in.dsv.object == 0) {
        return fail("no_depth_target");
    }
    if (out.draws.size() > in.casters.size()) {
        out.draws.resize(in.casters.size());
    }
    out.draws.reserve(in.casters.size());
    while (out.draws.size() < in.casters.size()) {
        out.draws.emplace_back();
    }
    std::vector<Access>& acc = out.accesses;
    acc.reserve(256);
    // (r3p9) one declaration per (resource, generation, range, rectangle, direction, order), merged as it is added: the first one keeps its object and
    // producer, later ones add their stages (what the former sort-then-merge over every per-draw read gave, without a per-draw entry: ~30 reads a caster)
    struct AccKey {
        u64 id, gen, offset, size;
        u32 x, y, w, h;
        s32 order;
        bool write;
        bool operator==(const AccKey&) const = default;
    };
    struct AccKeyHash {
        size_t operator()(const AccKey& k) const {
            u64 h = k.id * 0x9e3779b97f4a7c15ull ^ (k.gen + 0x632be59bd9b4e019ull);
            h = (h ^ k.offset) * 0x9e3779b97f4a7c15ull ^ k.size;
            h = (h ^ (u64{k.x} << 32 | k.y)) * 0x9e3779b97f4a7c15ull ^ (u64{k.w} << 32 | k.h);
            h = (h ^ static_cast<u32>(k.order) ^ (k.write ? 1ull << 40 : 0)) * 0x9e3779b97f4a7c15ull;
            return static_cast<size_t>(h ^ (h >> 31));
        }
    };
    // (r3p12) an open-addressed table (linear probing, power-of-two size, a stamp per slot instead of a clear) in place of std::unordered_map: one probe
    // compares the key with the access it names; no node allocation per new key
    struct AccSlot {
        u32 stamp{}, index{};
    };
    thread_local std::vector<AccSlot> table(4096);
    thread_local u32 stamp = 0;
    if (++stamp == 0) {
        std::fill(table.begin(), table.end(), AccSlot{});
        stamp = 1;
    }
    const auto same = [](const Access& x, const Access& a) {
        return x.resource_id == a.resource_id && x.generation == a.generation && x.offset == a.offset && x.size == a.size && x.rect == a.rect &&
               x.write == a.write && x.order == a.order;
    };
    const auto slot_of = [&](const Access& a) {
        const AccKey k{a.resource_id, a.generation, a.offset, a.size, a.rect.x, a.rect.y, a.rect.w, a.rect.h, a.order, a.write};
        const size_t mask = table.size() - 1;
        size_t i = AccKeyHash{}(k) & mask;
        while (table[i].stamp == stamp && !same(acc[table[i].index], a)) {
            i = (i + 1) & mask;
        }
        return i;
    };
    u64 raw_accesses = 0, add_ticks = 0;
    const auto add = [&](const Access& a) {
        const u64 t0 = __builtin_ia32_rdtsc();
        ++raw_accesses;
        if ((acc.size() + 1) * 2 > table.size()) { // (grow: re-insert this build's entries)
            table.assign(table.size() * 2, AccSlot{});
            for (u32 j = 0; j < acc.size(); ++j) {
                table[slot_of(acc[j])] = {stamp, j};
            }
        }
        const size_t i = slot_of(a);
        if (table[i].stamp != stamp) {
            table[i] = {stamp, static_cast<u32>(acc.size())};
            acc.push_back(a);
        } else {
            acc[table[i].index].stage |= a.stage;
        }
        add_ticks += __builtin_ia32_rdtsc() - t0;
    };
    const auto read = [&](const G::ObjectRef& r, u32 stage, Producer producer, u64 offset = 0, u64 size = ~0ull) {
        if (r.object != 0) {
            add({.resource_id = r.id, .generation = r.pointer_gen, .object = r.object, .offset = offset, .size = size, .stage = stage, .producer = producer});
        }
    };
    u64 constant_bytes = 0;
    u64 cnt_templ = 0, cnt_templ_diff = 0; // (r3p11) draws made from the previous draw's slots; the bindings that differed there
    u64 sets_made = 0, sets_reused = 0;    // (r3p14)
    u64 t_shared_check = 0, t_copy = 0, t_loop = 0, t_intern_hits = 0, t_intern_misses = 0; // (r3p16, TSC)
    bool prev_all_shared = false;
    // (r3p16) the per-unit binding interning table (TLG_C8_VIEW_INTERN=1): binding -> its slot (open-addressed, stamped per build)
    struct InternSlot {
        u32 stamp{}, index{};
    };
    thread_local std::vector<InternSlot> intern_table(4096);
    thread_local std::vector<Binding> intern_keys;
    thread_local std::vector<G::SlotBinding> intern_slots;
    thread_local u32 intern_stamp = 0;
    if (++intern_stamp == 0) {
        std::fill(intern_table.begin(), intern_table.end(), InternSlot{});
        intern_stamp = 1;
    }
    intern_keys.clear(), intern_slots.clear();
    const auto intern_hash = [](const Binding& b) {
        u64 h = (u64{b.stage} | u64{b.kind} << 8 | u64{b.slot} << 16 | u64{static_cast<u8>(b.producer)} << 24 | u64{b.block} << 32) * 0x9e3779b97f4a7c15ull;
        h = (h ^ b.object.object) * 0x9e3779b97f4a7c15ull;
        h = (h ^ b.object.id ^ (u64{b.object.pointer_gen} << 40)) * 0x9e3779b97f4a7c15ull;
        return static_cast<size_t>(h ^ (h >> 31));
    };
    const auto intern_slot_of = [&](const Binding& b) {
        const size_t mask = intern_table.size() - 1;
        size_t i = intern_hash(b) & mask;
        while (intern_table[i].stamp == intern_stamp && !SameBinding(intern_keys[intern_table[i].index], b)) {
            i = (i + 1) & mask;
        }
        return i;
    };
    const auto Interned = [&](const Binding& b) -> u32 {
        const size_t i = intern_slot_of(b);
        return intern_table[i].stamp == intern_stamp ? intern_table[i].index : ~0u;
    };
    const auto Intern = [&](const Binding& b, const G::SlotBinding& sb) {
        if ((intern_keys.size() + 1) * 2 > intern_table.size()) {
            intern_table.assign(intern_table.size() * 2, InternSlot{});
            for (u32 j = 0; j < intern_keys.size(); ++j) {
                intern_table[intern_slot_of(intern_keys[j])] = {intern_stamp, j};
            }
        }
        intern_table[intern_slot_of(b)] = {intern_stamp, static_cast<u32>(intern_keys.size())};
        intern_keys.push_back(b);
        intern_slots.push_back(sb);
    };
    thread_local std::vector<std::shared_ptr<const G::SlotSet>> sets;
    sets.assign(in.casters.size(), nullptr);
    std::array<u64, BuildCount> bt{}; // (r3p10) sub-phase time of this build
    u64 tb = NowNs();
    for (u32 i = 0; i < in.casters.size(); ++i) {
        const SpotCaster& c = in.casters[i];
        if (c.kind != 0 && c.kind != 2) {
            return fail("caster_kind");
        }
        if (c.fixed >= in.fixed.size()) {
            return fail("caster_fixed");
        }
        if (c.index.view.object == 0 || (c.kind == 2 && c.args.ref.object == 0)) {
            return fail("caster_input_missing");
        }
        PlannedDraw& pd = out.draws[i];
        pd.caster = i;
        G::DrawDesc& d = pd.desc;
        d.Clear();
        d.kind = c.kind;
        d.count = c.count, d.first = c.first, d.instances = c.instances, d.base_vertex = c.base_vertex;
        d.index = c.index;
        d.args = c.args.ref, d.args_offset = c.args_offset;
        d.vs = c.vs, d.ps = c.ps;
        d.fetch = 0, d.input_layout = 0, d.vertex_count = 0;
        d.fixed = in.fixed[c.fixed].fixed;
        d.fixed_key = in.fixed[c.fixed].key;
        d.rtv_count = in.rtv_count;
        for (u32 r = 0; r < 7; ++r) {
            d.rtv[r] = in.rtv[r];
        }
        d.rtv[7] = in.target7;
        d.dsv = in.dsv;
        {
            const u64 now = NowNs();
            bt[BuildDesc] += now - tb;
            tb = now;
        }
        u64 copy_ns = 0;
        // (r3p11) the previous caster's bindings as a template: with every constant block shared (no offset into this draw's own bytes), a binding equal to
        // the previous caster's at the same position gives the same slot and declared the same access already (same key, same stage): only the
        // differing ones are made. Equal records: the slots are the ones the full path makes.
        const SpotCaster* prev = i != 0 ? &in.casters[i - 1] : nullptr;
        u64 tt = __builtin_ia32_rdtsc();
        const auto lap_t = [&](u64& acc_ticks) {
            const u64 now = __builtin_ia32_rdtsc();
            acc_ticks += now - tt;
            tt = now;
        };
        const auto all_shared = [&](const SpotCaster& x) {
            for (const Binding& b : x.bindings) {
                if (b.kind == 3 && b.block != NoBlock && (b.block >= in.constants.size() || in.constants[b.block].shared == nullptr)) {
                    return false;
                }
            }
            return true;
        };
        // (r3p14) a binding class with every block shared: one slot set per class per unit; a later draw of the class takes the set (its accesses were
        // declared by the first: the same keys, the same stages) and makes no slot
        // (r3p16) once per caster (it was evaluated up to three times a draw); the previous caster's answer is kept
        const bool c_shared = all_shared(c);
        const bool prev_shared = prev_all_shared;
        prev_all_shared = c_shared;
        lap_t(t_shared_check);
        const bool set_path = SlotSetOn() && c.twin < sets.size() && c_shared;
        if (set_path && sets[c.twin] != nullptr) {
            d.slot_set = sets[c.twin];
            ++sets_reused;
        }
        const bool set_reused = d.slot_set != nullptr;
        // (r3p16) TLG_C8_VIEW_INTERN=1 (default off; an experiment): every binding of an all-shared caster is interned per unit (its slot made and its
        // access declared once); the draw's slot list is built by copying the interned slots
        const bool intern = InternOn() && c_shared;
        const bool templ = !set_path && !intern && prev != nullptr && prev->bindings.size() == c.bindings.size() && c_shared && prev_shared &&
                           out.draws[i - 1].desc.slots.size() == c.bindings.size();
        if (templ) {
            d.slots = out.draws[i - 1].desc.slots;
            ++cnt_templ;
        }
        lap_t(t_copy);
        if (intern) {
            d.slots.reserve(c.bindings.size());
            for (const Binding& b : c.bindings) {
                const u32 idx = Interned(b);
                if (idx != ~0u) {
                    ++t_intern_hits;
                    d.slots.push_back(intern_slots[idx]);
                    continue;
                }
                ++t_intern_misses;
                G::SlotBinding sb{.stage = b.stage, .kind = b.kind, .slot = b.slot};
                if (b.kind == 3) {
                    if (b.block != NoBlock) {
                        const BufferBytes& blk = in.constants[b.block];
                        add({.resource_id = OwnedResourceId(in.slot, in.version.seq, b.block), .offset = 0, .size = blk.bytes.size(),
                             .stage = StageOwned | (b.stage == 0 ? StageVertex : StagePixel), .producer = Producer::Owned});
                        sb.cb.kind = G::ConstRange::Kind::Shared;
                        sb.cb.block = blk.shared;
                        sb.cb.buffer = b.object;
                    }
                } else {
                    sb.object = b.object;
                    if (b.kind == 1) {
                        read(b.object, b.stage == 0 ? StageVertex : StagePixel, b.producer);
                    }
                }
                Intern(b, sb);
                d.slots.push_back(std::move(sb));
            }
        }
        // owned constant blocks of this draw, 256-aligned, each block once (r3p9: the size first, then one allocation; the blocks appended)
        std::array<std::pair<u32, u32>, 40> placed{};
        u32 placed_count = 0;
        if (!templ) {
            u32 total = 0, n = 0;
            std::array<u32, 40> seen{};
            for (const Binding& b : c.bindings) {
                if (b.kind != 3 || b.block == NoBlock || b.block >= in.constants.size() || in.constants[b.block].shared != nullptr ||
                    std::find(seen.begin(), seen.begin() + n, b.block) != seen.begin() + n) {
                    continue;
                }
                if (n == seen.size()) {
                    break; // (the placement below reports the overflow)
                }
                seen[n++] = b.block;
                total = ((total + 255u) & ~255u) + static_cast<u32>(in.constants[b.block].bytes.size());
            }
            d.constants.reserve(total);
            d.slots.reserve(c.bindings.size());
        }
        for (u32 k = 0; k < c.bindings.size() && !set_reused && !intern; ++k) {
            const Binding& b = c.bindings[k];
            if (templ) {
                const Binding& p = prev->bindings[k];
                if (p.stage == b.stage && p.kind == b.kind && p.slot == b.slot && p.object.object == b.object.object && p.object.id == b.object.id &&
                    p.object.pointer_gen == b.object.pointer_gen && p.block == b.block && p.producer == b.producer) {
                    continue; // (slot k as the previous draw's; its access already declared)
                }
                ++cnt_templ_diff;
            }
            G::SlotBinding sb{.stage = b.stage, .kind = b.kind, .slot = b.slot};
            if (b.kind == 3) {
                if (b.block != NoBlock) {
                    if (b.block >= in.constants.size() || in.constants[b.block].bytes.empty()) {
                        return fail("caster_block");
                    }
                    const BufferBytes& blk = in.constants[b.block];
                    const std::vector<u8>& bytes = blk.bytes;
                    if (blk.shared != nullptr) {
                        // (r3p11) the published block itself: nothing copied into the draw (the backend binds it through its dedupe with the block's hash)
                        add({.resource_id = OwnedResourceId(in.slot, in.version.seq, b.block), .offset = 0, .size = bytes.size(),
                             .stage = StageOwned | (b.stage == 0 ? StageVertex : StagePixel), .producer = Producer::Owned});
                        sb.cb.kind = G::ConstRange::Kind::Shared;
                        sb.cb.block = blk.shared;
                        sb.cb.buffer = b.object;
                    } else {
                        u32 offset = ~0u;
                        for (u32 q = 0; q < placed_count; ++q) {
                            if (placed[q].first == b.block) {
                                offset = placed[q].second;
                                break;
                            }
                        }
                        if (offset == ~0u) {
                            if (placed_count == placed.size()) {
                                return fail("caster_blocks_overflow");
                            }
                            offset = (static_cast<u32>(d.constants.size()) + 255u) & ~255u;
                            const u64 c0 = NowNs();
                            d.constants.resize(offset); // (the alignment gap: zero, as before)
                            d.constants.insert(d.constants.end(), bytes.begin(), bytes.end());
                            copy_ns += NowNs() - c0;
                            placed[placed_count++] = {b.block, offset};
                            add({.resource_id = OwnedResourceId(in.slot, in.version.seq, b.block), .offset = 0, .size = bytes.size(),
                                 .stage = StageOwned | (b.stage == 0 ? StageVertex : StagePixel), .producer = Producer::Owned});
                        }
                        sb.cb.kind = G::ConstRange::Kind::Owned;
                        sb.cb.offset = offset;
                        sb.cb.size = static_cast<u32>(bytes.size());
                        sb.cb.buffer = b.object;
                    }
                }
            } else {
                sb.object = b.object;
                if (b.kind == 1) {
                    read(b.object, b.stage == 0 ? StageVertex : StagePixel, b.producer);
                }
            }
            if (templ) {
                d.slots[k] = std::move(sb);
            } else {
                d.slots.push_back(std::move(sb));
            }
        }
        lap_t(t_loop);
        if (set_path && !set_reused) {
            d.slot_set = G::MakeSlotSet(std::move(d.slots)); // (the bindings are already in (stage, kind, slot) order: its sort keeps binding k at k)
            d.slots.clear();
            sets[c.twin] = d.slot_set;
            ++sets_made;
        }
        constant_bytes += d.constants.size();
        read(c.index.view, StageIndex, Producer::Load);
        if (c.kind == 2) {
            read(c.args.ref, StageIndirect, c.args.producer, c.args_offset, 20);
        }
        const u64 now = NowNs();
        bt[BuildConstants] += copy_ns;
        bt[BuildBindings] += now - tb > copy_ns ? now - tb - copy_ns : 0;
        tb = now;
    }
    add({.resource_id = in.dsv.id, .generation = in.dsv.pointer_gen, .object = in.dsv.object, .rect = in.atlas_rect, .write = true, .stage = StageDepth,
         .producer = Producer::AtlasExternal});
    for (const ExternalOp& e : in.external) {
        add({.resource_id = e.resource.id, .generation = e.resource.pointer_gen, .object = e.resource.object, .rect = e.rect,
             .write = e.kind != ExternalKind::LightingRead && e.kind != ExternalKind::AoRead, .stage = StageExternal, .producer = Producer::AtlasExternal, .order = e.order});
    }
    // one declaration per (resource, generation, range, rectangle, direction, order); stages merged
    const auto key = [](const Access& a) {
        return std::tie(a.resource_id, a.generation, a.offset, a.size, a.rect.x, a.rect.y, a.rect.w, a.rect.h, a.write, a.order);
    };
    std::stable_sort(acc.begin(), acc.end(), [&](const Access& a, const Access& b) { return key(a) < key(b); }); // (keys are unique now: the same order)
    u32 w = 0;
    for (u32 r = 0; r < acc.size(); ++r) {
        if (w != 0 && key(acc[w - 1]) == key(acc[r])) {
            acc[w - 1].stage |= acc[r].stage;
            continue;
        }
        acc[w++] = acc[r];
    }
    acc.resize(w);
    bt[BuildAccessesFinal] += NowNs() - tb;
    for (u32 ph = 0; ph < BuildCount; ++ph) {
        cnt.build_ns[ph].fetch_add(bt[ph], std::memory_order_relaxed);
    }
    cnt.built_draws.fetch_add(in.casters.size(), std::memory_order_relaxed);
    cnt.plan_accesses_raw.fetch_add(raw_accesses, std::memory_order_relaxed);
    cnt.plan_accesses.fetch_add(acc.size(), std::memory_order_relaxed);
    cnt.plan_constant_bytes.fetch_add(constant_bytes, std::memory_order_relaxed);
    cnt.build_template_draws.fetch_add(cnt_templ, std::memory_order_relaxed);
    cnt.build_add_ticks.fetch_add(add_ticks, std::memory_order_relaxed);
    cnt.slot_sets_made.fetch_add(sets_made, std::memory_order_relaxed);
    cnt.build_copy_ticks.fetch_add(t_copy, std::memory_order_relaxed), cnt.build_shared_check_ticks.fetch_add(t_shared_check, std::memory_order_relaxed);
    cnt.build_loop_ticks.fetch_add(t_loop, std::memory_order_relaxed);
    cnt.build_intern_hits.fetch_add(t_intern_hits, std::memory_order_relaxed), cnt.build_intern_misses.fetch_add(t_intern_misses, std::memory_order_relaxed);
    intern_slots.clear(); // (the draws hold their copies; release the shared blocks)
    cnt.slot_sets_reused.fetch_add(sets_reused, std::memory_order_relaxed);
    sets.clear(); // (the draws hold their sets)
    cnt.build_template_bindings_remade.fetch_add(cnt_templ_diff, std::memory_order_relaxed);
    return {true, nullptr, static_cast<u32>(in.casters.size())};
}

u64 PlanHash(const ViewPlan& p) {
    Hasher h;
    h.Add(p.version.load_epoch), h.Add(p.version.frame), h.Add(p.version.seq), h.Add(p.version.material_epoch), h.Add(p.view), h.Add(p.slot);
    h.Add(p.atlas_load), h.Add(p.clear_depth), h.RectOf(p.atlas_rect), h.Ref(p.dsv), h.Add(p.depth_store);
    for (const PlannedDraw& pd : p.draws) {
        const G::DrawDesc& d = pd.desc;
        h.Add(pd.caster), h.Add(d.kind), h.Add(d.count), h.Add(d.first), h.Add(d.instances), h.Add(d.base_vertex);
        h.Ref(d.index.view), h.Add(d.index.format), h.Add(d.index.type), h.Ref(d.args), h.Add(d.args_offset), h.Ref(d.vs), h.Ref(d.ps);
        h.Add(d.fixed_key), h.Add(d.rtv_count);
        for (const auto& r : d.rtv) {
            h.Ref(r);
        }
        h.Ref(d.dsv);
        for (const G::SlotBinding& s : G::SlotsOf(d)) {
            h.Add(s.stage), h.Add(s.kind), h.Add(s.slot), h.Ref(s.object), h.Add(s.cb.kind), h.Add(s.cb.offset), h.Add(s.cb.size), h.Ref(s.cb.buffer);
            h.Add(s.cb.block != nullptr ? s.cb.block->hash : u64{0}); // (r3p11: a shared block by its content hash, taken once)
        }
        h.Bytes(d.constants);
    }
    for (const Access& a : p.accesses) {
        h.Add(a.resource_id), h.Add(a.generation), h.Add(a.offset), h.Add(a.size), h.RectOf(a.rect), h.Add(a.write), h.Add(a.stage), h.Add(a.producer),
            h.Add(a.order);
    }
    return h.h;
}

u32 StaleRefs(const ViewPlan& plan, u32 (*current)(u64 object)) {
    u32 stale = 0;
    const auto check = [&](const G::ObjectRef& r) {
        stale += r.object != 0 && current(r.object) != r.pointer_gen ? 1u : 0u;
    };
    check(plan.dsv);
    for (const PlannedDraw& pd : plan.draws) {
        const G::DrawDesc& d = pd.desc;
        check(d.vs), check(d.ps), check(d.index.view), check(d.args);
        for (const G::SlotBinding& s : G::SlotsOf(d)) {
            check(s.kind == 3 ? G::ObjectRef{} : s.object);
        }
    }
    return stale;
}

bool Conflicts(const Access& a, const Access& b) {
    if (a.resource_id != b.resource_id || a.generation != b.generation || (!a.write && !b.write)) {
        return false;
    }
    if (a.size != ~0ull && b.size != ~0ull && (a.offset + a.size <= b.offset || b.offset + b.size <= a.offset)) {
        return false;
    }
    if (a.rect.w != 0 && b.rect.w != 0 &&
        (a.rect.x + a.rect.w <= b.rect.x || b.rect.x + b.rect.w <= a.rect.x || a.rect.y + a.rect.h <= b.rect.y || b.rect.y + b.rect.h <= a.rect.y)) {
        return false;
    }
    return true;
}

AdmitWhy Admit(const SpotViewInput& in) {
    const AdmitWhy w = AdmitWith(Ledger(), in);
    C().admit[static_cast<size_t>(w)].fetch_add(1, std::memory_order_relaxed);
    return w;
}
void NoteCommitted(const SpotViewInput& in) {
    CommitWith(Ledger(), in);
}

nlohmann::json Report() {
    Counters& c = C();
    nlohmann::json publish = nlohmann::json::object();
    for (u32 i = 0; i < static_cast<u32>(PublishWhy::Count); ++i) {
        if (const u64 v = c.publish[i].load(std::memory_order_relaxed); v != 0) {
            publish[PublishWhyName(static_cast<PublishWhy>(i))] = v;
        }
    }
    const auto v = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    return {{"on", On()},
            {"publish", publish},
            {"published_casters", v(c.published_casters)},
            {"published_bytes", v(c.published_bytes)},
            {"published_empty", v(c.published_empty)},
            {"unproven_views", v(c.unproven_views)},
            {"live_inputs", v(c.live_inputs)},
            {"live_bytes", v(c.live_bytes)},
            {"peak_live_inputs", v(c.peak_live_inputs)},
            {"pass_object_vsharp_differs", v(c.pass_object_vsharp_differs)},
            {"const_copy",
             {{"from_frame_ring", v(c.const_from[0])}, {"from_guest_ring", v(c.const_from[1])}, {"from_guest_memory", v(c.const_from[2])},
              {"refused", {{"address_zero", v(c.const_address_zero)}, {"size_zero", v(c.const_size_zero)}, {"size_too_big", v(c.const_size_too_big)},
                           {"straddles_ring_end", v(c.const_straddle)}, {"not_resolvable", v(c.const_unresolvable)}}},
              {"refused_by_source", {{"inherited", v(c.const_by_source[0])}, {"pass_object", v(c.const_by_source[1])}, {"group", v(c.const_by_source[5])}}},
              {"last_refused_address", v(c.const_last_address)}, {"last_refused_size", v(c.const_last_size)}}},
            {"material_selected", v(c.material_selected)},
            {"material_version_intent",
             {{"live_ring_same_as_frame_version", v(c.material_live_same)}, {"live_ring_ahead_of_frame_version", v(c.material_live_ahead)},
              {"views_live_same", v(c.views_live_same)}, {"views_live_differs", v(c.views_live_differs)}}},
            {"unproven_bits",
             {{"material_matrices", v(c.unproven_bit[0])}, {"group_staging", v(c.unproven_bit[1])}, {"texture_views", v(c.unproven_bit[2])},
              {"per_object_overlap", v(c.unproven_bit[3])}, {"matrices_first_seen", v(c.matrices_first_seen)}, {"matrices_changed", v(c.matrices_changed)}}},
            {"builds", v(c.builds)},
            {"build_failed", v(c.build_failed)},
            {"built_draws", v(c.built_draws)},
            {"cost",
             {{"resource_set_blocks", v(c.rs_blocks)}, {"resource_set_reused", v(c.rs_reused)},
              {"group_cb_from_cached_source_not_frame_ring", v(c.const_cached_instead_of_frame_ring)}, {"plan_accesses_before_merge", v(c.plan_accesses_raw)},
              {"plan_accesses", v(c.plan_accesses)}, {"plan_constant_bytes", v(c.plan_constant_bytes)},
              {"publish_ns", [&] {
                   nlohmann::json j = nlohmann::json::object();
                   for (u32 i = 0; i < PubCount; ++i) {
                       j[PubPhaseNames[i]] = v(c.pub_ns[i]);
                   }
                   return j;
               }()},
              {"build_ns", [&] {
                   nlohmann::json j = nlohmann::json::object();
                   for (u32 i = 0; i < BuildCount; ++i) {
                       j[BuildPhaseNames[i]] = v(c.build_ns[i]);
                   }
                   return j;
               }()},
              {"shared", {{"on", SharedOn()}, {"blocks", v(c.shared_blocks)}, {"build_template_draws", v(c.build_template_draws)},
                          {"build_template_bindings_remade", v(c.build_template_bindings_remade)}, {"publish_template_casters_retired", v(c.publish_template_casters)},
                          {"build_add_tsc_ticks", v(c.build_add_ticks)}, {"publish_resolve_tsc_ticks", v(c.publish_ref_ticks)},
                          {"publish_slot_words_reused", v(c.publish_slot_words_reused)},
                          {"tsc", {{"publish_srv_loop", v(c.pub_srv_ticks)}, {"publish_sampler_loop", v(c.pub_sampler_ticks)},
                                   {"publish_cb_loop_with_copy", v(c.pub_cb_ticks)}, {"publish_ref_new", v(c.pub_ref_new_ticks)},
                                   {"publish_ref_hits", v(c.pub_ref_hits)}, {"publish_ref_misses", v(c.pub_ref_misses)},
                                   {"build_template_copy", v(c.build_copy_ticks)}, {"build_shared_check", v(c.build_shared_check_ticks)},
                                   {"build_bindings_loop_incl_add", v(c.build_loop_ticks)}, {"build_intern_hits", v(c.build_intern_hits)},
                                   {"build_intern_misses", v(c.build_intern_misses)}}},
                          {"slotset", {{"on", SlotSetOn()}, {"binding_classes", v(c.binding_classes)}, {"made", v(c.slot_sets_made)}, {"reused", v(c.slot_sets_reused)}}}, {"publish_slot_words_resolved", v(c.publish_slot_words_resolved)}}},
              {"cb_slots", {{"mask_on", CbMaskOn()}, {"bound", v(c.cb_slots_bound)}, {"unread_skipped", v(c.cb_slots_unread_skipped)},
                            {"shader_mask_empty_kept_all", v(c.cb_mask_unknown)}}}}},
            {"producer_guest_reads", v(c.guest_read_violations)},
            {"admit", {{"ok", v(c.admit[0])}, {"stale_load", v(c.admit[1])}, {"slot_reused", v(c.admit[2])}}},
            {"load_epoch", LoadEpoch()},
            {"material_store", Store().Report()}};
}

// ------------------------------------------------------------------------------------------------------------------------------ private fixtures
namespace {

/// A synthetic published view (no engine object behind any reference; nothing is dereferenced): three casters (indexed, indirect group, cutout)
std::unique_ptr<SpotViewInput> Fixture(u64 load_epoch, u64 seq, u32 slot, const std::vector<u8>& material_bytes) {
    auto in = std::make_unique<SpotViewInput>();
    in->version = {.load_epoch = load_epoch, .frame = 100 + seq, .seq = seq, .material_epoch = 7};
    in->view = slot + 1, in->slot = slot;
    in->dsv = {.object = 0x10000 + slot * 0x100, .id = 1000 + slot, .pointer_gen = 1};
    in->atlas_rect = {0, 0, 512, 512};
    const auto bytes = [](u32 n, u8 seed) {
        std::vector<u8> b(n);
        for (u32 i = 0; i < n; ++i) {
            b[i] = static_cast<u8>(seed + i * 7);
        }
        return b;
    };
    in->constants.push_back({.source = ConstSource::Inherited, .engine_object = 0x20000, .id = 2000, .bytes = bytes(0x2b0, 1)});
    in->constants.push_back({.source = ConstSource::PassObject, .engine_object = 0x20100, .id = 2001, .bytes = bytes(0x130, 2)});
    in->constants.push_back({.source = ConstSource::Material, .engine_object = 0x20200, .id = 2002, .ring_index = 1, .version = 1, .bytes = material_bytes});
    in->constants.push_back({.source = ConstSource::ResourceSet, .engine_object = 0x20300, .id = 2003, .bytes = bytes(0x100, 4)});
    in->constants.push_back({.source = ConstSource::Group, .engine_object = 0x20400, .id = 2004, .bytes = bytes(0x40, 5)});
    in->fixed.push_back({.fixed = nullptr, .key = {1, 2, 3}, .raster = 0x30000, .ps = 0x31000});
    const auto ref = [](u64 o) { return G::ObjectRef{.object = o, .id = o >> 4, .pointer_gen = 1}; };
    const auto cbs = [&](SpotCaster& c, bool group) {
        for (u8 st = 0; st < 2; ++st) {
            c.bindings.push_back({.stage = st, .kind = 1, .slot = 0, .object = ref(0x40000 + st), .producer = st == 0 ? Producer::FrameGpu : Producer::Load});
            c.bindings.push_back({.stage = st, .kind = 2, .slot = 0, .object = ref(0x41000)});
            c.bindings.push_back({.stage = st, .kind = 3, .slot = 0, .object = ref(0x20000), .block = 0, .producer = Producer::Owned});
            c.bindings.push_back({.stage = st, .kind = 3, .slot = 1, .object = ref(0x20100), .block = 1, .producer = Producer::Owned});
            c.bindings.push_back({.stage = st, .kind = 3, .slot = 2, .object = ref(0x20200), .block = 2, .producer = Producer::Owned});
            if (group && st == 1) {
                c.bindings.push_back({.stage = st, .kind = 3, .slot = 8, .object = ref(0x20400), .block = 4, .producer = Producer::Owned});
            }
            c.bindings.push_back({.stage = st, .kind = 3, .slot = 12, .object = ref(0x20300), .block = 3, .producer = Producer::Owned});
        }
    };
    SpotCaster a{.step = 0, .batch = 0, .kind = 0, .count = 300, .first = 0, .triangles = 100};
    a.index = {.view = ref(0x50000), .format = 0x39, .type = 0};
    a.vs = ref(0x60000), a.ps = ref(0x31000);
    cbs(a, false);
    SpotCaster b{.step = 1, .batch = 1, .kind = 2, .instances = 4, .triangles = 40};
    b.index = {.view = ref(0x50100), .format = 0x39, .type = 0};
    b.args = {.ref = ref(0x70000), .producer = Producer::InstanceCompute};
    b.args_offset = 3 * 0x18;
    b.vs = ref(0x60100), b.ps = ref(0x31000);
    cbs(b, true);
    SpotCaster c{.step = 2, .batch = 2, .kind = 0, .count = 60, .first = 300, .triangles = 20, .alpha_test = true};
    c.index = {.view = ref(0x50000), .format = 0x39, .type = 0};
    c.vs = ref(0x60000), c.ps = ref(0x31100);
    cbs(c, false);
    c.bindings.push_back({.stage = 1, .kind = 1, .slot = 24, .object = ref(0x42000)}); // the cutout's alpha texture
    for (SpotCaster* x : {&a, &b, &c}) {
        std::stable_sort(x->bindings.begin(), x->bindings.end(),
                         [](const Binding& l, const Binding& r) { return std::tie(l.stage, l.kind, l.slot) < std::tie(r.stage, r.kind, r.slot); });
        in->casters.push_back(*x);
    }
    in->external.push_back({.kind = ExternalKind::AtlasClear, .resource = in->dsv, .order = -1, .site = 0x024860c0});
    in->external.push_back({.kind = ExternalKind::DepthDecompress, .resource = in->dsv, .order = 1, .site = 0x0247c680});
    in->external.push_back({.kind = ExternalKind::LightingRead, .resource = ref(0x80000 + slot), .rect = in->atlas_rect, .order = 2, .site = 0x01c6ed40});
    in->effects = {.triangles = 160, .draws = 3, .stamp = 9};
    in->bytes_hash = InputHash(*in);
    return in;
}
std::vector<u8> Pattern(u8 seed) {
    std::vector<u8> b(0xa0);
    for (u32 i = 0; i < b.size(); ++i) {
        b[i] = static_cast<u8>(seed ^ (i * 13));
    }
    return b;
}
const BufferBytes* BlockOf(const SpotViewInput& in, ConstSource s) {
    for (const BufferBytes& b : in.constants) {
        if (b.source == s) {
            return &b;
        }
    }
    return nullptr;
}
u32 GenSame(u64) {
    return 1;
}
u32 GenBumpOne(u64 object) {
    return object == 0x40000 ? 2u : 1u; // the vertex data view was destroyed and a new object made at the same pointer
}

} // namespace

nlohmann::json SelfTest() {
    nlohmann::json out = nlohmann::json::object();
    u32 failed = 0;
    const auto check = [&](nlohmann::json& t, const char* name, bool ok) {
        t[name] = ok;
        failed += ok ? 0 : 1;
    };

    // ---- ring advance after publication: the producer laps the ring; the published input, and a delayed build from it, do not change
    {
        nlohmann::json t;
        MaterialStore store; // private
        const u64 light = 0x900000, fd_a = 0xa000, fd_b = 0xb000;
        std::vector<u8> live = Pattern(0x11); // stands for the ring entry's memory the fill writes
        store.Note(light, 0, 1, 0x910000, 501, live.data(), static_cast<u32>(live.size()));
        store.SceneDrawEnd(fd_a);
        u64 epoch_a = 0;
        check(t, "frame_epoch_found", store.FrameEpoch(fd_a, epoch_a));
        MatVersion va;
        check(t, "selected_a", store.Select(light, 0, epoch_a, va) == MaterialStore::Sel::Found && va.bytes == live);
        auto in = Fixture(1, 1, 0, va.bytes);
        const std::shared_ptr<const SpotViewInput> published = Seal(std::move(in));
        ViewPlan p1;
        const BuildResult r1 = BuildSpotPlan(*published, p1);
        const u64 h1 = PlanHash(p1);
        // the producer advances: three more fills (the ring of three laps back to entry 1), each in a later frame; the live bytes change each time
        const std::array<u8, 3> seeds{0x22, 0x33, 0x44};
        for (u32 k = 0; k < 3; ++k) {
            live = Pattern(seeds[k]);
            store.Note(light, 0, (2 + k) % 3, 0x910000 + ((2 + k) % 3) * 0x100, 502 + k, live.data(), static_cast<u32>(live.size()));
            store.SceneDrawEnd(k == 0 ? fd_b : fd_a + 0x10 * (k + 1));
        }
        // a delayed worker builds the same view now, on another thread
        u64 h2 = 0;
        BuildResult r2{};
        std::thread worker([&] {
            NoGuestReadScope guard(false);
            ViewPlan p2;
            r2 = BuildSpotPlan(*published, p2);
            h2 = PlanHash(p2);
            if (guard.Reads() != 0) {
                h2 = 0;
            }
        });
        worker.join();
        check(t, "build_ok", r1.ok && r2.ok && r1.draws == 3);
        check(t, "delayed_build_identical", h1 == h2 && h1 != 0);
        check(t, "input_unchanged", InputHash(*published) == published->bytes_hash);
        const BufferBytes* m = BlockOf(*published, ConstSource::Material);
        check(t, "published_bytes_are_frame_a", m != nullptr && m->bytes == Pattern(0x11) && m->bytes != live);
        MatVersion vb;
        u64 epoch_b = 0;
        check(t, "next_frame_selects_its_own_version",
              store.FrameEpoch(fd_b, epoch_b) && store.Select(light, 0, epoch_b, vb) == MaterialStore::Sel::Found && vb.bytes == Pattern(0x22));
        MatVersion again;
        check(t, "frame_a_still_selectable", store.Select(light, 0, epoch_a, again) == MaterialStore::Sel::Found && again.bytes == Pattern(0x11));
        // one more fill evicts frame A's version: a late publication for frame A is refused, never served a newer version
        live = Pattern(0x55);
        store.Note(light, 0, 2, 0x910200, 506, live.data(), static_cast<u32>(live.size()));
        check(t, "evicted_version_refused", store.Select(light, 0, epoch_a, again) == MaterialStore::Sel::Evicted);
        out["ring_advance"] = t;
    }
    // ---- stale generation: a reference whose pointer generation moved after publication blocks recording
    {
        nlohmann::json t;
        auto in = Fixture(1, 1, 0, Pattern(0x11));
        ViewPlan p;
        check(t, "build_ok", BuildSpotPlan(*in, p).ok);
        check(t, "fresh_refs_pass", StaleRefs(p, &GenSame) == 0);
        check(t, "moved_generation_caught", StaleRefs(p, &GenBumpOne) > 0);
        SlotLedger l;
        l.load_epoch = 1;
        check(t, "admit_current", AdmitWith(l, *in) == AdmitWhy::Ok);
        out["stale_generation"] = t;
    }
    // ---- slot reuse: frame N+1 publishes slot 0 again; its commit makes frame N's unit unrecordable; the two units' depth writes conflict (ordered by G)
    {
        nlohmann::json t;
        SlotLedger l;
        l.load_epoch = 1;
        auto n0 = Fixture(1, 1, 0, Pattern(0x11));
        auto n1 = Fixture(1, 2, 0, Pattern(0x22));
        auto other = Fixture(1, 1, 1, Pattern(0x11));
        check(t, "admit_n_before", AdmitWith(l, *n0) == AdmitWhy::Ok);
        CommitWith(l, *n1);
        check(t, "admit_n_after_n1_committed", AdmitWith(l, *n0) == AdmitWhy::SlotReused);
        check(t, "admit_n1", AdmitWith(l, *n1) == AdmitWhy::Ok);
        check(t, "other_slot_unaffected", AdmitWith(l, *other) == AdmitWhy::Ok);
        ViewPlan p0, p1, po;
        (void)BuildSpotPlan(*n0, p0), (void)BuildSpotPlan(*n1, p1), (void)BuildSpotPlan(*other, po);
        const auto depth = [](const ViewPlan& p) {
            for (const Access& a : p.accesses) {
                if ((a.stage & StageDepth) != 0 && a.write) {
                    return a;
                }
            }
            return Access{};
        };
        check(t, "same_slot_depth_conflict", Conflicts(depth(p0), depth(p1)));
        check(t, "other_slot_no_conflict", !Conflicts(depth(p0), depth(po)));
        check(t, "owned_blocks_distinct", [&] {
            for (const Access& a : p0.accesses) {
                for (const Access& b : p1.accesses) {
                    if ((a.stage & StageOwned) != 0 && a.resource_id == b.resource_id) {
                        return false;
                    }
                }
            }
            return true;
        }());
        out["slot_reuse"] = t;
    }
    // ---- load cancellation: everything from the old load is refused; the store forgets its versions and frame stamps
    {
        nlohmann::json t;
        MaterialStore store;
        SlotLedger l;
        l.load_epoch = 3;
        const std::vector<u8> b = Pattern(0x66);
        store.Note(0x990000, 0, 1, 0x991000, 9, b.data(), static_cast<u32>(b.size()));
        store.SceneDrawEnd(0xc000);
        auto in = Fixture(3, 1, 0, b);
        check(t, "admit_before", AdmitWith(l, *in) == AdmitWhy::Ok);
        store.Cancel();
        l.load_epoch.fetch_add(1);
        u64 e = 0;
        MatVersion v;
        check(t, "admit_after_cancel_refused", AdmitWith(l, *in) == AdmitWhy::StaleLoad);
        check(t, "frame_epoch_forgotten", !store.FrameEpoch(0xc000, e));
        check(t, "versions_forgotten", store.Select(0x990000, 0, ~0ull, v) == MaterialStore::Sel::Missing);
        out["load_cancel"] = t;
    }
    // ---- the read-site guard: the builder reads no guest memory; a planted read is counted; outside a scope nothing counts
    {
        nlohmann::json t;
        auto in = Fixture(1, 1, 0, Pattern(0x11));
        ViewPlan p;
        {
            NoGuestReadScope guard(false);
            (void)BuildSpotPlan(*in, p);
            (void)PlanHash(p);
            check(t, "builder_zero_reads", guard.Reads() == 0);
            NoteGuestRead(0x12340000, "selftest_planted");
            check(t, "planted_read_counted", guard.Reads() == 1);
        }
        const u64 before = t_guest_reads.reads;
        NoteGuestRead(0x12340000, "selftest_outside");
        check(t, "outside_scope_not_counted", t_guest_reads.reads == before);
        out["guard"] = t;
    }
    // ---- negative controls on the builder and the hash (the hash must see a wrong constant, a reorder, a missing caster, a wrong range)
    {
        nlohmann::json t;
        auto base = Fixture(1, 1, 0, Pattern(0x11));
        ViewPlan p;
        (void)BuildSpotPlan(*base, p);
        const u64 h = PlanHash(p);
        const auto hash_of = [](const SpotViewInput& in, bool& ok) {
            ViewPlan q;
            ok = BuildSpotPlan(in, q).ok;
            return PlanHash(q);
        };
        bool ok = false;
        // (r3p11) a changed block's shared copy made again from its new bytes (as a publication of those bytes would make it)
        const auto reshare = [](BufferBytes& b) {
            if (b.shared != nullptr) {
                b.shared = G::MakeConstBlock(b.bytes);
            }
        };
        auto wrong_const = std::make_unique<SpotViewInput>(*base);
        wrong_const->constants[2].bytes[5] ^= 1;
        reshare(wrong_const->constants[2]);
        check(t, "wrong_constant_changes_plan", hash_of(*wrong_const, ok) != h && ok);
        auto reordered = std::make_unique<SpotViewInput>(*base);
        std::swap(reordered->casters[0], reordered->casters[2]);
        check(t, "reorder_changes_plan", hash_of(*reordered, ok) != h && ok);
        auto missing = std::make_unique<SpotViewInput>(*base);
        missing->casters.pop_back();
        check(t, "missing_caster_changes_plan", hash_of(*missing, ok) != h && ok);
        auto range = std::make_unique<SpotViewInput>(*base);
        range->casters[1].args_offset += 0x18;
        check(t, "wrong_range_changes_plan", hash_of(*range, ok) != h && ok);
        // (r3p8, review M2) the wrong version: the bytes of ANOTHER stored version of the same light (from a private store), every identity field equal
        {
            MaterialStore store;
            const std::vector<u8> a = Pattern(0x11), b = Pattern(0x77);
            store.Note(0xa00000, 0, 1, 0xa10000, 7, a.data(), static_cast<u32>(a.size()));
            store.SceneDrawEnd(0xd000);
            store.Note(0xa00000, 0, 2, 0xa10100, 8, b.data(), static_cast<u32>(b.size()));
            u64 e = 0;
            std::vector<u8> other;
            const bool found = store.FrameEpoch(0xd000, e) && store.OtherBytes(0xa00000, 0, e, true, other);
            auto version = std::make_unique<SpotViewInput>(*base);
            if (found) {
                version->constants[2].bytes = other; // (source, object, id, ring index, version, epoch untouched: only the version's bytes differ)
                reshare(version->constants[2]);
            }
            check(t, "other_stored_version_found", found && other == b);
            check(t, "wrong_version_changes_plan", found && hash_of(*version, ok) != h && ok);
        }
        auto bad_block = std::make_unique<SpotViewInput>(*base);
        bad_block->casters[0].bindings.back().block = 99;
        check(t, "bad_block_refused", (static_cast<void>(hash_of(*bad_block, ok)), !ok));
        auto no_args = std::make_unique<SpotViewInput>(*base);
        no_args->casters[1].args = {};
        check(t, "indirect_without_args_refused", (static_cast<void>(hash_of(*no_args, ok)), !ok));
        out["negative"] = t;
    }
    out["failed"] = failed;
    out["ok"] = failed == 0;
    return out;
}

} // namespace Core::C8::View
