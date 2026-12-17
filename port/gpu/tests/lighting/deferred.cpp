// SPDX-License-Identifier: GPL-2.0-or-later
// M3, L1: the deferred lighting as a pass of our own (native/lighting), without the game, over a cave dataset. deferred DATASET
// 1. the engine's objects, read out of the recorded memory as it was when the G-buffer was drawn -> facts -> plan. Every binding, group count and sampler of the plan against what the
//    game bound in that frame, and that it dispatched nothing else of the lighting;
// 2. the plan's passes with the frame planner's barriers in ONE command buffer on the recorded inputs, under synchronization validation. The scene colour behind each of them against the
//    game's, every texel;
// 3. what has to be noticed: each input as zeros, the texels the lighting leaves alone, a barrier left out;
// 4. what has to be refused.
#include <algorithm>
#include <cinttypes>
#include <functional>
#include <memory>
#include <set>
#include "lighting/gpu.h"
#include "lighting/reader.h"
#include "render_gpu/plan_barriers.h"
#include "scene_replay/dispatch.h"
#include "scene_replay/guest.h"
#include "scene_replay/memory.h"
#include "scene_replay/survivors.h"
using namespace lighting;
using dataset::json;
using dataset::Set;
namespace {
int bad = 0;
void Fail(const std::string& what) { if (++bad <= 20) std::printf("FAIL %s\n", what.c_str()); }
constexpr auto At = [](auto e) { return static_cast<std::size_t>(e); };
constexpr u64 Full[] = {0xc7bc26c4, 0xf3d1253d, 0x775d0654, 0xe9523c39, 0x2c06b143, 0x720f6273, 0xbbb1ed66, 0xdcf9176e, 0x0eeb1ea0, 0x368c02c1}; // the engine's ten
struct Shot {
    u64 n{};
    Facts facts;
    std::vector<u8> view_constants, light_constants; ///< as they were then
    std::vector<const dataset::Dispatch*> game;      ///< its lighting dispatches, in order
    const dataset::Dispatch* cull{};
};
std::vector<Shot> Read(const Set& set, replay::Mapped& m) {
    std::map<u64, const dataset::Frame*> at;
    for (const auto& f : set.passes) if (f.line["pass"] == "gbuffer") at[Set::Order(f.line, "memory_pass")] = &f;
    std::vector<replay::Range> ranges;
    for (const auto& r : set.about["base"]["ranges"]) ranges.push_back({r[0], r[1]});
    std::vector<Shot> out;
    const auto put = [&](const std::vector<replay::Run>& runs) { if (const auto w = m.Put(runs, set.pieces); !w.empty()) std::printf("FAIL memory: %s\n", w.c_str()), std::exit(1); };
    if (const auto w = m.Reserve(ranges); !w.empty()) std::printf("FAIL memory: %s\n", w.c_str()), std::exit(1);
    put(set.Runs(set.about["base"]["runs"]));
    Core::NativeGuest::g_image_base = set.about["image_base"];
    for (const auto& [order, runs] : set.memory) {
        put(set.Runs(runs));
        const auto f = at.find(order);
        if (f == at.end()) continue;
        Shot x{.n = f->second->Number()};
        x.facts.stamp = {1, x.n + 1, x.n + 1};
        const auto no = m.Guarded([&] {
            const json& l = f->second->line;
            Core::Lighting::ReadFacts(l["rd"], l["frame_view"], l["env_texture"], x.facts);
            x.view_constants = Core::Lighting::ReadConstants(x.facts.buffers[At(Buffer::ViewConstants)]), x.light_constants = Core::Lighting::ReadConstants(x.facts.buffers[At(Buffer::LightConstants)]);
        });
        if (no) Fail("frame " + std::to_string(x.n) + ": the reader wants memory that was not recorded, " + std::to_string(*no));
        out.push_back(std::move(x));
    }
    const auto& whole = set.about["whole_frames"]; // (a dispatch's frame is its place in this list)
    for (Shot& x : out) for (const auto& d : set.whole) {
        if (!d.whole["frame"].is_number() || whole[d.whole["frame"].get<std::size_t>()]["n"] != x.n) continue;
        const u64 hash = std::stoull(d.program, nullptr, 16);
        if (std::find(std::begin(Full), std::end(Full), hash) != std::end(Full)) x.game.push_back(&d);
        if (hash == 0xd3bcee20) x.cull = &d;
    }
    return out;
}
/// 1. Everything our plan says against everything the game did
struct Agreed { u64 images{}, buffers{}, groups{}, samplers{}, words{}, constants{}, constants_later{}; };
void Compare(const Set& set, const Shot& f, const Deferred& plan, Agreed& a) {
    const std::string where = "frame " + std::to_string(f.n) + " ";
    if (plan.passes.size() != f.game.size()) return Fail(where + "we have " + std::to_string(plan.passes.size()) + " passes, the game dispatched " + std::to_string(f.game.size()));
    for (std::size_t i = 0; i < plan.passes.size(); ++i) {
        const Pass& p = plan.passes[i];
        const dataset::Dispatch& d = *f.game[i];
        const json& w = d.whole;
        const std::string at = where + p.program->name + ": ";
        if (std::stoull(d.program, nullptr, 16) != p.program->hash) { Fail(at + "the game ran " + d.program); continue; }
        if (w["images"].size() != p.program->images.size() || d.bindings.size() != p.program->buffers.size() + (p.program->descriptor_words != 0) || w["samplers"].size() != p.program->samplers.size()) { Fail(at + "another number of bindings"); continue; }
        for (std::size_t k = 0; k < p.program->images.size(); ++k) {
            const Image n = p.program->images[k];
            if (w["images"][k]["view"] != plan.images[At(n)] || w["images"][k]["written"] != (n == Image::SceneColour)) Fail(at + NameOf(n) + ": we have view " + std::to_string(plan.images[At(n)]) + ", the game " + w["images"][k]["view"].dump());
            else ++a.images;
        }
        for (std::size_t k = 0; k < p.program->buffers.size(); ++k) {
            const Buffer n = p.program->buffers[k];
            if (d.bindings[k].address != plan.buffers[At(n)].address || d.bindings[k].bytes != plan.buffers[At(n)].bytes || d.bindings[k].written) Fail(at + NameOf(n) + ": another buffer than the game's");
            else ++a.buffers;
        }
        if (p.program->descriptor_words != 0) {
            const auto ours = DescriptorWords(*p.program, plan);
            const auto its = set.Bytes(d.bindings.back().piece);
            u32 elements{};
            if (d.bindings.back().address != 0 || its.size() != ours.size() * 4) Fail(at + "the block of descriptor words has another size");
            else if (std::memcpy(&elements, &its[p.program->elements_word * 4], 4); elements != ours[p.program->elements_word]) Fail(at + "the tile lists have " + std::to_string(elements) + " elements, not " + std::to_string(ours[p.program->elements_word]));
            else ++a.words;
        }
        if (w["indirect"] != p.indirect) Fail(at + "directly or not: the other way round");
        else if (!p.indirect && d.groups != p.groups) Fail(at + "other group counts");
        else if (p.indirect) { // what stands at the place our pass reads its counts from, as the cull left it
            const auto args = f.cull != nullptr ? set.Bytes(f.cull->bindings[0].piece) : std::vector<u8>{};
            std::array<u32, 3> n{};
            if (f.cull == nullptr || f.cull->bindings[0].address != plan.buffers[At(Buffer::Arguments)].address || args.size() != plan.buffers[At(Buffer::Arguments)].bytes) Fail(at + "the group counts are not where the tile cull wrote them");
            else if (std::memcpy(n.data(), &args[p.arguments], 12); n != d.groups) Fail(at + "other group counts than the game's at that place");
            else ++a.groups;
        } else ++a.groups;
        const auto constants = [&](Buffer n, const std::vector<u8>& ours) {
            for (std::size_t k = 0; k < p.program->buffers.size(); ++k) if (p.program->buffers[k] == n) ++(set.Bytes(d.bindings[k].piece) == ours ? a.constants : a.constants_later);
        };
        constants(Buffer::ViewConstants, f.view_constants), constants(Buffer::LightConstants, f.light_constants);
    }
}
/// The engine's sampler as it describes itself, against the one the game's dispatch had. The level of anisotropy is the port's setting, not the engine's, and is not looked at
void CompareSampler(const json& its, u64 object, const std::string& at, Agreed& a) {
    using Core::NativeGuest::R;
    const u32 filter = R<u32>(object + 0x30) % 9;
    const auto address = [&](u32 i) { constexpr u32 as[] = {0, 1, 2, 3, 4}; return as[std::min(R<u32>(object + 0x34 + 4 * i), 4u)]; };
    const auto level = [](float v) { return v >= 0 ? static_cast<float>(static_cast<u32>(std::min(v, 4095.f / 256.f) * 256.f)) / 256.f : 0.f; };
    const bool linear = filter == 7; // (the only kind these programs use: linear every way)
    if (!linear || its[0] != 1 || its[1] != 1 || its[2] != 1 || its[3] != address(0) || its[4] != address(1) || its[5] != address(2) || its[9].get<float>() != level(R<float>(object + 0x5c)) || its[10].get<float>() != level(R<float>(object + 0x60)) || its[11].get<bool>()) Fail(at + "another sampler");
    else ++a.samplers;
}
/// 2. The recorded contents behind our plan
struct Change {
    int image{-1}, buffer{-1};              ///< this one as zeros
    const std::vector<u8>* colour{};        ///< the scene colour starts as this
    int without{-1};                        ///< this pass goes without its barriers
    std::size_t passes{~std::size_t{0}};    ///< only so many
};
class Stage1 {
public:
    Stage1(const Set& set, dataset::Content& c, dataset::Again& again) : set_(set), c_(c), again_(again) { gpu_.Make(c.d.device, false); }
    /// Our passes on the frame's recorded contents; the scene colour they leave. Empty: something is missing, and said
    std::vector<u8> Run(const Shot& f, const Deferred& plan, const Change& change = {}) {
        Bindings b;
        std::array<vk::Image, Images> images{};
        const json* colour{};
        for (std::size_t i = 0; i < plan.passes.size(); ++i) {
            const Program& p = *plan.passes[i].program;
            const dataset::Dispatch& d = *f.game[i];
            const auto code = set_.Bytes(Set::Of(d.whole["module"]));
            std::vector<u32> words(code.size() / 4);
            std::memcpy(words.data(), code.data(), words.size() * 4);
            if (const char* why = gpu_.AddProgram(p.hash, words)) return Fail(std::string{p.name} + ": cannot make " + why), std::vector<u8>{};
            for (std::size_t k = 0; k < p.images.size(); ++k) {
                const auto n = At(p.images[k]);
                if (images[n]) continue;
                const json& x = d.whole["images"][k];
                const bool target = p.images[k] == Image::SceneColour;
                const std::vector<u8> zeros(static_cast<int>(n) == change.image ? set_.Bytes(Set::Of(x["before"])).size() : 0);
                json renamed = x; // (one made of other contents must not be found under the kept one's name)
                if (!zeros.empty()) renamed["texture"] = x["texture"].get<u64>() + (1ull << 40);
                const auto made = again_.Bind(zeros.empty() ? x : renamed, target ? change.colour : zeros.empty() ? nullptr : &zeros);
                if (target) colour = &x;
                images[n] = made.image, b.images[n] = made.view;
            }
            for (std::size_t k = 0; k < p.buffers.size(); ++k) if (const auto n = At(p.buffers[k]); !b.buffers[n].buffer) b.buffers[n] = static_cast<int>(n) == change.buffer ? c_.Blank(plan.buffers[n].bytes) : c_.Buffer(set_, d.bindings[k].piece);
            for (std::size_t k = 0; k < p.samplers.size(); ++k) b.samplers[p.samplers[k]] = again_.SamplerOf(d.whole["samplers"][k]);
            if (p.descriptor_words != 0) {
                const auto w = DescriptorWords(p, plan);
                auto& at = words_[w];
                if (!at) at = std::make_unique<render::gpu::HostBuffer>(), (void)at->Make(c_.d.vma, w.size() * 4, render::gpu::HostBuffer::For::Shaders), std::memcpy(at->As<u8>(), w.data(), w.size() * 4);
                b.words[p.hash] = {at->Handle(), 0, w.size() * 4};
            }
        }
        b.buffers[At(Buffer::Arguments)] = c_.Buffer(set_, f.cull->bindings[0].piece);
        std::string why;
        if (!gpu_.Resolves(plan, b, why)) return Fail("our plan does not resolve: " + why), std::vector<u8>{};
        // the frame, in the planner's words. All it reads was made by others: imports, ready
        Names names;
        render::ResourceTable table{plan.stamp};
        u32 next = 0;
        std::map<render::Key, render::gpu::Home> homes;
        const auto name = [&](bool image) {
            const render::Key k{1, ++next, 1, render::Kind::Resource};
            table.Set({.resource = k, .content = 1, .storage = 1, .lease = std::make_shared<render::Backing>(render::Backing{1000 + next, 0, 1 << 24, 1}), .image = image, .provenance = render::Provenance::EngineImport, .mips = image ? 1u : 0u, .layers = image ? 1u : 0u});
            return k;
        };
        for (std::size_t i = 0; i < Images; ++i) names.images[i] = name(true), homes[names.images[i]] = {.image = images[i], .aspect = vk::ImageAspectFlagBits::eColor};
        for (std::size_t i = 0; i < Buffers; ++i) names.buffers[i] = name(false), homes[names.buffers[i]] = {.buffer = b.buffers[i].buffer, .offset = b.buffers[i].offset};
        const auto decls = Declare(plan, names);
        const auto answer = render::PlanFrame(decls, table);
        if (!render::ok(answer)) return Fail("the frame planner refuses: " + std::get<render::Refusal>(answer).detail), std::vector<u8>{};
        const auto* planned = std::get_if<render::FramePlan>(&answer);
        barriers = planned->barriers;
        c_.d.Run([&](vk::CommandBuffer cb) {
            for (std::size_t i = 0; i < std::min(change.passes, planned->steps.size()); ++i) {
                const auto& step = planned->steps[i];
                render::gpu::BarrierBatch batch;
                for (const auto& x : step.before) batch.Add(x, [&](const render::Key& k) { return homes.at(k); });
                if (static_cast<int>(i) != change.without) batch.Record(cb);
                gpu_.Encode(cb, plan.passes[step.pass], b);
            }
        });
        return again_.Read(images[At(Image::SceneColour)], *colour);
    }
    u32 barriers{};

private:
    const Set& set_;
    dataset::Content& c_;
    dataset::Again& again_;
    Gpu gpu_;
    std::map<std::vector<u32>, std::unique_ptr<render::gpu::HostBuffer>> words_;
};
const json& Colour(const dataset::Dispatch& d) {
    for (const json& x : d.whole["images"]) if (x["written"].get<bool>()) return x;
    std::puts("FAIL a lighting dispatch without a target"), std::exit(1);
}
} // namespace
int main(int argc, char** argv) {
    Set set;
    if (const std::string why = argc < 2 ? "deferred DATASET" : set.Open(argv[1]); !why.empty()) return std::printf("FAIL %s\n", why.c_str()), 1;
    replay::Mapped memory;
    const auto frames = Read(set, memory);
    if (frames.empty()) return std::puts("UNAVAILABLE no G-buffer moment in this dataset"), 3;
    const std::size_t Texel = vk::blockSize(static_cast<vk::Format>(frames[0].game.empty() ? 122u : Colour(*frames[0].game[0])["format"].get<u32>()));
    Agreed agreed;
    std::vector<Deferred> plans;
    for (const Shot& f : frames) {
        auto p = Plan(f.facts);
        if (!render::ok(p)) { Fail("frame " + std::to_string(f.n) + " is refused: " + std::get<render::Refusal>(p).detail), plans.emplace_back(); continue; }
        Compare(set, f, std::get<Deferred>(p), agreed);
        plans.push_back(std::move(std::get<Deferred>(p)));
        if (f.game.size() == 3) for (std::size_t k = 0; k < 2; ++k) (void)memory.Guarded([&] { CompareSampler(f.game[2]->whole["samplers"][k], f.facts.samplers[plans.back().passes[2].program->samplers[k]], "frame " + std::to_string(f.n) + " ", agreed); });
    }
    const u64 n = frames.size();
    std::printf("%s the engine's objects against the game's bindings, %" PRIu64 " frames: %" PRIu64 " images, %" PRIu64 " buffers, %" PRIu64 " group counts, %" PRIu64 " samplers, %" PRIu64 " descriptor words the same; constants: %" PRIu64 " final by then, %" PRIu64 " written later\n",
                bad == 0 ? "ok  " : "FAIL", n, agreed.images, agreed.buffers, agreed.groups, agreed.samplers, agreed.words, agreed.constants, agreed.constants_later);
    if (bad != 0) return std::puts("FAIL deferred lighting: the plan is not the game's"), 1;

    dataset::Content content;
    setenv("VK_LAYER_SYNCVAL_SHADER_ACCESSES_HEURISTIC", "1", 1); // (without it the layer leaves out what programs read and write)
    content.d.Open(headless::Pick::Gpu, true, headless::Programs::Materials);
    dataset::Again again(set, content, 64, false);
    Stage1 ours(set, content, again);
    u64 texels = 0, differ = 0, equal_frames = 0;
    std::vector<std::vector<u8>> before;
    for (std::size_t i = 0; i < n; ++i) {
        const Shot& f = frames[i];
        before.push_back(set.Bytes(Set::Of(Colour(*f.game[0])["before"])));
        u64 here = 0;
        for (std::size_t k = 1; k <= plans[i].passes.size(); ++k) { // behind each pass, all in one command buffer up to there
            const auto got = ours.Run(f, plans[i], {.passes = k}), its = set.Bytes(Set::Of(Colour(*f.game[k - 1])["after"]));
            if (got.size() != its.size()) { Fail("frame " + std::to_string(f.n) + ": no picture"); ++here; continue; }
            for (std::size_t b = 0; b < its.size(); b += Texel) ++texels, here += std::memcmp(&got[b], &its[b], Texel) != 0;
        }
        differ += here, equal_frames += here == 0;
        if (here != 0) Fail("frame " + std::to_string(f.n) + ": " + std::to_string(here) + " texels of the scene colour differ");
    }
    std::printf("%s our passes on the recorded inputs: %" PRIu64 " of %" PRIu64 " frames equal, %" PRIu64 " texels looked at, %" PRIu64 " differ; %u barriers a frame\n", differ == 0 && texels != 0 ? "ok  " : "FAIL", equal_frames, n, texels, differ, ours.barriers);
    if (bad != 0) return std::puts("FAIL deferred lighting: not the game's picture"), std::fflush(stdout), std::_Exit(1), 1;
    if (content.d.validation != 0) Fail(std::to_string(content.d.validation) + " messages of the validation layer");

    // 3. inputs as zeros: felt in the last picture, in any of the frames looked at
    std::set<std::string> unfelt, zero;
    u64 felt = 0, asked = 0;
    const std::size_t some[] = {0, n / 2, n - 1};
    const auto last = [&](std::size_t i) { return set.Bytes(Set::Of(Colour(*frames[i].game.back())["after"])); };
    const auto zeros = [&](const std::string& piece) { const auto b = set.Bytes(Set::Of(piece)); return std::all_of(b.begin(), b.end(), [](u8 v) { return v == 0; }); };
    const auto control = [&](const std::string& what, const Change& c, const std::function<bool(std::size_t)>& empty) {
        ++asked;
        bool all_empty = true;
        for (const std::size_t i : some) {
            if (empty(i)) continue;
            all_empty = false;
            if (const auto got = ours.Run(frames[i], plans[i], c); got != last(i)) { ++felt; return; }
        }
        (all_empty ? zero : unfelt).insert(what);
    };
    for (std::size_t k = 0; k < Images; ++k) {
        if (static_cast<Image>(k) == Image::SceneColour) continue;
        control(NameOf(static_cast<Image>(k)), {.image = static_cast<int>(k)}, [&](std::size_t i) {
            for (std::size_t p = 0; p < 3; ++p) for (std::size_t q = 0; q < plans[i].passes[p].program->images.size(); ++q) if (At(plans[i].passes[p].program->images[q]) == k) return zeros(frames[i].game[p]->whole["images"][q]["before"]);
            return true;
        });
    }
    for (std::size_t k = 0; k < Buffers; ++k) {
        if (static_cast<Buffer>(k) == Buffer::Arguments) continue;
        control(NameOf(static_cast<Buffer>(k)), {.buffer = static_cast<int>(k)}, [&](std::size_t i) {
            for (std::size_t p = 0; p < 3; ++p) for (std::size_t q = 0; q < plans[i].passes[p].program->buffers.size(); ++q) if (At(plans[i].passes[p].program->buffers[q]) == k) return zeros(frames[i].game[p]->bindings[q].piece.Text());
            return true;
        });
    }
    const auto list = [](const std::set<std::string>& s) { std::string t; for (const auto& x : s) t += (t.empty() ? "" : ", ") + x; return t.empty() ? std::string{"none"} : t; };
    std::printf("inputs made zeros: %" PRIu64 " of %" PRIu64 " noticed; not noticed: %s; nothing but zeros in the recording: %s\n", felt, asked, list(unfelt).c_str(), list(zero).c_str());
    // the texels the lighting leaves alone are the frame before's: another picture there comes out again, there and nowhere else
    dataset::Survivors through;
    for (const std::size_t i : some) {
        const auto its = last(i), other = dataset::OtherBefore(before[i], its, Texel);
        through += dataset::Follow(before[i], its, ours.Run(frames[i], plans[i], {.colour = &other}), set.Bytes(Set::Of(frames[i].game[0]->whole["images"][0]["before"])), Texel);
    }
    std::printf("the texels left alone: %" PRIu64 " changed beforehand, %" PRIu64 " of them found changed behind the lighting; %" PRIu64 " lit to the value they had, %" PRIu64 " of those changed; %" PRIu64 " others changed\n", through.left, through.followed, through.lit, through.lit_changed, through.elsewhere);
    if (!through.Good()) Fail("the picture of the frame before does not come through as it should");
    u64 caught = 0;
    for (const int k : {1, 2}) { const int was = content.d.validation; (void)ours.Run(frames[0], plans[0], {.without = k}); caught += content.d.validation != was; }
    std::printf("a pass without its barriers: %" PRIu64 " of 2 caught by the validation layer\n", caught);
    if (caught != 2) Fail("a missing barrier went by");

    // 4. refusals
    const Facts good = frames[0].facts;
    const auto refused = [&](const char* what, const std::function<void(Facts&)>& change) { Facts f = good; change(f); if (render::ok(Plan(f))) Fail(std::string{"not refused: "} + what); else ++asked; };
    asked = 0;
    refused("lit by draws", [](Facts& f) { f.compute = false; });
    refused("no direct light", [](Facts& f) { f.options |= 2; });
    refused("no baked light", [](Facts& f) { f.options &= ~1u; });
    refused("baked light of another kind", [](Facts& f) { f.volumes = false; });
    refused("a second list of lights", [](Facts& f) { f.second_list = 1; });
    refused("another program", [](Facts& f) { f.programs[2] = 0x720f6273; });
    refused("no program", [](Facts& f) { f.programs[9] = 0; });
    refused("no size", [](Facts& f) { f.width = 0; });
    refused("group counts outside their buffer", [](Facts& f) { f.buffers[At(Buffer::Arguments)].bytes = 12; });
    for (std::size_t k = 0; k < Images; ++k) refused(NameOf(static_cast<Image>(k)), [&](Facts& f) { f.images[k] = 0; });
    for (std::size_t k = 0; k < Buffers; ++k) refused(NameOf(static_cast<Buffer>(k)), [&](Facts& f) { f.buffers[k] = {}; });
    std::printf("%" PRIu64 " views this pass has no proof for or lacks something of: refused\n", asked);
    Facts dark = good;
    dark.lights = 0;
    if (const auto p = Plan(dark); !render::ok(p) || !std::get<Deferred>(p).passes.empty()) Fail("a view without lights");
    std::printf("%s deferred lighting as a pass of our own: %" PRIu64 " frames, %d failures\n", bad == 0 ? "PASS" : "FAIL", n, bad);
    std::fflush(stdout), std::_Exit(bad == 0 ? 0 : 1);
}
