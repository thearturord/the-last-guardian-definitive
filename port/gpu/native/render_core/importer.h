// SPDX-License-Identifier: GPL-2.0-or-later
// importer: what every persistent importer needs. A producer hands over the facts of a frame; the store keeps its records and only what changed is edited.
//   Editor         create once, update after; the first refusal is kept and ends the frame
//   ResourceNames  one key for each buffer range and each image a producer names, for as long as the scene lives
#pragma once
#include <unordered_map>
#include "render_core/resources.h"
#include "render_core/scene.h"

namespace render {

template <class StoreT>
class Editor {
public:
    Editor(StoreT& store, Provenance from) : store_(store), from_(from) {}
    template <class R>
    Key Make(R record) { ///< (a record that names no producer is this one's)
        if (record.provenance == Provenance::Unknown) record.provenance = from_;
        auto k = store_.Create(std::move(record));
        if (ok(k)) return std::get<Key>(k);
        if (!bad_) bad_ = std::get<Refusal>(k);
        return Key{};
    }
    /// `k` is the record's place from its first Put on
    template <class R>
    void Put(Key& k, R record) {
        if (!k.valid()) { k = Make(std::move(record)); return; }
        if (record.provenance == Provenance::Unknown) record.provenance = from_;
        if (auto no = store_.Update(k, std::move(record)); no && !bad_) bad_ = *no;
    }
    template <class R>
    void Drop(Key k) {
        if (auto no = store_.template Remove<R>(k, from_); no && !bad_) bad_ = *no;
    }
    [[nodiscard]] const std::optional<Refusal>& Bad() const { return bad_; }
    [[nodiscard]] Provenance From() const { return from_; }

private:
    StoreT& store_;
    Provenance from_;
    std::optional<Refusal> bad_;
};

/// The producer's memory is one allocation, in which ranges may overlap (so that uses of overlapping ranges are seen as such); every image is one of its own.
/// Names are only added. A producer that sees `Count` grow large starts its scene again.
class ResourceNames {
public:
    static constexpr u64 Memory = 2, FirstImage = 3; ///< allocation numbers
    template <class StoreT>
    Key Buffer(Editor<StoreT>& edit, ResourceTable& table, u64 address, u64 bytes, bool& fresh) {
        fresh = false;
        if (address == 0 || bytes == 0) return {};
        const auto [it, added] = ranges_.try_emplace({address, bytes});
        if (added) fresh = true, it->second = Publish(edit, table, Memory, address, bytes, false);
        return it->second;
    }
    template <class StoreT>
    Key Image(Editor<StoreT>& edit, ResourceTable& table, u64 view, bool& fresh) {
        fresh = false;
        if (view == 0) return {};
        const auto [it, added] = images_.try_emplace(view);
        if (added) fresh = true, it->second = Publish(edit, table, next_image_++, 0, 1, true);
        return it->second;
    }
    /// An image of no producer's name (a target)
    template <class StoreT>
    Key Target(Editor<StoreT>& edit, ResourceTable& table) { return Publish(edit, table, next_image_++, 0, 1, true); }
    [[nodiscard]] std::size_t Buffers() const { return ranges_.size(); }
    [[nodiscard]] std::size_t Images() const { return images_.size(); }

private:
    template <class StoreT>
    static Key Publish(Editor<StoreT>& edit, ResourceTable& table, u64 allocation, u64 base, u64 bytes, bool image) {
        const Key k = edit.Make(ResourceRec{bytes, {}});
        table.Set({k, 1, 1, std::make_shared<const Backing>(Backing{allocation, base, bytes, 1}), Readiness::Ready, 0, image, edit.From()});
        return k;
    }
    struct Range { u64 address{}, bytes{}; bool operator==(const Range&) const = default; };
    struct Hash { std::size_t operator()(const Range& r) const { return static_cast<std::size_t>((r.address ^ r.bytes * 0x9e3779b97f4a7c15ull) * 0xff51afd7ed558ccdull >> 17); } };
    std::unordered_map<Range, Key, Hash> ranges_;
    std::unordered_map<u64, Key> images_;
    u64 next_image_{FirstImage};
};
} // namespace render
