// SPDX-License-Identifier: GPL-2.0-or-later
#include "render_core/flights.h"
#include <algorithm>

namespace render {
Flights::Id Flights::Hold(std::span<const PassDecl> passes, const ResourceTable& frame, u64 mark) {
    Flight f{.stamp = frame.Stamp()};
    const auto hold = [&](const ResourceState& r, bool reads, bool writes) {
        if (f.invalid) return;
        if (!r.lease || r.lease->storage != r.storage) {
            f.invalid = Refusal{Code::StorageRenamedWithoutLease, r.resource, "cannot retain this storage version"};
            return;
        }
        if (!r.lease->bytes || r.lease->base > ~u64{} - r.lease->bytes) {
            f.invalid = Refusal{Code::RangeOutOfLease, r.resource, "empty or wrapping storage range"};
            return;
        }
        const auto it = std::find_if(f.held.begin(), f.held.end(), [&](const Held& h) { return h.resource == r.resource; });
        if (it != f.held.end()) it->reads |= reads, it->writes |= writes;
        else f.held.push_back({r.resource, r.content, r.lease, reads, writes, r.owner,
                               r.image, r.width, r.height, r.format, r.mips, r.layers});
    };
    for (const PassDecl& p : passes) {
        if (p.unknown) { for (const ResourceState& r : frame.All()) hold(r, true, true); continue; }
        for (const PassUse& u : p.uses) {
            const ResourceState* r = frame.Find(u.resource);
            if (!r) {
                f.invalid = Refusal{Code::NoTarget, u.resource, "declared resource missing at reservation"};
                break;
            }
            hold(*r, !u.write || u.keeps, u.write);
        }
        if (f.invalid) break;
    }
    const std::scoped_lock l{m_};
    // written while its facts were read, or after that: they may show the old version, the new one, or some of both
    const auto touched = [&](const Range& c) { for (const Held& h : f.held) if (Meets(h, c)) f.written = h.resource; };
    for (const Range& c : claims_) touched(c);
    for (auto c = over_.rbegin(); c != over_.rend() && c->at > mark; ++c) touched(*c);
    if (mark < forgotten_ && !f.held.empty()) f.written = f.held[0].resource;
    f.id = next_++, last_frame_ = std::max(last_frame_, f.stamp.frame);
    flights_.push_back(std::move(f));
    return flights_.back().id;
}
std::optional<Refusal> Flights::Look(const Flight& f, const ResourceTable& now) const {
    if (f.closed || f.going) return Refusal{Code::Cancelled, {}, "a frame that went out or was given up"};
    if (f.invalid) return f.invalid;
    if (f.stamp.load != now.Stamp().load) return Refusal{Code::WrongEpoch, {}, "the level it was planned in is gone"};
    if (f.written.valid()) return Refusal{Code::Stale, f.written, "its storage was written since the plan"};
    for (const Held& h : f.held) {
        const ResourceState* r = now.Find(h.resource);
        const bool same = r != nullptr && r->storage == h.lease->storage && r->lease != nullptr && r->lease->allocation == h.lease->allocation;
        if (h.writes && !same) return Refusal{Code::Stale, h.resource, "it would write storage nobody reads any more"};
        // A genuine rename can retain the sealed read version. Reusing the
        // same generation for a different suballocation is ambiguous.
        if (same && (r->lease->storage != r->storage || r->lease->base != h.lease->base ||
                     r->lease->bytes != h.lease->bytes || r->owner != h.owner || r->image != h.image ||
                     r->width != h.width || r->height != h.height || r->format != h.format ||
                     r->mips != h.mips || r->layers != h.layers))
            return Refusal{Code::Stale, h.resource, "storage range or description changed without a rename"};
        if (same && r->content != h.content) return Refusal{Code::Stale, h.resource, "its contents changed in place since the plan"};
    }
    return std::nullopt;
}
std::optional<Refusal> Flights::Stale(Id id, const ResourceTable& now) const {
    const std::scoped_lock l{m_};
    for (const Flight& f : flights_) if (f.id == id) return Look(f, now);
    return Refusal{Code::Cancelled, {}, "a frame that is gone"};
}
Result<Flights::Going> Flights::Reserve(Id id, const ResourceTable& now) {
    const std::scoped_lock l{m_};
    for (Flight& f : flights_) if (f.id == id) {
        if (auto no = Look(f, now)) return std::move(*no);
        f.going = true;
        return Going{this, id};
    }
    return Refusal{Code::Cancelled, {}, "a frame that is gone"};
}
void Flights::Sent(Id id, Lane lane, u64 value) {
    const std::scoped_lock l{m_};
    for (Flight& f : flights_) if (f.id == id) { u64& u = f.until[static_cast<std::size_t>(lane)]; u = std::max(u, value); }
}
void Flights::Close(Id id) {
    std::vector<Flight> gone; // (let go of outside the lock: the last holder of our own storage hands it back)
    const std::scoped_lock l{m_};
    for (Flight& f : flights_) if (f.id == id) f.closed = true;
    Sweep(gone);
}
void Flights::Cancel(Id id) {
    std::vector<Flight> gone;
    const std::scoped_lock l{m_};
    for (Flight& f : flights_) if (f.id == id && !f.going) f.closed = true; // (one that goes out is not taken back by somebody who only knows its number)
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
std::optional<Flights::Claimed> Flights::Claim(u64 allocation, u64 begin, u64 end, For what) {
    if (begin >= end) return std::nullopt;
    const std::scoped_lock l{m_};
    for (const auto& active : claims_)
        if (active.allocation == allocation && active.begin < end && begin < active.end) return std::nullopt;
    const Range r{allocation, begin, end, 0};
    const auto on = [&](const Held& h) { return Meets(h, r); };
    const auto uses = [&](const Flight& f) { return what == For::Giving || f.going; }; // (one that is there and closed has work on a queue: `going` still says so)
    for (const Flight& f : flights_) if (uses(f) && std::any_of(f.held.begin(), f.held.end(), on)) return std::nullopt;
    for (Flight& f : flights_) if (const auto h = std::find_if(f.held.begin(), f.held.end(), on); h != f.held.end()) f.written = h->resource;
    claims_.push_back({allocation, begin, end, ++clock_});
    return Claimed{this, clock_};
}
void Flights::End(u64 claim) {
    const std::scoped_lock l{m_};
    const auto at = std::find_if(claims_.begin(), claims_.end(), [&](const Range& c) { return c.at == claim; });
    if (at == claims_.end()) return;
    over_.push_back(*at), over_.back().at = ++clock_;
    claims_.erase(at);
    if (over_.size() > Remembered) forgotten_ = over_.front().at, over_.pop_front();
}
Flights::Use Flights::Users(u64 allocation, u64 begin, u64 end) const {
    const std::scoped_lock l{m_};
    Use u;
    for (const Flight& f : flights_) for (const Held& h : f.held) {
        if (!Meets(h, {allocation, begin, end, 0})) continue;
        u.any = true, u.writes |= h.writes, u.open |= !f.closed;
        for (std::size_t i = 0; i < 2; ++i) u.until[i] = std::max(u.until[i], f.until[i]);
    }
    return u;
}
std::optional<u64> Flights::Until(Lane lane, u64 frame) const {
    const std::scoped_lock l{m_};
    const std::size_t i = static_cast<std::size_t>(lane);
    u64 v = newest_[i];
    for (const Flight& f : flights_) {
        if (f.stamp.frame > frame) continue;
        if (f.going && !f.closed) return std::nullopt;
        v = std::max(v, f.until[i]);
    }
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
