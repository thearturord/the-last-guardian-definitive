// SPDX-License-Identifier: GPL-2.0-or-later
// importer: what every persistent importer needs. A producer hands over the facts of a frame; the store keeps its records and only what changed is edited.
//   Editor         create once, update after; the first refusal is kept and ends the frame
//   ResourceNames  one key for each buffer range and each image a producer names, for as long as the scene lives
#pragma once
#include <map>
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
/// Storage by whose it is, with what is known of it: the owner's number, where it lies, how large it is, and which contents stand in it. Two views of one texture are one resource, two ranges
/// of one buffer too; buffers of different owners that lie on each other share the allocation and meet there. (ResourceNames above takes a view for a resource and calls everything version 1:
/// enough where nothing but the pass itself writes what it names)
class Imports {
public:
    struct Fact {
        u64 owner{};          ///< the engine's number of the texture or buffer, which it gives only once
        bool image{};
        u64 address{}, bytes{}; ///< a buffer's, all of it, in the one memory all buffers share
        u32 width{}, height{}, format{}, mips{}, layers{};
        bool operator==(const Fact&) const = default;
    };
    struct Content {
        u64 token{};    ///< the same: the same contents. Live the stamp of its last write, in a replay the name of the recorded bytes. 0: nobody can say, and no plan may build on it
        bool pending{}; ///< its contents are still to come,
        u32 writer{};   ///< from this pass of the frame (number + 1; 0: from outside)
    };
    /// This frame's state of it, put into the table. An owner without a number has none
    Key Put(ResourceTable& table, const Fact& f, const Content& c) {
        if (f.owner == 0 || (!f.image && (f.address == 0 || f.bytes == 0))) return {};
        Known& k = known_[{f.owner, f.image}];
        if (!k.key.valid()) k.key = {1, static_cast<u32>(known_.size()), 1, Kind::Resource};
        if (k.lease == nullptr || !(k.fact == f)) { // (other storage: what stood in the old one does not stand in it)
            ++k.storage, k.token = 0, k.fact = f;
            k.lease = std::make_shared<const Backing>(Backing{f.image ? ImageBit | f.owner : ResourceNames::Memory, f.image ? 0 : f.address, f.image ? 1 : f.bytes, k.storage});
        }
        if (c.token != 0 && c.token != k.token) ++k.content, k.token = c.token;
        table.Set({.resource = k.key, .content = c.token != 0 ? k.content : 0, .storage = k.storage, .lease = k.lease, .ready = c.pending ? Readiness::Pending : Readiness::Ready, .writer = c.writer, .image = f.image,
                   .provenance = c.token != 0 ? Provenance::EngineImport : Provenance::Unknown, .owner = Owner::Borrowed, .width = f.width, .height = f.height, .format = f.format, .mips = f.mips, .layers = f.layers});
        return k.key;
    }
    /// A block of our own that is filled anew for every frame, in storage nobody else has (`which`: one number for each such block)
    Key Own(ResourceTable& table, u32 which, u64 bytes) {
        Known& k = known_[{OwnBit | which, false}];
        if (!k.key.valid()) k.key = {1, static_cast<u32>(known_.size()), 1, Kind::Resource};
        ++k.storage, ++k.content;
        table.Set({.resource = k.key, .content = k.content, .storage = k.storage, .lease = std::make_shared<const Backing>(Backing{OwnBit | u64{which} << 32 | (k.storage & 0xffffffffu), 0, bytes, k.storage}), .provenance = Provenance::PassOutput, .owner = Owner::Scratch});
        return k.key;
    }
    [[nodiscard]] std::size_t Size() const { return known_.size(); }

private:
    static constexpr u64 OwnBit = 1ull << 62;
    static constexpr u64 ImageBit = 1ull << 63; ///< each texture's image is an allocation of its own
    struct Known { Key key; Fact fact; std::shared_ptr<const Backing> lease; u64 storage{}, content{}, token{}; };
    std::map<std::pair<u64, bool>, Known> known_;
};
} // namespace render
