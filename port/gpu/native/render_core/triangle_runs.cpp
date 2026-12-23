// SPDX-License-Identifier: GPL-2.0-or-later
#include "render_core/triangle_runs.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace render::runs {
namespace {
std::uint64_t Mix(std::uint64_t h, const void* data, std::size_t n) {
    const auto* p = static_cast<const unsigned char*>(data);
    std::uint64_t w = 0;
    for (; n >= 8; p += 8, n -= 8) std::memcpy(&w, p, 8), h = (h ^ w) * 0x9e3779b97f4a7c15ull, h ^= h >> 32;
    if (n != 0) w = 0, std::memcpy(&w, p, n), h = (h ^ w ^ n) * 0x9e3779b97f4a7c15ull, h ^= h >> 32;
    return h;
}
constexpr std::uint32_t VertexStep = 32, RowStep = 64;
} // namespace

/// Reads a mesh's bytes; `build`: makes its boxes, else only compares with what they were made from. False: not usable, or not the same
bool Cache::Look(const Mesh& m, Entry& e, const Reader& read, bool build) {
    const std::size_t index_bytes = std::size_t{m.count} * 2;
    if (m.count < 3 || m.count % 3 != 0 || (std::uint64_t{m.first} + m.count) * 2 > m.indices.bytes || (m.ids.address != 0) != (m.rows.address != 0) || m.rows.bytes > 1024 * RowStep) return e.why = "shape", false;
    std::vector<std::uint16_t> index(m.count);
    if (!read(m.indices.address + 2ull * m.first, index.data(), index_bytes)) return e.why = "indices unread", false;
    const auto [lo16, hi16] = std::minmax_element(index.begin(), index.end());
    std::uint32_t lo = *lo16 + m.base, hi = *hi16 + m.base;
    std::uint64_t h = Mix(0x7269, index.data(), index_bytes);
    looked_ += index_bytes;
    std::vector<std::uint32_t> ids;
    const std::vector<unsigned char>* rows = nullptr;
    std::uint32_t ids_from = lo;
    if (m.ids.address != 0) {
        if ((std::uint64_t{hi} + 1) * 4 > m.ids.bytes) return e.why = "ids too short", false;
        ids.resize(hi - lo + 1);
        if (!read(m.ids.address + 4ull * lo, ids.data(), ids.size() * 4)) return e.why = "ids unread", false;
        h = Mix(h, ids.data(), ids.size() * 4), looked_ += ids.size() * 4;
        std::uint32_t a = ~0u, b = 0, row = 0;
        for (const std::uint16_t i : index) { const std::uint32_t id = ids[i + m.base - ids_from]; a = std::min(a, id & 0x3fffff), b = std::max(b, id & 0x3fffff), row = std::max(row, id >> 22); }
        lo = a, hi = b;
        if ((std::uint64_t{row} + 1) * RowStep > m.rows.bytes) return e.why = "rows too short", false;
        if (build && !rows_.contains(m.rows)) {
            std::vector<unsigned char> now(m.rows.bytes);
            if (!read(m.rows.address, now.data(), now.size())) return e.why = "rows unread", false;
            rows_.emplace(m.rows, std::move(now));
        }
    }
    if ((std::uint64_t{hi} + 1) * VertexStep > m.vertices.bytes) return e.why = "vertices too short", false;
    scratch_.resize((std::size_t{hi} - lo + 1) * VertexStep);
    if (!read(m.vertices.address + std::uint64_t{lo} * VertexStep, scratch_.data(), scratch_.size())) return e.why = "vertices unread", false;
    h = Mix(h, scratch_.data(), scratch_.size()), looked_ += scratch_.size();
    if (!build) return h == e.hash;
    if (!ids.empty()) rows = &rows_.at(m.rows);
    e.hash = h;
    const std::uint32_t n = (m.count / 3 + Triangles - 1) / Triangles;
    e.box.assign(std::size_t{n} * 6, 0);
    for (std::uint32_t r = 0; r < n; ++r) {
        float a[3]{INFINITY, INFINITY, INFINITY}, b[3]{-INFINITY, -INFINITY, -INFINITY};
        for (std::uint32_t k = r * Triangles * 3, end = std::min(m.count, (r + 1) * Triangles * 3); k < end; ++k) {
            std::uint32_t id = index[k] + m.base, row = 0;
            if (!ids.empty()) id = ids[id - ids_from], row = id >> 22, id &= 0x3fffff;
            float p[3];
            std::memcpy(p, scratch_.data() + std::size_t{id - lo} * VertexStep, 12);
            if (!ids.empty()) {
                float w[16];
                std::memcpy(w, rows->data() + std::size_t{row} * RowStep, RowStep);
                if (w[3] != 0 || w[7] != 0 || w[11] != 0 || std::fabs(w[15]) != 1) return e.why = "a row that is not affine", false;
                // (the last number is the piece's handedness, 1 or -1: the programs place a vertex with the other twelve)
                const float x = p[0], y = p[1], z = p[2];
                for (std::uint32_t j = 0; j < 3; ++j) p[j] = x * w[j] + y * w[4 + j] + z * w[8 + j] + w[12 + j];
            }
            for (std::uint32_t j = 0; j < 3; ++j) {
                if (!std::isfinite(p[j])) return e.why = "a vertex that is not a number", false;
                a[j] = std::min(a[j], p[j]), b[j] = std::max(b[j], p[j]);
            }
        }
        for (std::uint32_t j = 0; j < 3; ++j) { // (a little larger than exact: the box's own rounding, and the shader's order of sums)
            const float centre = a[j] * .5f + b[j] * .5f, half = std::max(b[j] - centre, centre - a[j]);
            e.box[r * 6 + j] = centre, e.box[r * 6 + 3 + j] = half + 1e-5f * (std::fabs(centre) + half) + 1e-6f;
        }
    }
    return true;
}

