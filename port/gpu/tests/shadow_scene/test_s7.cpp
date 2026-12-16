// SPDX-License-Identifier: GPL-2.0-or-later
// S7: the persistent importer. After any edits its plan must be the one a fresh import of the same facts gives, and it must edit only what changed.
#include <algorithm>
#include <functional>
#include <random>
#include <set>
#include "fixture.h"
#include "shadow_live/facts.h"
#include "shadow_scene/record.h"

namespace shadow::test {
using namespace shadow::live;
namespace {
struct TextSink final : CommandSink {
    std::vector<Command> got;
    bool Submit(std::vector<Command>&& unit) override {
        got = std::move(unit);
        return true;
    }
};
/// A plan in the caller's names: everything a draw depends on, with no key of ours (they differ between a fresh and an edited scene)
std::vector<std::string> Draws(const ViewFacts& v, const shadow::live::Scene& s) {
    const auto selected = Select(s.snap, RequestOf(v, s));
    if (!ok(selected)) return {std::string("selection: ") + CodeName(std::get<Refusal>(selected).code)};
    const Audit plan = Ok(AuditView(s.snap, std::get<Selection>(selected), s.target));
    std::vector<std::string> out;
    const auto name = [&](const Key& k) { return k.valid() ? std::to_string(s.buffers.at(k).address) + "+" + std::to_string(s.buffers.at(k).bytes) : std::string("-"); };
    for (const Packet& p : plan.planned) {
        std::string t = std::to_string(v.objects[s.ObjectOf(p.instance)].id) + "/" + std::to_string(p.section) + " m" + std::to_string(s.materials.at(p.material)) + " v" + std::to_string(int(p.variant)) +
                        " r" + std::to_string(p.raster) + " " + std::to_string(p.first_index) + "," + std::to_string(p.index_count) + "," + std::to_string(p.base_vertex);
        for (const Key& k : {p.index_buffer, p.vertex_buffer, p.records, p.list, p.args, p.uv1_buffer, p.packed_ids, p.packed_matrices, p.blend_weights, p.cell_ids, p.cell_table}) t += " " + name(k);
        if (p.alpha_texture.valid()) t += " t" + std::to_string(s.textures.at(p.alpha_texture));
        t += " s" + std::to_string(int(p.source)) + " n" + std::to_string(p.instances) + " a" + std::to_string(p.args_offset) + " ref " + std::to_string(p.alpha_test.reference) + "/" +
             std::to_string(p.alpha_test.floor) + "/" + std::to_string(p.alpha_test.cells) + (p.alpha_test.dither ? "d" : "");
        u64 h = Fnv(p.clip_from_object.data(), sizeof p.clip_from_object);
        h = Fnv(p.alpha_test.uv_transform.data(), sizeof p.alpha_test.uv_transform, h);
        out.push_back(t + " " + std::to_string(h));
    }
    for (const Refusal& r : plan.blockers) out.push_back(std::string(CodeName(r.code)) + ": " + r.detail);
    std::sort(out.begin(), out.end()); // (equal distances are ordered by our keys)
    return out;
}
struct Game { // facts that change the way the game's do
    std::mt19937 rng{77};
    ViewFacts v;
    u64 next{1};
    u32 Pick(u32 n) { return static_cast<u32>(rng() % n); }
    float Unit() { return static_cast<float>(Pick(2001)) / 1000.f - 1.f; }
    void NewMaterial() {
        MaterialFact m;
        m.texture = 500 + Pick(6), m.flags = Pick(3) == 0 ? 0u : 1u, m.word_d0 = Pick(4) == 0 ? 1 : 0;
        if (Pick(5) == 0) m.own_word = 1, m.own_vertex_program = Pick(3) == 0 ? program::OwnCells : program::OwnC, m.columns = 4.f;
        m.constants.emplace();
        for (float& f : *m.constants) f = 0.25f;
        v.materials[1000 + next++] = m;
    }
    void NewModel() {
        ModelFact m;
        m.render_data = m.streams_known = true, m.vertices = {0x100000 * next, 3200, 4}, m.indices = {0x100000 * next + 0x8000, 6000, 2};
        for (const Stream s : {Stream::SecondUv, Stream::CellTable, Stream::CellIds, Stream::BlendWeights}) m.At(s) = {0x100000 * next + 0x10000 + 0x1000 * u64(s), 1600, 8};
        v.models[2000 + next++] = m;
    }
    template <class M> u64 Any(const M& m) { return std::next(m.begin(), Pick(u32(m.size())))->first; }
    void NewObject() {
        ObjectFact o;
        o.id = 10000 + next++, o.state_low = 1, o.component = o.component_active = true, o.model = Any(v.models);
        o.world = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        Move(o);
        for (u32 i = 0; i <= Pick(3); ++i) o.sections.push_back({next, Any(v.materials), 3 * i, 1 + Pick(4)});
        if (Pick(6) == 0) o.group = 7000 + Pick(3), v.groups[o.group] = {4, Pick(2) == 0 ? 53 : 0, {0x900000, 512, 128}, {0x910000, 64, 4}, {0x920000, 4096, 0}};
        if (Pick(5) == 0) o.state_high = o.path = 1, o.skin_ready = true;
        v.objects.push_back(o);
    }
    void Move(ObjectFact& o) {
        const Vec3 c{8 * Unit(), 8 * Unit(), 8 * Unit()};
        for (std::size_t i = 0; i < 3; ++i) o.box[i] = c[i] - 1, o.box[4 + i] = c[i] + 1, o.world[12 + i] = c[i];
    }
    Game() {
        v.clip_from_world = CubeLight().clip_from_world, v.list_owner = 2, v.view_bits = 4, v.second_reference = 0.25f, v.sampler = 3, v.frame = 1;
        for (u32 i = 0; i < 12; ++i) NewMaterial(), NewModel();
        for (u32 i = 0; i < 60; ++i) NewObject();
    }
    void Step() {
        ++v.frame;
        for (u32 n = Pick(4); n-- > 0;) {
            ObjectFact& o = v.objects[Pick(u32(v.objects.size()))];
            switch (Pick(15)) {
            case 0: Move(o); break;
            case 1: o.state_low ^= 1; break;
            case 2: o.component_active = !o.component_active; break;
            case 3: o.model = Any(v.models); break;
            case 4: o.sections[0].material = Any(v.materials); break;
            case 5: o.sections.push_back({next, Any(v.materials), 0, 2}); break;
            case 6: v.models[Any(v.models)].vertices.address ^= 0x40; break; // (a pose's other buffer)
            case 7: (*v.materials[Any(v.materials)].constants)[Pick(40)] = Unit(); break;
            case 8: v.materials[Any(v.materials)].flags ^= 0x2; break;
            case 9: NewObject(); break;
            case 10: std::swap(o, v.objects.back()), v.objects.pop_back(); break;
            case 11: v.second_reference = 0.25f + 0.001f * float(v.frame); break;
            case 12: if (o.group != 0) v.groups[o.group].instances ^= 1; break;
            case 13: v.eye = {Unit(), Unit(), Unit()}; break;
            case 14: o.group = o.group != 0 ? 0 : Any(v.groups); break;
            default: break;
            }
        }
    }
};
void SameAsFresh() {
    Game g;
    Mirror mirror;
    u32 different = 0, drawn = 0, edits = 0;
    for (u32 i = 0; i < 600; ++i) {
        CHECK(!mirror.Sync(g.v));
        shadow::live::Scene fresh;
        CHECK(!Import(g.v, fresh));
        const auto a = Draws(g.v, mirror.Get()), b = Draws(g.v, fresh);
        different += a != b, drawn += u32(b.size()), edits += i != 0 ? mirror.Last().instances + mirror.Last().meshes : 0;
        g.Step();
    }
    CHECK(different == 0);
    CHECK(drawn > 600 * 10 && edits < 600 * 40); // (it does draw, and it does not start over every frame: 60 objects, the posed ones always edited)
}
void Persistence() {
    Game g;
    for (ObjectFact& o : g.v.objects) o.state_high = o.path = 0;
    Mirror m;
    CHECK(!m.Sync(g.v));
    const auto first = Draws(g.v, m.Get());
    const Key atlas = m.Get().atlas;
    ++g.v.frame;
    CHECK(!m.Sync(g.v) && m.Last().instances == 0 && m.Last().meshes == 0 && m.Last().materials == 0 && m.Last().resources == 0 && m.Last().removed == 0);
    CHECK(Draws(g.v, m.Get()) == first && m.Get().atlas == atlas);
    // frames do not go back
    CHECK(m.Sync(g.v).has_value());
    ++g.v.frame;
    CHECK(!m.Sync(g.v) && Draws(g.v, m.Get()) == first); // (and it recovers)
    // an object listed twice has no one state
    ViewFacts twice = g.v;
    ++twice.frame, twice.objects.push_back(twice.objects[0]);
    CHECK(m.Sync(twice).has_value());
    ++(g.v.frame = twice.frame);
    CHECK(!m.Sync(g.v) && Draws(g.v, m.Get()) == first);
    // facts not read this frame leave the mesh as it was; read again, they take effect
    for (ObjectFact& o : g.v.objects) o.detailed = false, o.sections.clear(), o.model = 0;
    ++g.v.frame;
    CHECK(!m.Sync(g.v) && m.Last().meshes == 0 && Draws(g.v, m.Get()) == first);
    // everything gone: an empty view, not an old one
    g.v.objects.clear(), ++g.v.frame;
    CHECK(!m.Sync(g.v) && m.Last().removed > 0 && Draws(g.v, m.Get()).empty());
}
void OneAddressTwoSizes() { // two meshes that start at one address and have different lengths are two buffers
    Game g;
    ModelFact a = g.v.models.begin()->second, b = a;
    b.vertices.bytes = a.vertices.bytes + 32;
    for (std::size_t i = 0; i < 2; ++i) g.v.objects[i].group = 0, g.v.objects[i].model = 900 + i, g.v.objects[i].id = 50 + i;
    g.v.models[900] = a, g.v.models[901] = b;
    Mirror m;
    CHECK(!m.Sync(g.v));
    std::set<u64> sizes;
    for (const auto& [k, f] : m.Get().buffers) if (f.address == a.vertices.address) sizes.insert(f.bytes);
    CHECK(sizes.contains(a.vertices.bytes) && sizes.contains(b.vertices.bytes));
    for (const auto& [k, f] : m.Get().buffers) CHECK(m.Get().table.Find(k)->lease->bytes == f.bytes);
}
void ReusedName() { // an address the game uses again for another object, material or texture
    Game g;
    Mirror m;
    CHECK(!m.Sync(g.v));
    ObjectFact other = g.v.objects[1];
    other.id = g.v.objects[0].id;
    g.v.objects[0] = other, g.v.materials.begin()->second = std::next(g.v.materials.begin())->second, ++g.v.frame;
    CHECK(!m.Sync(g.v));
    shadow::live::Scene fresh;
    CHECK(!Import(g.v, fresh) && Draws(g.v, m.Get()) == Draws(g.v, fresh));
}
} // namespace
void RunS7() {
    SameAsFresh(), Persistence(), OneAddressTwoSizes(), ReusedName();
}
} // namespace shadow::test
