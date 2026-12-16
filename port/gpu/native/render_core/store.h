// SPDX-License-Identifier: GPL-2.0-or-later
// store: persistent tables of records, one per record type. Typed create / update / remove; Seal() publishes an immutable Frame that later edits never touch
// (copy-on-write pages shared with older frames, so an unchanged page costs nothing). A record type needs `RecordKind` and `provenance`.
#pragma once
#include <memory>
#include <optional>
#include <tuple>
#include <vector>
#include "render_core/core.h"

namespace render {

/// Where a fact came from. Unknown provenance takes the refusing path. Only an authoritative producer may retire a record.
enum class Provenance : u8 { Unknown, Fixture, Asset, EngineImport, PassOutput };

/// A dense table of one record type in pages of 64 slots. A page shared with a sealed snapshot is copied before its first write.
template <typename R>
struct Table {
    static constexpr u32 PageSize = 64;
    struct Slot {
        u32 generation{};
        u64 version{}; ///< content version of the record (bumped by every update)
        std::optional<R> value;
    };
    using Page = std::array<Slot, PageSize>;
    std::vector<std::shared_ptr<Page>> pages;
    std::vector<u32> free_list;
    u32 count{};

    Slot* At(u32 index) {
        if (index >= count) return nullptr;
        auto& p = pages[index / PageSize];
        if (p.use_count() > 1) p = std::make_shared<Page>(*p); // (copy on write: the sealed page stays as it was)
        return &(*p)[index % PageSize];
    }
    const Slot* Peek(u32 index) const {
        return index < count ? &(*pages[index / PageSize])[index % PageSize] : nullptr;
    }
    u32 Allocate() {
        if (!free_list.empty()) {
            const u32 i = free_list.back();
            free_list.pop_back();
            return i;
        }
        if (count % PageSize == 0) pages.push_back(std::make_shared<Page>());
        return count++;
    }
};

/// Sealed, immutable view of one table
template <typename R>
struct Frozen {
    std::vector<std::shared_ptr<const typename Table<R>::Page>> pages;
    u32 count{};
    const typename Table<R>::Slot* Slot(u32 index) const {
        return index < count ? &(*pages[index / Table<R>::PageSize])[index % Table<R>::PageSize] : nullptr;
    }
};

template <typename... Records>
struct FrameData {
    FrameStamp stamp{};
    std::tuple<Frozen<Records>...> tables;
    std::vector<Key> changed, removed; ///< since the previous seal (dirty set)
};

/// An immutable frame of the store. Copyable (shares the data); safe to read from any thread; never sees later edits.
template <typename... Records>
class Frame {
public:
    using Data = FrameData<Records...>;
    Frame() = default;
    explicit Frame(std::shared_ptr<const Data> d) : d_(std::move(d)) {}
    [[nodiscard]] const FrameStamp& Stamp() const { return d_->stamp; }
    [[nodiscard]] const std::vector<Key>& Changed() const { return d_->changed; }
    [[nodiscard]] const std::vector<Key>& Removed() const { return d_->removed; }
    template <typename R>
    const R* Get(Key k) const {
        if (k.kind != R::RecordKind || k.epoch != d_->stamp.load) return nullptr;
        const auto* s = Of<R>().Slot(k.index);
        return s != nullptr && s->value && s->generation == k.generation ? &*s->value : nullptr;
    }
    template <typename R>
    u64 VersionOf(Key k) const {
        const R* r = Get<R>(k);
        return r != nullptr ? Of<R>().Slot(k.index)->version : 0;
    }
    /// Dense iteration in index order (the store's order: deterministic, independent of any engine list)
    template <typename R, typename Fn>
    void ForEach(Fn&& fn) const {
        const auto& f = Of<R>();
        for (u32 i = 0; i < f.count; ++i) {
            const auto* s = f.Slot(i);
            if (s->value) fn(Key{d_->stamp.load, i, s->generation, R::RecordKind}, *s->value);
        }
    }
    [[nodiscard]] bool Valid() const { return d_ != nullptr; }

private:
    template <typename R>
    const Frozen<R>& Of() const { return std::get<Frozen<R>>(d_->tables); }
    std::shared_ptr<const Data> d_;
};

/// The mutable side, owned by one thread (the producer adapter). Edits go to the working pages; Seal() freezes them.
template <typename... Records>
class Store {
public:
    using Sealed = Frame<Records...>;
    explicit Store(u64 epoch) : epoch_(epoch) {}
    template <typename R>
    Result<Key> Create(R r) {
        if (r.provenance == Provenance::Unknown) return Refusal{Code::InvalidRecord, {}, "unknown provenance"};
        auto& t = Of<R>();
        const u32 i = t.Allocate();
        auto* s = t.At(i);
        ++s->generation;
        s->version = 1;
        s->value = std::move(r);
        const Key k{epoch_, i, s->generation, R::RecordKind};
        changed_.push_back(k);
        return k;
    }
    template <typename R>
    std::optional<Refusal> Update(Key k, R r) {
        if (auto bad = Check<R>(k)) return bad;
        if (r.provenance == Provenance::Unknown) return Refusal{Code::InvalidRecord, k, "unknown provenance"};
        auto* s = Of<R>().At(k.index);
        ++s->version;
        s->value = std::move(r);
        changed_.push_back(k);
        return std::nullopt;
    }
    /// Retirement needs proof from an authoritative producer: a record is never inferred dead from not being seen
    template <typename R>
    std::optional<Refusal> Remove(Key k, Provenance proof) {
        if (auto bad = Check<R>(k)) return bad;
        if (proof == Provenance::Unknown || proof == Provenance::PassOutput) return Refusal{Code::NoRetireProof, k, "retirement needs its producer"};
        auto& t = Of<R>();
        t.At(k.index)->value.reset();
        t.free_list.push_back(k.index);
        removed_.push_back(k);
        return std::nullopt;
    }
    template <typename R>
    const R* Peek(Key k) const {
        if (k.kind != R::RecordKind || k.epoch != epoch_) return nullptr;
        const auto* s = std::get<Table<R>>(tables_).Peek(k.index);
        return s != nullptr && s->value && s->generation == k.generation ? &*s->value : nullptr;
    }
    /// A world change (level load): every handle of the old epoch dies; sealed frames keep their data
    void ResetWorld(u64 epoch) {
        epoch_ = epoch, last_frame_ = 0;
        tables_ = {};
        changed_.clear(), removed_.clear();
    }
    Result<Sealed> Seal(FrameStamp stamp) {
        if (!stamp.valid() || stamp.load != epoch_) return Refusal{Code::WrongEpoch, {}, "seal stamp is not this world's"};
        if (stamp.frame <= last_frame_) return Refusal{Code::StaleSeal, {}, "frames are sealed in increasing order"};
        auto d = std::make_shared<FrameData<Records...>>();
        d->stamp = stamp;
        ((std::get<Frozen<Records>>(d->tables) = Freeze(Of<Records>())), ...);
        d->changed = std::move(changed_), d->removed = std::move(removed_);
        changed_.clear(), removed_.clear();
        last_frame_ = stamp.frame;
        return Sealed{std::move(d)};
    }
    [[nodiscard]] u64 Epoch() const { return epoch_; }

private:
    template <typename R>
    std::optional<Refusal> Check(Key k) const {
        if (k.kind != R::RecordKind) return Refusal{Code::WrongKind, k, {}};
        if (k.epoch != epoch_) return Refusal{Code::WrongEpoch, k, {}};
        if (Peek<R>(k) == nullptr) return Refusal{Code::DeadHandle, k, {}};
        return std::nullopt;
    }
    template <typename R>
    Table<R>& Of() { return std::get<Table<R>>(tables_); }
    template <typename R>
    static Frozen<R> Freeze(const Table<R>& t) {
        Frozen<R> f;
        f.count = t.count;
        f.pages.assign(t.pages.begin(), t.pages.end());
        return f;
    }
    u64 epoch_;
    u64 last_frame_{};
    std::tuple<Table<Records>...> tables_;
    std::vector<Key> changed_, removed_;
};
} // namespace render