void Cache::Step(const Reader& read) {
    ++now_;
    const bool waiting = std::any_of(entries_.begin(), entries_.end(), [](const auto& x) { return x.second.state == Entry::State::Seen || x.second.state == Entry::State::Built; });
    const std::uint64_t until = looked_ + (waiting ? o_.budget : o_.budget / 8);
    std::size_t seen = 0;
    auto it = entries_.lower_bound(next_);
    for (; seen < entries_.size() && looked_ < until; ++seen) {
        if (it == entries_.end()) it = entries_.begin();
        const Mesh& m = it->first;
        Entry& e = it->second;
        if (now_ - e.used > 600) { it = entries_.erase(it); if (entries_.empty()) break; continue; } // (not drawn any more: another level)
        if (e.state != Entry::State::Refused && now_ + 1 >= e.since + o_.settle) {
            if (e.state == Entry::State::Seen) {
                e.state = Look(m, e, read, true) ? Entry::State::Built : Entry::State::Refused, e.since = now_ + 1;
            } else if (Look(m, e, read, false)) {
                e.state = Entry::State::Ready, e.since = now_ + 1;
            } else {
                ++changed_, e.since = now_ + 1, e.state = ++e.changes > 4 ? Entry::State::Refused : Entry::State::Seen;
            }
        }
        ++it;
    }
    if (it != entries_.end()) next_ = it->first;
    else next_ = {};
    for (auto x = rows_.begin(); x != rows_.end();) { // (small, and may move at any time: every look)
        scratch_.resize(x->second.size());
        if (read(x->first.address, scratch_.data(), scratch_.size()) && std::memcmp(scratch_.data(), x->second.data(), scratch_.size()) == 0) { ++x; continue; }
        for (auto& [m, e] : entries_) if (m.rows == x->first && (e.state == Entry::State::Built || e.state == Entry::State::Ready))
            ++changed_, e.since = now_ + 1, e.state = ++e.changes > 4 ? Entry::State::Refused : Entry::State::Seen;
        x = rows_.erase(x);
    }
}

