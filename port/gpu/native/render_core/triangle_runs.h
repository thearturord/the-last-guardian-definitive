// SPDX-License-Identifier: GPL-2.0-or-later
// triangle_runs: leaves out the triangles of still meshes that lie wholly outside a view. A section's index range is cut into runs of neighbouring triangles, each
// with a box in the body's space, made once from the mesh's own bytes. A view asks which runs its side planes can see and draws only those, in their old order.
// Exact by construction: a run is left out only when its whole box lies beyond one plane by more than a rounding margin, so no texel can change.
// Not for posed meshes, instance groups or programs that move vertices: the caller decides that. No engine pointer is followed here but through `Reader`.
#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace render::runs {
constexpr std::uint32_t Triangles = 128; ///< in one run
struct Bytes { std::uint64_t address{}, bytes{}; auto operator<=>(const Bytes&) const = default; };
/// Vertices: 32 bytes each, position = 3 floats at 0. Packed (rows and ids given): the id at index + base names the vertex (low 22 bits) and the matrix row set (high 10)
struct Mesh {
    Bytes indices, vertices, ids, rows;
    std::uint32_t first{}, count{}, base{};
    auto operator<=>(const Mesh&) const = default;
};
struct Range { std::uint32_t first{}, count{}; bool operator==(const Range&) const = default; };
/// Draw n's ranges are ranges[at[n] .. at[n + 1]); `whole[n]`: drawn as it is
struct Visible {
    std::vector<Range> ranges;
    std::vector<std::uint32_t> at;
    std::vector<std::uint8_t> whole;
    std::uint64_t triangles{}, kept{}, unknown{}; ///< of the draws looked at; `unknown`: drawn whole, no boxes (yet)
    [[nodiscard]] std::size_t Draws() const { return whole.size(); }
};
/// Copies mesh bytes. False: they cannot be read
using Reader = std::function<bool(std::uint64_t address, void* to, std::size_t bytes)>;

class Cache {
public:
    struct Options {
        std::uint32_t settle{30};      ///< looks between the first sight, the boxes and the second look that has to find the same bytes (a level still loading)
        std::uint64_t budget{1 << 19}; ///< bytes read a look, for new boxes and for looking again (an eighth of it once every mesh has its boxes)
    };
    Cache() = default;
    explicit Cache(const Options& o) : o_(o) {}
    /// Once per planned frame, before Add: makes boxes and looks at known meshes again, within the budget
    void Step(const Reader& read);
    /// The next draw of the pass. `clip`: row vectors, clip = (position, 1) * clip. Null mesh: not for us, drawn whole
    /// `near` (an experiment that changes the picture): runs whose box is farther than `radius` from `place` are left out too; `world`: row vectors
    struct Near { const float* world{}; float place[3]{}, radius{}; };
    void Add(Visible& out, const Mesh* mesh, std::uint32_t first, std::uint32_t count, const std::array<float, 16>& clip, const Near* near = nullptr);
    struct Counts { std::uint64_t meshes{}, ready{}, refused{}, changed{}, runs{}, looked{}; };
    [[nodiscard]] Counts Count() const;
    [[nodiscard]] std::vector<std::string> Why() const; ///< the refused meshes

private:
    struct Entry {
        enum class State : std::uint8_t { Seen, Built, Ready, Refused } state{State::Seen};
        std::uint64_t since{}, used{}, hash{};
        std::vector<float> box; ///< six floats a run: centre, half
        std::uint32_t changes{};
        const char* why{""};
    };
    bool Look(const Mesh& m, Entry& e, const Reader& read, bool build);
    Options o_;
    std::uint64_t now_{}, changed_{}, looked_{};
    std::map<Mesh, Entry> entries_;
    std::map<Bytes, std::vector<unsigned char>> rows_; ///< packed meshes: the matrices the boxes were made with (many sections share them)
    Mesh next_{};
    std::vector<unsigned char> scratch_;
};
} // namespace render::runs
