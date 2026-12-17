// SPDX-License-Identifier: GPL-2.0-or-later
#include "render_core/flights.h"
#include <algorithm>

namespace render {
Flights::Id Flights::Hold(std::span<const PassDecl> passes, const ResourceTable& frame) {
    Flight f{.stamp = frame.Stamp()};
    const auto hold = [&](const ResourceState& r, bool reads, bool writes) {
        if (r.lease == nullptr) return; // (no plan is made with it)
        const auto it = std::find_if(f.held.begin(), f.held.end(), [&](const Held& h) { return h.resource == r.resource; });
        if (it != f.held.end()) it->reads |= reads, it->writes |= writes;
        else f.held.push_back({r.resource, r.content, r.lease, reads, writes, r.owner});
    };
    for (const PassDecl& p : passes) {
        if (p.unknown) { for (const ResourceState& r : frame.All()) hold(r, true, true); continue; }
        for (const PassUse& u : p.uses) if (const ResourceState* r = frame.Find(u.resource)) hold(*r, !u.write || u.keeps, u.write);
    }
    const std::scoped_lock l{m_};
    f.id = next_++, last_frame_ = std::max(last_frame_, f.stamp.frame);
    flights_.push_back(std::move(f));
    return flights_.back().id;
}
std::optional<Refusal> Flights::Current(Id id, const ResourceTable& now) const {
    const std::scoped_lock l{m_};
    const auto f = std::find_if(flights_.begin(), flights_.end(), [&](const Flight& x) { return x.id == id; });
    if (f == flights_.end() || f->closed) return Refusal{Code::Cancelled, {}, "a frame that is closed"};
    if (f->stamp.load != now.Stamp().load) return Refusal{Code::WrongEpoch, {}, "the level it was planned in is gone"};
    if (f->written.valid()) return Refusal{Code::Stale, f->written, "its storage was written since the plan"};
    for (const Held& h : f->held) {
        const ResourceState* r = now.Find(h.resource);
        const bool same = r != nullptr && r->storage == h.lease->storage && r->lease != nullptr && r->lease->allocation == h.lease->allocation;
        if (h.writes && !same) return Refusal{Code::Stale, h.resource, "it would write storage nobody reads any more"};
        if (same && r->content != h.content) return Refusal{Code::Stale, h.resource, "its contents changed in place since the plan"};
    }
    return std::nullopt;
}
void Flights::Submitted(Id id, Lane lane, u64 value) {
    const std::scoped_lock l{m_};
    for (Flight& f : flights_) if (f.id == id) { u64& u = f.until[static_cast<std::size_t>(lane)]; u = std::max(u, value); }
}
void Flights::Close(Id id) {
    std::vector<Flight> gone; // (let go of outside the lock: the last holder of our own storage hands it back)
    const std::scoped_lock l{m_};
    for (Flight& f : flights_) if (f.id == id) f.closed = true;
    Sweep(gone);
}
void Flights::Reached(Lane lane, u64 value) {
    std::vector<Flight> gone;
    const std::scoped_lock l{m_};
    u64& r = reached_[static_cast<std::size_t>(lane)];
    r = std::max(r, value);
    Sweep(gone);
}
void Flights::Sweep(std::vector<Flight>& gone) {
    const auto done = [&](const Flight& f) { return f.closed && f.until[0] <= reached_[0] && f.until[1] <= reached_[1]; };
    for (Flight& f : flights_) if (done(f)) for (std::size_t i = 0; i < 2; ++i) newest_[i] = std::max(newest_[i], f.until[i]);
    const auto at = std::stable_partition(flights_.begin(), flights_.end(), [&](const Flight& f) { return !done(f); });
    gone.insert(gone.end(), std::make_move_iterator(at), std::make_move_iterator(flights_.end()));
    flights_.erase(at, flights_.end());
}
Flights::Use Flights::Users(u64 allocation, u64 begin, u64 end) const {
    const std::scoped_lock l{m_};
    Use u;
    for (const Flight& f : flights_) for (const Held& h : f.held) {
        if (h.lease->allocation != allocation || h.lease->base >= end || begin >= h.lease->base + h.lease->bytes) continue;
        u.any = true, u.writes |= h.writes, u.open |= !f.closed;
        for (std::size_t i = 0; i < 2; ++i) u.until[i] = std::max(u.until[i], f.until[i]);
    }
    return u;
}
bool Flights::Write(u64 allocation, u64 begin, u64 end) {
    const std::scoped_lock l{m_};
    const auto on = [&](const Held& h) { return h.lease->allocation == allocation && h.lease->base < end && begin < h.lease->base + h.lease->bytes; };
    for (const Flight& f : flights_) if ((f.until[0] > reached_[0] || f.until[1] > reached_[1]) && std::any_of(f.held.begin(), f.held.end(), on)) return false;
    for (Flight& f : flights_) if (!f.closed) if (const auto h = std::find_if(f.held.begin(), f.held.end(), on); h != f.held.end()) f.written = h->resource;
    return true;
}
u64 Flights::Until(Lane lane, u64 frame) const {
    const std::scoped_lock l{m_};
    const std::size_t i = static_cast<std::size_t>(lane);
    u64 v = newest_[i];
    for (const Flight& f : flights_) if (f.stamp.frame <= frame) v = std::max(v, f.until[i]);
    return v;
}
u64 Flights::Finished(Lane lane) const {
    const std::scoped_lock l{m_};
    const std::size_t i = static_cast<std::size_t>(lane);
    u64 frame = last_frame_;
    for (const Flight& f : flights_) if (!f.closed || f.until[i] > reached_[i]) frame = std::min(frame, f.stamp.frame - 1);
    return frame;
}
WorkMask UsageOf(std::span<const PassDecl> passes, const Key& resource) {
    WorkMask m = 0;
    for (const PassDecl& p : passes) {
        if (p.unknown) return AllWork;
        for (const PassUse& u : p.uses) if (u.resource == resource) m |= Work(u.stage, u.write) | (u.write && u.keeps ? Work(u.stage, false) : 0);
    }
    return m;
}
struct Stores::State {
    std::mutex m;
    Backend to;
    struct Idle { u64 allocation{}; Shape shape; u32 since{}; };
    std::vector<Idle> idle;
    Count n;
    u64 storage{};
    bool over{};
    void Back(u64 allocation, const Shape& shape, Owner owner) {
        const std::scoped_lock l{m};
        --n.out;
        if (owner == Owner::Scratch && !over) { idle.push_back({allocation, shape}); return; }
        ++n.destroyed, to.destroy(allocation);
    }
};
Stores::Stores(Backend b) : s_(std::make_shared<State>()) { s_->to = std::move(b); }
Stores::~Stores() {
    const std::scoped_lock l{s_->m};
    for (const auto& i : s_->idle) ++s_->n.destroyed, s_->to.destroy(i.allocation);
    s_->idle.clear(), s_->over = true;
}
std::shared_ptr<const Backing> Stores::Take(const Shape& shape, Owner owner) {
    if (owner == Owner::Borrowed) return nullptr;
    const std::scoped_lock l{s_->m};
    State& s = *s_;
    u64 allocation = 0;
    const auto it = owner == Owner::Scratch ? std::find_if(s.idle.begin(), s.idle.end(), [&](const State::Idle& i) { return i.shape == shape; }) : s.idle.end();
    if (it != s.idle.end()) allocation = it->allocation, s.idle.erase(it), ++s.n.reused;
    else if (allocation = s.to.make(shape); allocation == 0) return nullptr;
    else ++s.n.made;
    ++s.n.out;
    return {new Backing{allocation, 0, shape.image ? 1 : shape.bytes, ++s.storage}, [state = s_, shape, owner](const Backing* b) { state->Back(b->allocation, shape, owner); delete b; }};
}
void Stores::Tick(u32 idle) {
    const std::scoped_lock l{s_->m};
    std::erase_if(s_->idle, [&](State::Idle& i) {
        if (++i.since <= idle) return false;
        ++s_->n.destroyed, s_->to.destroy(i.allocation);
        return true;
    });
}
Stores::Count Stores::Counts() const {
    const std::scoped_lock l{s_->m};
    Count n = s_->n;
    n.idle = s_->idle.size();
    return n;
}
} // namespace render