void Cache::Add(Visible& out, const Mesh* mesh, std::uint32_t first, std::uint32_t count, const std::array<float, 16>& clip, const Near* near) {
    if (out.at.empty()) out.at.push_back(0);
    const Entry* e = nullptr;
    if (mesh != nullptr && mesh->count > Triangles * 3 / 2) {
        Entry& known = entries_[*mesh];
        if (known.since == 0) known.since = now_ + 1;
        known.used = now_;
        if (known.state == Entry::State::Ready) e = &known;
    }
    out.triangles += count / 3;
    if (e == nullptr || mesh->first != first || mesh->count != count) {
        out.whole.push_back(1), out.at.push_back(static_cast<std::uint32_t>(out.ranges.size())), out.kept += count / 3, out.unknown += count / 3;
        return;
    }
    // x + w, w - x, y + w, w - y and w itself, all at least 0 inside; far and near are left to the hardware (a program may clamp depth instead of clipping it)
    std::array<std::array<float, 8>, 5> plane{};
    for (std::uint32_t p = 0; p < 5; ++p) {
        for (std::uint32_t i = 0; i < 4; ++i) {
            const float w = clip[i * 4 + 3];
            plane[p][i] = p == 4 ? w : p < 2 ? w + (p == 0 ? clip[i * 4] : -clip[i * 4]) : w + (p == 2 ? clip[i * 4 + 1] : -clip[i * 4 + 1]);
        }
        for (std::uint32_t i = 0; i < 3; ++i) plane[p][4 + i] = std::fabs(plane[p][i]);
    }
    const std::uint32_t n = static_cast<std::uint32_t>(e->box.size() / 6);
    const float* b = e->box.data();
    for (std::uint32_t r = 0; r < n; ++r, b += 6) {
        bool in = true;
        for (const auto& p : plane) {
            const float at = p[0] * b[0] + p[1] * b[1] + p[2] * b[2] + p[3], reach = p[4] * b[3] + p[5] * b[4] + p[6] * b[5];
            const float margin = 1e-4f * (p[4] * std::fabs(b[0]) + p[5] * std::fabs(b[1]) + p[6] * std::fabs(b[2]) + std::fabs(p[3]) + reach);
            in = in && !(at + reach < -margin); // (a NaN keeps the run)
        }
        if (in && near != nullptr) {
            float d2 = 0;
            for (std::uint32_t k = 0; k < 3; ++k) {
                const float* w = near->world;
                const float at = b[0] * w[k] + b[1] * w[4 + k] + b[2] * w[8 + k] + w[12 + k], reach = b[3] * std::fabs(w[k]) + b[4] * std::fabs(w[4 + k]) + b[5] * std::fabs(w[8 + k]);
                const float away = std::max(std::fabs(at - near->place[k]) - reach, 0.0f);
                d2 += away * away;
            }
            in = !(d2 > near->radius * near->radius);
        }
        if (!in) continue;
        const std::uint32_t from = first + r * Triangles * 3, size = std::min(Triangles * 3, count - r * Triangles * 3);
        if (out.ranges.size() > out.at.back() && out.ranges.back().first + out.ranges.back().count == from) out.ranges.back().count += size;
        else out.ranges.push_back({from, size});
        out.kept += size / 3;
    }
    out.whole.push_back(0), out.at.push_back(static_cast<std::uint32_t>(out.ranges.size()));
}

std::vector<std::string> Cache::Why() const {
    std::vector<std::string> all;
    for (const auto& [m, e] : entries_) if (e.state == Entry::State::Refused)
        all.push_back(std::string{e.why} + ": " + std::to_string(m.count / 3) + " triangles from " + std::to_string(m.first) + ", base " + std::to_string(m.base) + ", bytes: indices " + std::to_string(m.indices.bytes) + " vertices " + std::to_string(m.vertices.bytes) +
                      " ids " + std::to_string(m.ids.bytes) + " rows " + std::to_string(m.rows.bytes));
    return all;
}

Cache::Counts Cache::Count() const {
    Counts c{.meshes = entries_.size(), .changed = changed_, .looked = looked_};
    for (const auto& [m, e] : entries_) c.ready += e.state == Entry::State::Ready, c.refused += e.state == Entry::State::Refused, c.runs += e.box.size() / 6;
    return c;
}
} // namespace render::runs
