// SPDX-License-Identifier: GPL-2.0-or-later
#include "render_core/graph.h"
#include <algorithm>
#include <set>

namespace render {
const char* StageName(Stage s) {
    static constexpr const char* n[] = {"index", "vertex", "depth", "indirect", "pixel", "color", "compute", "copy"};
    return static_cast<std::size_t>(s) < std::size(n) ? n[static_cast<std::size_t>(s)] : "?";
}
namespace {
bool Overlap(u64 a, u64 an, u64 b, u64 bn) {
    return a < b + bn && b < a + an;
}
} // namespace

UseCollector::UseCollector(const ResourceTable& table, u32 node, std::span<const Node> others, std::size_t expect) : table_(table), node_(node), others_(others) {
    uses_.reserve(expect);
}
std::optional<Refusal> UseCollector::Note(const Key& k, Stage stage, u64 offset, u64 bytes, bool image, bool write) {
    if (!k.valid() || k.kind != Kind::Resource) return Refusal{Code::MissingProducer, k, "unnamed resource"};
    if (k.epoch != table_.Stamp().load) return Refusal{Code::WrongEpoch, k, {}};
    const ResourceState* r = table_.Find(k);
    if (r == nullptr || r->provenance == Provenance::Unknown || r->content == 0) return Refusal{Code::MissingProducer, k, "no producer published this resource"};
    if (r->image != image) return Refusal{Code::InvalidRecord, k, "image / buffer mismatch"};
    if (r->lease == nullptr || r->lease->storage != r->storage) return Refusal{Code::StorageRenamedWithoutLease, k, "its storage was replaced and the lease is of the old one"};
    if (r->ready == Readiness::Pending) {
        if (r->writer == 0) return Refusal{Code::PendingWriter, k, "being written outside the graph"};
        if (r->writer == node_) return Refusal{Code::Cycle, k, "the pass would wait for itself"};
        if (std::none_of(others_.begin(), others_.end(), [&](const Node& n) { return n.id == r->writer; })) return Refusal{Code::MissingWriter, k, "its writer is not in the graph"};
        if (std::find(waits_.begin(), waits_.end(), r->writer) == waits_.end()) waits_.push_back(r->writer);
    }
    if (image) offset = 0, bytes = r->lease->bytes;
    if (bytes == 0 || offset > r->lease->bytes || bytes > r->lease->bytes - offset) return Refusal{Code::RangeOutOfLease, k, "range outside the leased storage"};
    uses_.push_back({k, r->content, r->storage, offset, bytes, stage, write, r->lease});
    return std::nullopt;
}
std::optional<Refusal> UseCollector::Buffer(const Key& k, Stage stage, u64 offset, u64 bytes, bool write) {
    return Note(k, stage, offset, bytes, false, write);
}
std::optional<Refusal> UseCollector::WholeBuffer(const Key& k, Stage stage, bool write) {
    auto& seen = whole_[k.index % whole_.size()];
    if (!write && k.valid() && seen == std::pair{k, stage}) return std::nullopt;
    const ResourceState* r = table_.Find(k);
    if (auto bad = Note(k, stage, 0, r != nullptr && r->lease != nullptr ? r->lease->bytes : 0, false, write)) return bad;
    if (!write) seen = {k, stage};
    return std::nullopt;
}
std::optional<Refusal> UseCollector::Image(const Key& k, Stage stage, bool write) {
    auto& seen = whole_[k.index % whole_.size()];
    if (!write && k.valid() && seen == std::pair{k, stage}) return std::nullopt;
    if (auto bad = Note(k, stage, 0, 0, true, write)) return bad;
    if (!write) seen = {k, stage};
    return std::nullopt;
}
Result<Dependencies> UseCollector::Finish() {
    // nothing else may share the storage the pass writes: not a sibling it never names, and not a range it reads
    for (const Use& target : uses_) {
        if (!target.write) continue;
        const u64 base = target.hold->base + target.offset;
        for (const ResourceState& r : table_.All()) {
            if (r.resource == target.resource || r.lease == nullptr || r.lease->allocation != target.hold->allocation) continue;
            if (Overlap(r.lease->base, r.lease->bytes, base, target.bytes)) return Refusal{r.image ? Code::ImageOverlap : Code::AliasConflict, r.resource, "shares the storage this pass writes"};
        }
        for (const Use& u : uses_) {
            if (&u != &target && u.resource == target.resource && Overlap(u.offset, u.bytes, target.offset, target.bytes)) return Refusal{Code::AliasConflict, u.resource, "used twice in the pass that writes it"};
        }
    }
    // cycles and missing nodes anywhere behind the waits (a loop among the others would block this pass for ever too)
    enum class Mark : u8 { Open, Done };
    std::map<u32, Mark> marks;
    std::optional<Refusal> bad_graph;
    const auto visit = [&](const auto& self, u32 id) -> void {
        if (bad_graph) return;
        const auto mark = marks.find(id);
        if (id == node_ || (mark != marks.end() && mark->second == Mark::Open)) {
            bad_graph = Refusal{Code::Cycle, {}, id == node_ ? "a producer waits for this pass" : "a loop among the producers"};
            return;
        }
        if (mark != marks.end()) return;
        const auto node = std::find_if(others_.begin(), others_.end(), [&](const Node& n) { return n.id == id; });
        if (node == others_.end()) {
            bad_graph = Refusal{Code::MissingWriter, {}, "a producer waits for a pass that is not in the graph"};
            return;
        }
        marks[id] = Mark::Open;
        for (const u32 next : node->after) self(self, next);
        marks[id] = Mark::Done;
    };
    std::sort(waits_.begin(), waits_.end());
    for (const u32 id : waits_) visit(visit, id);
    if (bad_graph) return *bad_graph;
    // merge: the same resource and stage, ranges that touch
    std::sort(uses_.begin(), uses_.end(), [](const Use& a, const Use& b) {
        if (!(a.resource == b.resource)) return a.resource < b.resource;
        if (a.stage != b.stage) return a.stage < b.stage;
        return a.offset < b.offset;
    });
    Dependencies out;
    out.uses.reserve(uses_.size());
    for (Use& u : uses_) {
        if (!out.uses.empty() && out.uses.back().resource == u.resource && out.uses.back().stage == u.stage && out.uses.back().write == u.write && u.offset <= out.uses.back().offset + out.uses.back().bytes) {
            out.uses.back().bytes = std::max(out.uses.back().bytes, u.offset + u.bytes - out.uses.back().offset);
        } else {
            out.uses.push_back(std::move(u));
        }
    }
    uses_.clear();
    out.waits = std::move(waits_);
    return out;
}

u32 FrameGraph::Add(Declared pass) {
    passes_.push_back(std::move(pass));
    return static_cast<u32>(passes_.size());
}
Result<FrameGraph::Planned> FrameGraph::Plan(const ResourceTable& frame) const {
    Planned out;
    std::map<Key, u32> writer;
    std::map<Key, std::vector<u32>> readers; ///< since that write
    for (u32 id = 1; id <= passes_.size(); ++id) {
        const Declared& p = passes_[id - 1];
        std::set<u32> after;
        for (const Key& k : p.reads) {
            if (const auto w = writer.find(k); w != writer.end()) {
                after.insert(w->second);
            } else if (const ResourceState* r = frame.Find(k); r == nullptr || r->content == 0 || r->provenance == Provenance::Unknown) {
                return Refusal{Code::MissingProducer, k, "pass " + p.name + " reads what nobody has written"};
            }
            readers[k].push_back(id);
        }
        for (const Key& k : p.writes) {
            if (frame.Find(k) == nullptr) return Refusal{Code::NoTarget, k, "pass " + p.name + " writes a resource the frame does not know"};
            if (const auto w = writer.find(k); w != writer.end()) after.insert(w->second);
            for (const u32 reader : readers[k]) if (reader != id) after.insert(reader);
            writer[k] = id, readers[k].clear();
        }
        after.erase(id);
        u32 level = 0;
        for (const u32 a : after) level = std::max(level, out.level[a - 1] + 1);
        out.nodes.push_back({id, {after.begin(), after.end()}}), out.level.push_back(level);
    }
    return out;
}
ResourceTable FrameGraph::Seen(const ResourceTable& frame, u32 node) const {
    ResourceTable t = frame;
    for (u32 id = 1; id < node && id <= passes_.size(); ++id) {
        for (const Key& k : passes_[id - 1].writes) {
            const ResourceState* r = t.Find(k);
            if (r == nullptr) continue;
            ResourceState s = *r;
            ++s.content, s.ready = Readiness::Pending, s.writer = id, s.provenance = Provenance::PassOutput;
            t.Set(std::move(s));
        }
    }
    return t;
}
std::optional<Refusal> FrameGraph::Covers(u32 node, const Dependencies& used) const {
    if (node == 0 || node > passes_.size()) return Refusal{Code::InvalidRecord, {}, "no such pass"};
    const Declared& p = passes_[node - 1];
    for (const Use& u : used.uses) {
        const auto has = [&](const std::vector<Key>& list) { return std::find(list.begin(), list.end(), u.resource) != list.end(); };
        if (u.write ? !has(p.writes) : !has(p.reads) && !has(p.writes)) return Refusal{Code::Undeclared, u.resource, "pass " + p.name + (u.write ? " writes it without saying so" : " reads it without saying so")};
    }
    return std::nullopt;
}
} // namespace render
