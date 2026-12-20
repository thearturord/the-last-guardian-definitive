// SPDX-License-Identifier: GPL-2.0-or-later
// M3, L1 and L2.5: the deferred lighting as passes of our own (native/lighting), tile passes included, without the game, over a cave dataset. deferred DATASET
// 1. the engine's objects, read out of the recorded memory as it was when the G-buffer was drawn -> facts -> plan. Every binding, size, texture, group count and sampler of the plan against
//    what the game bound in that frame, and that it dispatched nothing else of the lighting;
// 2. a burst of consecutive frames in ONE command buffer, under synchronization validation, with the frame planner's barriers: the textures are the game's (two depth targets take turns),
//    the buffers lie to each other as in its memory (what overlaps there overlaps here), and each content comes from the pass that makes it, as a write of this frame with a version: the
//    G-buffer, the mask, the picture of the frame before and the CPU's uploads as copies of what was recorded, the tile lists by our own passes. Nothing is called ready that is not;
// 3. what has to be noticed: each input as zeros, the texels the lighting leaves alone, a barrier or what a frame hands on left out, a producer that is not there;
// 4. what has to be refused.
#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <functional>
#include <memory>
#include <set>
#include <tuple>
#include "render_core/flights.h"
#include "render_core/release_value.h"
#include "render_core/retained.h"
#include "lighting/gpu.h"
#include "lighting/packet.h"
#include "lighting/tiles.h"
#include "lighting/constants.h"
#include "render_gpu/published_buffer.h"
#include "render_gpu/plan_barriers.h"
#include "scene_replay/dispatch.h"
#include "scene_replay/survivors.h"
#include "scene_replay/tile_lists.h"
#include "shots.h"
#include "lighting_live/own.h"
#ifdef TLG_LIBRARY_CASE
lighting::Handoff FromTickets(const lighting::Shot&, const lighting::Deferred&, lighting::Handoff);
dataset::Content& OpenLighting(const char*,const char*,replay::Mapped*&,
                               std::shared_ptr<Core::LightingOwn::Encoder>&);
#endif
static std::shared_ptr<Core::LightingOwn::Encoder> libraryEncoder;
using namespace lighting;
namespace {
#include "access_check.h"
#include "vulkan_trace/lighting_push.h"
/// 1. Everything our plan says against everything the game did
struct Agreed { u64 images{}, buffers{}, groups{}, samplers{}, words{}, constants{}, constants_later{}, tile_constants{}, tile_constants_later{}, unrecorded{}; };
void Compare(const Set& set, const Shot& f, const Deferred& plan, Agreed& a) {
    const std::string where = "frame " + std::to_string(f.n) + " ";
    std::vector<const dataset::Dispatch*> its;
    if (f.clear) its.push_back(f.clear);
    its.push_back(f.cull);
    if (f.populate) its.push_back(f.populate);
    if (connected::Directory() && (!f.clear || !f.populate)) Fail(where + "missing tile stage");
    its.insert(its.end(), f.game.begin(), f.game.end());
    for (std::size_t j=1; j<its.size(); ++j) if (its[j-1]->order >= its[j]->order) Fail(where + "dispatch order");
    std::size_t next = 0;
    for (const Pass& p : plan.passes) {
        const std::string at = where + p.program->name + ": ";
        const dataset::Dispatch* of = f.Of(*p.program);
        if (of == nullptr) { // (said, and judged by what it leaves)
            if (p.program->hash != 0x9c667237 && p.program->hash != 0x63375a84) Fail(at + "the game did not run it");
            else ++a.unrecorded;
            continue;
        }
        if (next >= its.size() || its[next++] != of) { Fail(at + "the game ran them in another order"); continue; }
        const dataset::Dispatch& d = *of;
        const json& w = d.whole;
        if (w["images"].size() != p.program->images.size() || d.bindings.size() != p.program->buffers.size() + (p.program->descriptor_words != 0) || w["samplers"].size() != p.program->samplers.size()) { Fail(at + "another number of bindings"); continue; }
        for (std::size_t k = 0; k < p.program->images.size(); ++k) {
            const Image n = p.program->images[k];
            const json& x = w["images"][k];
            const ImageFact& i = plan.images[At(n)];
            if (x["view"] != i.view || x["texture"] != i.texture || x["written"] != (n == Image::SceneColour)) Fail(at + NameOf(n) + ": we have view " + std::to_string(i.view) + " of " + std::to_string(i.texture) + ", the game " + x["view"].dump() + " of " + x["texture"].dump());
            else if (x["size"] != json{i.width, i.height, i.mips, i.layers} || x["depth"] != i.depth) Fail(at + NameOf(n) + ": we have " + json{i.width, i.height, i.mips, i.layers, i.depth}.dump() + ", the game " + x["size"].dump() + " " + x["depth"].dump());
            else ++a.images;
        }
        for (std::size_t k = 0; k < p.program->buffers.size(); ++k) {
            const Buffer n = p.program->buffers[k];
            const BufferFact& b = plan.buffers[At(n)];
            if (n == Buffer::TileConstants) { // (a block of ours: what counts is what is in it)
                const auto words = set.Bytes(d.bindings[k].piece);
                ++(words.size() == b.bytes && std::memcmp(words.data(), plan.tile_constants.data(), words.size()) == 0 ? a.tile_constants : a.tile_constants_later);
                for (u32 i = 0; i < 44 && words.size() == b.bytes; ++i) if (u32 v{}; std::memcpy(&v, &words[i * 4], 4), v != plan.tile_constants[i]) Fail(at + "word " + std::to_string(i) + " of the constants is " + std::to_string(v) + ", not " + std::to_string(plan.tile_constants[i]));
                continue;
            }
            if (d.bindings[k].address != b.address || d.bindings[k].bytes != b.bytes || d.bindings[k].written != ((p.program->writes >> k & 1) != 0) || b.owner == 0 || b.address < b.base || b.address + b.bytes > b.base + b.whole) Fail(at + NameOf(n) + ": another buffer than the game's");
            else ++a.buffers;
        }
        if (p.program->descriptor_words != 0) {
            const auto ours = DescriptorWords(*p.program, plan);
            const auto words = set.Bytes(d.bindings.back().piece);
            if (d.bindings.back().address != 0 || words.size() != ours.size() * 4) Fail(at + "the block of descriptor words has another size");
            else for (const Word& x : p.program->words) {
                u32 v{};
                if (std::memcpy(&v, &words[x.at * 4u], 4); v != ours[x.at]) Fail(at + NameOf(x.of) + " has " + std::to_string(v) + " elements, not " + std::to_string(ours[x.at]));
                else ++a.words;
            }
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
    if (next != its.size()) Fail(where + "the game dispatched more than we plan");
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
/// 2. A stretch of consecutive frames on the recorded contents
struct Spec {
    std::size_t first{}, count{1};
    Reach reach{Reach::Tiles};
    int image{-1}, buffer{-1};               ///< this one as zeros
    const std::vector<u8>* colour{};         ///< the scene colour starts as this
    bool looks{};                            ///< look at the scene colour behind each pass, and at the tile buffers
    std::array<int, 2> without{-1, -1};      ///< this frame's pass goes without its barriers (`left_out`: how many that were)
    bool handed_on{true};                    ///< a frame knows what the ones before it left on the queue
    int silent{-1};                          ///< this pass of ours does not say what it writes
    std::function<void(Deferred&)> change{}; ///< other storage behind a plan
    std::function<void(Deferred&)> behind{}; ///< the same, and the planner is not told
    bool packet{};
    bool seedTiles{}; // single-frame test with the real contents before the first write
    bool sharedAliasTest{};
    bool omitPrivateBarrier{};
    bool rehearse{};                         ///< record it, and do not give it to the device: for all that is wrong on purpose
    bool show{};                             ///< say what is planned
};
struct Outcome {
    std::vector<std::vector<u8>> colours;    ///< behind each lighting pass, or only behind the last
    std::map<Buffer, std::vector<u8>> tiles;
};
constexpr Buffer TileMade[] = {Buffer::Arguments, Buffer::TileLists, Buffer::TileDepths, Buffer::TileLights, Buffer::TileProbes, Buffer::TileMarks};
constexpr u8 Poison = 0x01; ///< the rubbish that stands where nobody has written: as a count it is 257 and no more (0xcd.. lost the device: every texel went through 52,685 lights)
enum Producer : int { Uploads, GBuffer, MaskPass, Before, LaterDraws, Tiles, Producers, Nobody = -1 }; ///< who makes what we take, in the frame's order
constexpr const char* ProducerNames[] = {"the CPU's uploads (recorded)", "G-buffer and depth (recorded)", "light mask (recorded)", "pre-lighting overlay and prior scene colour (import)", "later depth and material draws (import)", "tile passes (recorded)"};
Producer MadeBy(Image i) {
    switch (i) {
    case Image::Depth: case Image::Surface1: return GBuffer;
    // The full-screen pass has colour writes enabled on both targets. The
    // recorded Surface0 survives here, but the live graph must wait for it.
    case Image::Surface0: return Before;
    case Image::DepthDrawn: case Image::Surface2: case Image::Surface3: return LaterDraws;
    case Image::Mask: return MaskPass;
    case Image::SceneColour: return Before;
    default: return Nobody; // (the level's)
    }
}
bool IsTile(Buffer b) { return std::find(std::begin(TileMade), std::end(TileMade), b) != std::end(TileMade); }
class World {
public:
    World(const Set& set, dataset::Content& c, dataset::Again& again, const std::vector<Shot>& frames, const std::vector<Deferred>& plans) : set_(set), c_(c), again_(again), frames_(frames) {
        gpu_.Make(c.d.device, false);
        for (const auto& m : json::parse(Text(set.about["programs"]["piece"]))) if (m[0].get<std::string>().ends_with("compute")) if (const Program* p = Find(static_cast<u32>(std::stoull(m[1].get<std::string>(), nullptr, 16)))) {
            const auto code = set.Bytes(Set::Of(m[2]));
            std::vector<u32> words(code.size() / 4);
            std::memcpy(words.data(), code.data(), words.size() * 4);
            if (const char* why = gpu_.AddProgram(p->hash, words)) Fail(std::string{p->name} + ": cannot make " + why);
            if (libraryEncoder) if (const char* why=libraryEncoder->Add(p->hash,words)) Fail(why);
            ++programs;
        }
        // the buffers' memory, as it lies in the game: what is near each other there is one buffer here
        std::set<std::pair<u64, u64>> ranges;
        std::map<u64, std::set<std::pair<u64, u64>>> of;
        for (const Deferred& p : plans) for (std::size_t i = 0; i < Buffers; ++i) if (const BufferFact& b = p.buffers[i]; b.base != 0) ranges.insert({b.base, b.base + b.whole}), of[b.owner].insert({b.base, b.base + b.whole});
        for (const auto& [b, e] : ranges) {
            // Match the backend's one device buffer per guest allocation when
            // exercising the real source bridge. Do not separate overlaps.
            if (arenas_.empty() || (libraryEncoder ? b >= arenas_.back().end : b > arenas_.back().end + 65536))
                arenas_.push_back({libraryEncoder ? b : (b & ~u64{255}), e, {}});
            arenas_.back().end = std::max(arenas_.back().end, e);
        }
        owners = of.size(), places = ranges.size(), memories = arenas_.size();
        for (auto i = of.begin(); i != of.end(); ++i) for (auto j = std::next(i); j != of.end(); ++j) overlapping += std::any_of(i->second.begin(), i->second.end(), [&](const auto& x) { return std::any_of(j->second.begin(), j->second.end(), [&](const auto& y) { return x.first < y.second && y.first < x.second; }); });
        for (Arena& a : arenas_) {
            const VkBufferCreateInfo ci = vk::BufferCreateInfo{.size = (a.end - a.begin + 255) & ~u64{255}, .usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eIndirectBuffer | vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eTransferSrc};
            VmaAllocationCreateInfo how{};
            how.usage = VMA_MEMORY_USAGE_AUTO;
            VkBuffer b{};
            VmaAllocation kept{};
            if (vmaCreateBuffer(c.d.vma, &ci, &how, &b, &kept, nullptr) != VK_SUCCESS) std::puts("FAIL no memory for a buffer"), std::exit(1);
            a.buffer = b;
        }
    }
    /// What each frame left; empty: refused, and `refusal` says why
    std::vector<Outcome> Run(const Spec& q) {
        refusal.clear();
        struct CopyIn { u64 from{}, bytes{}; vk::Buffer buffer; u64 to{}; vk::Image image; const json* picture{}; std::vector<u8> frozen{}; };
        struct CopyOut { vk::Buffer buffer; u64 from{}, bytes{}, to{}; vk::Image image; const json* picture{}; std::size_t frame{}; int tile{-1}; };
        struct Made {
            std::weak_ptr<const TilePacket> tiles;
            std::shared_ptr<Schedule> schedule;
            vk::Image sceneColour; std::weak_ptr<const Packet> packet; Deferred plan; Bindings b; std::vector<render::PassDecl> decls; render::FramePlan planned; std::vector<std::vector<CopyIn>> in; std::map<u32, std::vector<CopyOut>> out; std::map<render::Key, render::gpu::Home> homes; u32 first_own{}; std::vector<int> own; };
        std::vector<Made> made(q.count);
        std::vector<u8> staged;
        std::vector<CopyIn> ahead;
        using Blocks = std::vector<std::unique_ptr<render::gpu::HostBuffer>>;
        auto retained = std::make_shared<Blocks>();
        std::weak_ptr<Blocks> probe = retained;
        auto& blocks = *retained;
        u64 back = 0;
        const auto stage = [&](const std::vector<u8>& bytes) { const u64 at = (staged.size() + 255) & ~std::size_t{255}; staged.resize(at), staged.insert(staged.end(), bytes.begin(), bytes.end()); return at; };
        const auto block = [&](const void* p, u64 bytes) {
            blocks.push_back(std::make_unique<render::gpu::HostBuffer>());
            if (!blocks.back()->Make(c_.d.vma, bytes, render::gpu::HostBuffer::For::Shaders)) std::puts("FAIL no memory for a block"), std::exit(1);
            std::memcpy(blocks.back()->As<u8>(), p, bytes);
            return render::gpu::BufferBinding{blocks.back()->Handle(), 0, bytes};
        };
        render::Imports imports;
        render::Carried carried;
        render::Flights flights;
        std::vector<render::Flights::Going> going;
        std::vector<render::Backing> checked;
        const bool isolate = !q.packet && !q.sharedAliasTest && std::getenv("TLG_TEST_PRIVATE_LIGHTING") != nullptr;
        std::vector<std::weak_ptr<const render::Backing>> versions;
        std::vector<render::Backing> privateRanges;
        const bool audit = isolate && q.looks && !q.rehearse &&
            !q.change && !q.behind && q.buffer<0 && q.image<0 &&
            frames_[q.first].clear && frames_[q.first].populate;
        std::vector<pushed::Capture> traces(audit ? q.count : 0);
        const auto try_claim = [&](const render::Backing& b, render::Flights::For mode, bool allow) {
            const bool got = flights.Claim(b.allocation, b.base, b.base+b.bytes, mode).has_value();
            if (got != allow) Fail("lease check on allocation " + std::to_string(b.allocation));
            ++lease_checks;
        };
        std::map<u64, u64> stood; ///< a texture's contents in the frame before
        std::array<u64, Buffers> stood_buffers{};
        for (std::size_t k = 0; k < q.count; ++k) {
            const Shot& f = frames_[q.first + k];
            Made& m = made[k];
            auto answer = Plan(f.facts, q.reach);
            if (!render::ok(answer)) return refusal = std::get<render::Refusal>(answer).detail, std::vector<Outcome>{};
            m.plan = std::get<Deferred>(answer);
            if (q.change) q.change(m.plan);
            const u64 mark = flights.Mark();
            // who makes what in this frame: the recorded producers in front, our own passes behind them
            m.first_own = Producers;
            const auto own = [&](Buffer b) { for (u32 p = 0; p < m.plan.passes.size(); ++p) { const Program& g = *m.plan.passes[p].program; for (std::size_t i = 0; i < g.buffers.size(); ++i) if (g.buffers[i] == b && (g.writes >> i & 1) != 0) return static_cast<int>(Producers + p); } return static_cast<int>(Nobody); };
            m.decls.resize(Producers), m.in.resize(Producers);
            for (int i = 0; i < Producers; ++i) m.decls[i].name = ProducerNames[i];
            render::ResourceTable table{f.facts.stamp};
            struct Fill { int by; std::vector<u8> bytes; const json* picture; };
            std::map<Image, Fill> images;
            std::map<Buffer, Fill> buffers;
            const auto image = [&](Image i) -> render::Imports::Content {
                const json* x = Recorded(f, i);
                if (x == nullptr) return {};
                const bool zero = static_cast<int>(At(i)) == q.image, given = i == Image::SceneColour && q.colour != nullptr;
                const Producer by = MadeBy(i);
                u64 token = Token((*x)["before"].get<std::string>() + (zero ? "zeros" : given ? "given" : ""));
                u64& was = stood[(*x)["texture"]];
                if (by == Nobody) {
                    if (was != 0 && was != token) Fail("frame " + std::to_string(f.n) + ": " + NameOf(i) + " is not what it was, and nobody is known to write it");
                    return was = token, render::Imports::Content{.token = token};
                }
                auto bytes = given ? *q.colour : set_.Bytes(Set::Of((*x)["before"]));
                // Only unchanged producer roles can come straight from the private replay.
                // Later draws own the other material surfaces and the modified depth.
                if (connected::Directory()) {
                    const char* role = i==Image::Mask ? "mask" : i==Image::Depth ? "depth" :
                                       i==Image::Surface0 || i==Image::Surface1 ? "surface" : nullptr;
                    // The early depth copy has a different identity. Its source is
                    // the geometry target before the intervening stencil writes.
                    const Image source = i == Image::Depth ? Image::DepthDrawn : i;
                    if (role) bytes = connected::Read(f.n, role, f.facts.images[At(source)].texture, bytes.size());
                }
                if (zero) std::fill(bytes.begin(), bytes.end(), u8{0});
                if (connected::Directory()) token = Token(std::string{bytes.begin(), bytes.end()});
                images[i] = {by, std::move(bytes), x};
                return was = token, render::Imports::Content{.token = token, .pending = true, .writer = static_cast<u32>(by) + 1};
            };
            const auto buffer = [&](Buffer b) -> render::Imports::Content {
                if (const int by = own(b); by != Nobody) return {.token = (f.n + 1) << 8 | At(b), .pending = true, .writer = static_cast<u32>(by) + 1};
                std::vector<u8> bytes = Contents(f, b);
                if (bytes.empty()) return {};
                if (static_cast<int>(At(b)) == q.buffer) std::fill(bytes.begin(), bytes.end(), u8{0});
                const u64 token = Token(std::string{bytes.begin(), bytes.end()}), place = m.plan.buffers[At(b)].address;
                u64& was = stood_buffers[At(b)];
                const u64 now = token ^ place * 0x9e3779b97f4a7c15ull;
                // A transfer can rewrite identical bytes. Keep repeated table uploads
                // and private constant updates visible to the barrier planner.
                const bool tableCopy = (isolate && b == Buffer::Spots) || b == Buffer::Lights || b == Buffer::Probes ||
                                       b == Buffer::MoreProbes || b == Buffer::Table;
                const bool perFrame = tableCopy || b == Buffer::ViewConstants || b == Buffer::LightConstants;
                const bool same = !perFrame && was == now;
                was = now;
                if (IsTile(b)) return buffers[b] = {Tiles, std::move(bytes), nullptr}, render::Imports::Content{.token = token, .pending = true, .writer = Tiles + 1};
                if (same) return {.token = token};
                if (k == 0 && !perFrame) return buffers[b] = {Nobody, std::move(bytes), nullptr}, render::Imports::Content{.token = token}; // (written before this stretch)
                ++uploads[b];
                return buffers[b] = {Uploads, std::move(bytes), nullptr}, render::Imports::Content{.token = token, .pending = true, .writer = Uploads + 1};
            };
            const auto imported = Import(m.plan, imports, table, image, buffer);
            if (!render::ok(imported)) return refusal = std::get<render::Refusal>(imported).detail, std::vector<Outcome>{};
            const Names names = std::get<Names>(imported);
            if (q.behind) q.behind(m.plan);
            for (std::size_t i = 0; i < Images; ++i) if (names.images[i].valid()) if (const json* x = Recorded(f, static_cast<Image>(i))) {
                const auto binding = Picture(*x, static_cast<int>(i) == q.image);
                m.b.images[i] = binding.view;
                m.homes[names.images[i]] = {.image = binding.image, .aspect = (*x)["format"] == static_cast<u32>(vk::Format::eD32SfloatS8Uint) ? vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil : vk::ImageAspectFlags{vk::ImageAspectFlagBits::eColor}};
                if (const auto fill = images.find(static_cast<Image>(i)); fill != images.end()) {
                    m.decls[fill->second.by].uses.push_back({names.images[i], render::Stage::Copy, true});
                    m.in[fill->second.by].push_back({.from = stage(fill->second.bytes), .image = binding.image, .picture = x});
                }
            }
            for (std::size_t i = 0; i < Buffers; ++i) if (names.buffers[i].valid()) {
                const BufferFact& b = m.plan.buffers[i];
                if (static_cast<Buffer>(i) == Buffer::TileConstants) {
                    std::array<u32, 44> words = m.plan.tile_constants;
                    if (static_cast<int>(i) == q.buffer) words.fill(0);
                    m.b.buffers[i] = block(words.data(), sizeof words), m.homes[names.buffers[i]] = {.buffer = m.b.buffers[i].buffer};
                    continue;
                }
                const auto a = std::find_if(arenas_.begin(), arenas_.end(), [&](const Arena& x) { return b.base >= x.begin && b.base + b.whole <= x.end; });
                if (a == arenas_.end()) return refusal = "a buffer outside all memory", std::vector<Outcome>{};
                m.b.buffers[i] = {a->buffer, b.address - a->begin, b.bytes}, m.homes[names.buffers[i]] = {.buffer = a->buffer, .offset = b.base - a->begin};
                if (q.seedTiles && IsTile(Buffer(i))) {
                    if (q.count!=1 || !f.clear || !f.populate || !f.cull)
                        return refusal="incomplete tile reference", std::vector<Outcome>{};
                    const auto* src=i==At(Buffer::Arguments) ? f.clear :
                                    i==At(Buffer::TileDepths) || i==At(Buffer::TileLists) ? f.cull : f.populate;
                    auto roles=Find(static_cast<u32>(std::stoull(src->program,nullptr,16)))->buffers;
                    auto slot=std::find(roles.begin(),roles.end(),Buffer(i))-roles.begin();
                    if (std::size_t(slot)>=roles.size() || !src->bindings.at(slot).written)
                        return refusal="missing tile writer", std::vector<Outcome>{};
                    auto prior=set_.Bytes(Set::Of(src->whole.at("written_before").at(slot)));
                    if (prior.size()!=b.bytes) return refusal="bad tile entry size", std::vector<Outcome>{};
                    ahead.push_back({stage(prior),b.bytes,a->buffer,b.address-a->begin});
                }
                if (const auto fill = buffers.find(static_cast<Buffer>(i)); fill != buffers.end()) {
                    const Buffer blockId = static_cast<Buffer>(i);
                    if ((isolate && blockId == Buffer::Spots) || blockId == Buffer::ViewConstants || blockId == Buffer::LightConstants ||
                        blockId == Buffer::Lights || blockId == Buffer::Probes ||
                        blockId == Buffer::MoreProbes || blockId == Buffer::Table) {
                        if (fill->second.by != Uploads || !ConstantCopy::Valid(blockId, m.b.buffers[i], fill->second.bytes))
                            return refusal = "invalid private constant destination", std::vector<Outcome>{};
                        m.decls[Uploads].uses.push_back({names.buffers[i], render::Stage::Copy, true, names.parts[i]});
                        m.in[Uploads].push_back({.bytes = b.bytes, .buffer = a->buffer, .to = b.address-a->begin,
                                                .frozen = std::move(fill->second.bytes)});
                        continue;
                    }
                    const CopyIn in{.from = stage(fill->second.bytes), .bytes = fill->second.bytes.size(), .buffer = a->buffer, .to = b.address - a->begin};
                    if (fill->second.by == Nobody) { ahead.push_back(in); continue; }
                    m.decls[fill->second.by].uses.push_back({names.buffers[i], render::Stage::Copy, true, names.parts[i]});
                    m.in[fill->second.by].push_back(in);
                }
            }
            for (const Pass& p : m.plan.passes) {
                if (p.program->samplers.size() != 0) if (const auto* d = f.Of(*p.program)) for (std::size_t i = 0; i < p.program->samplers.size(); ++i) m.b.samplers[p.program->samplers[i]] = again_.SamplerOf(d->whole["samplers"][i]);
                if (p.program->descriptor_words != 0) { const auto w = DescriptorWords(*p.program, m.plan); m.b.words[p.program->hash] = block(w.data(), w.size() * 4); }
            }
            std::string why;
            if (!gpu_.Resolves(m.plan, m.b, why)) return refusal = "does not resolve: " + why, std::vector<Outcome>{};
            // our passes, and the looks
            m.own.assign(Producers, -1);
            auto ours = Declare(m.plan, names);
            if (q.reach==Reach::Tiles && q.looks && !q.rehearse && !q.change && !q.behind &&
                q.buffer<0 && q.image<0 && f.clear && f.populate) {
                if (ours.size()!=6) Fail("unexpected tile and lighting pass count");
                // Emit only the planned writes. The independent capture resolves
                // guest addresses from the actual dispatch and transfer ranges.
                if (std::getenv("TLG_TEST_TABLE_WRITES")) {
                    // Inspect the declarations actually passed to the planner.
                    // The trace judge derives last potential writers from attachment
                    // history, independently of MadeBy and pixel equality.
                    constexpr Image roles[]{Image::Surface0, Image::Depth, Image::Surface1,
                        Image::Surface2, Image::Surface3, Image::SceneColour, Image::Mask, Image::DepthDrawn};
                    constexpr const char* owner[]{"uploads", "geometry", "mask", "overlay", "later", "tiles"};
                    static_assert(std::size(owner) == Producers);
                    for (std::size_t role=0; role<std::size(roles); ++role) {
                        const auto key = names.images[At(roles[role])];
                        if (!key.valid()) { Fail("absent camera image"); continue; }
                        for (int by=0; by<Producers; ++by) for (const auto& use : m.decls[by].uses) {
                            if (use.resource != key) continue;
                            if (!use.write || use.stage != render::Stage::Copy) Fail("unexpected import access");
                            std::printf("image-writer %zu %zu %s\n", q.first+k, role, owner[by]);
                        }
                    }
                    for (const auto& use : m.decls[Uploads].uses) {
                        // This line reports original host transfers only. The spot table
                        // comes from the device and has no corresponding host upload.
                        if (use.resource == names.buffers[At(Buffer::Spots)] ||
                            use.resource == names.buffers[At(Buffer::ViewConstants)] ||
                            use.resource == names.buffers[At(Buffer::LightConstants)]) continue;
                        const auto* r = table.Find(use.resource);
                        if (!r || !r->lease || use.stage != render::Stage::Copy || !use.write) {
                            Fail("invalid table producer");
                            continue;
                        }
                        const auto& home = *r->lease;
                        const u64 end = use.part.end == ~0ull ? home.bytes : use.part.end;
                        std::printf("table-write %zu %llu %llu\n", q.first+k,
                                    (unsigned long long)(home.base+use.part.begin),
                                    (unsigned long long)(end-use.part.begin));
                    }
                }
                for (std::size_t j=0; j<std::min<std::size_t>(6,ours.size()); ++j) {
                    const auto actual=access_check::Observed(f,j);
                    if (access_check::Declared(ours[j],table)!=actual)
                        Fail("frame "+std::to_string(f.n)+" declared ranges vs capture: "+ours[j].name);
                    for (auto& use : ours[j].uses) {
                        ++accesses;
                        use.write=!use.write;
                        if (access_check::Declared(ours[j],table)==actual) Fail("a reversed access slipped through");
                        use.write=!use.write;
                    }
                }
            }
            const auto look = [&](std::vector<CopyOut> what, const std::vector<render::Key>& keys) {
                render::PassDecl d{.name = "a look"};
                for (const auto& key : keys) d.uses.push_back({key, render::Stage::Copy, false});
                m.out[static_cast<u32>(m.decls.size())] = std::move(what), m.decls.push_back(std::move(d)), m.own.push_back(-1);
            };
            for (u32 p = 0; p < ours.size(); ++p) {
                if (static_cast<int>(p) == q.silent) std::erase_if(ours[p].uses, [](const render::PassUse& u) { return u.write; });
                m.own.push_back(static_cast<int>(p)), m.decls.push_back(std::move(ours[p]));
            }
            // (looks in between would be passes of their own and move our numbers: they are put in behind)
            if (q.looks) {
                std::vector<render::PassDecl> decls(m.decls.begin(), m.decls.begin() + Producers), kept(m.decls.begin() + Producers, m.decls.end());
                m.decls = decls, m.own.assign(Producers, -1);
                std::vector<u32> at;
                std::vector<std::pair<CopyOut, render::Key>> colour;
                for (u32 p = 0; p < kept.size(); ++p) {
                    at.push_back(static_cast<u32>(m.decls.size())), m.decls.push_back(kept[p]), m.own.push_back(static_cast<int>(p));
                    if (p + 3 < kept.size()) continue;
                    const json& x = *Recorded(f, Image::SceneColour);
                    const render::Key key = names.images[At(Image::SceneColour)];
                    look({CopyOut{.bytes = dataset::Again::Bytes(x), .to = back, .image = m.homes.at(key).image, .picture = &x, .frame = k}}, {key});
                    back += (dataset::Again::Bytes(x) + 255) & ~u64{255};
                }
                std::vector<CopyOut> tiles;
                std::vector<render::Key> keys;
                for (const Buffer b : TileMade) if (names.buffers[At(b)].valid()) {
                    const auto& x = m.b.buffers[At(b)];
                    tiles.push_back({.buffer = x.buffer, .from = x.offset, .bytes = x.bytes, .to = back, .frame = k, .tile = static_cast<int>(At(b))}), keys.push_back(names.buffers[At(b)]);
                    back += (x.bytes + 255) & ~u64{255};
                }
                look(std::move(tiles), keys);
                // a writer is named by its place in the list: the looks moved ours
                for (const Buffer b : TileMade) if (const int by = own(b); by != Nobody) if (const render::ResourceState* s = table.Find(names.buffers[At(b)])) { auto t = *s; t.writer = at[static_cast<std::size_t>(by - Producers)] + 1, table.Set(t); }
            } else {
                const json& x = *Recorded(f, Image::SceneColour);
                const render::Key key = names.images[At(Image::SceneColour)];
                look({CopyOut{.bytes = dataset::Again::Bytes(x), .to = back, .image = m.homes.at(key).image, .picture = &x, .frame = k}}, {key});
                back += (dataset::Again::Bytes(x) + 255) & ~u64{255};
            }
            // The comparison above checks original guest ranges before remapping.
            // Keep each complete upload as a graph producer, then make its
            // destination, every descriptor and the barriers use the same lease.
            if (isolate) {
                // Refuse an inconsistent source plan before remapping. Splitting
                // destinations must not conceal a read/write alias in one pass.
                auto sourcePlan=render::PlanFrame(m.decls,table,{},{});
                if (!render::ok(sourcePlan))
                    return refusal="source contract: "+std::get<render::Refusal>(sourcePlan).detail,
                           std::vector<Outcome>{};
                for (auto role : {Buffer::ViewConstants,Buffer::LightConstants,Buffer::Lights,
                                  Buffer::Probes,Buffer::MoreProbes,Buffer::Table,Buffer::Spots}) {
                    const auto i=At(role);
                    const auto key=names.buffers[i];
                    if (!key.valid()) continue;
                    auto& bound=m.b.buffers[i];
                    const auto* original=table.Find(key);
                    if (!original || original->writer!=Uploads+1 || !bound.bytes)
                        return refusal="missing private upload source",std::vector<Outcome>{};
                    const auto copy=render::gpu::PublishedBuffer::Destination(c_.d.vma,table.Stamp(),
                        key,original->content,1+k*Buffers+i,bound.bytes,Uploads+1);
                    if (!copy.state.lease) return refusal="private allocation failed",std::vector<Outcome>{};
                    unsigned writes=0,reads=0,transfers=0;
                    for (auto& x : m.in[Uploads]) {
                        if (x.buffer!=bound.buffer || x.to!=bound.offset || x.bytes!=bound.bytes) continue;
                        if (!ConstantCopy::Valid(role,copy.binding,x.frozen))
                            return refusal="invalid private source",std::vector<Outcome>{};
                        x.buffer=copy.binding.buffer;
                        x.to=0;
                        ++transfers;
                    }
                    for (auto& pass:m.decls) for (auto& use:pass.uses) if (use.resource==key) {
                        if (!(use.part==names.parts[i]) || (use.write && &pass!=&m.decls[Uploads]))
                            return refusal="unexpected private access",std::vector<Outcome>{};
                        use.part={0,bound.bytes};
                        if (use.write) ++writes; else ++reads;
                    }
                    if (writes!=1 || !reads || transfers!=1)
                        return refusal="ambiguous private transfer",std::vector<Outcome>{};
                    if (audit && !traces[k].versions.emplace(static_cast<VkBuffer>(copy.binding.buffer),
                            pushed::Version{m.plan.buffers[i].address,bound.bytes}).second)
                        Fail("duplicate private handle");
                    bound=copy.binding;
                    m.homes[key]={.buffer=bound.buffer};
                    table.Set(copy.state);
                    versions.push_back(copy.state.lease);
                    privateRanges.push_back(*copy.state.lease);
                }
                if (!gpu_.Resolves(m.plan,m.b,why))
                    return refusal="private binding: "+why,std::vector<Outcome>{};
            }
            auto planned = render::PlanFrame(m.decls, table, {}, q.handed_on ? carried : render::Carried{});
            if (!render::ok(planned)) return refusal = std::get<render::Refusal>(planned).detail, std::vector<Outcome>{};
            m.planned = std::move(std::get<render::FramePlan>(planned)), carried = m.planned.after;
            barriers = 0;
            for (const auto& s : m.planned.steps) if (const int p = m.own[s.pass]; p >= 0) barriers += static_cast<u32>(s.before.size());
            // the frame holds its storage from here to the end of its work on the device
            // The scene-colour write belongs to every lighting submission.
            // Retain the block pool for all consumers, including the last one.
            if (!render::Retain(table, names.images[At(Image::SceneColour)], retained))
                return refusal = "missing scene colour lifetime", std::vector<Outcome>{};
            if (q.seedTiles) {
                Handoff input{.stamp=f.facts.stamp,.pins=retained,.bound=m.b};
                Versions v;
                for (std::size_t i=0;i<Images;++i) if (auto key=names.images[i];key.valid()) {
                    input.images[i]=m.homes.at(key);
                    v.images[i].token=input.imageVersions[i]=table.Find(key)->content;
                }
                for (std::size_t i=0;i<Buffers;++i) if (auto key=names.buffers[i];key.valid())
                    v.buffers[i].token=input.bufferVersions[i]=table.Find(key)->content;
                for (auto& s:v.shadows) s.token=f.n+1;
                auto mask=Plan(f.mask);
                if (!ok(mask)) return refusal="missing mask plan",std::vector<Outcome>{};
                auto joined=Connect(std::get<Mask>(mask),m.plan,v);
                if (!ok(joined)) return refusal=std::get<Refusal>(joined).detail,std::vector<Outcome>{};
                m.schedule=std::make_shared<Schedule>(std::move(std::get<Chain>(joined)));
                for (u32 j=0;j<Chain::Clear;++j)
                    if (!m.schedule->Begin(Chain::Step(j))) return refusal="unordered camera",std::vector<Outcome>{};
                auto invalid=input;
                invalid.pins={};
                if (TilePacket::Prepare(c_.d.vma,gpu_,m.plan,std::move(invalid),why)) Fail("lost pin accepted");
                invalid=input;
                invalid.bufferVersions[At(Buffer::TileMarks)]=0;
                if (TilePacket::Prepare(c_.d.vma,gpu_,m.plan,std::move(invalid),why)) Fail("lost mark storage accepted");
                auto tiles=TilePacket::Prepare(c_.d.vma,gpu_,m.plan,std::move(input),why);
                if (!tiles || !render::Retain(table,names.buffers[At(Buffer::TileMarks)],tiles))
                    return refusal="retain tile packet: "+why,std::vector<Outcome>{};
                m.tiles=tiles;
            }
            if (q.packet) {
                m.sceneColour=m.homes.at(names.images[At(Image::SceneColour)]).image;
                Handoff input{.stamp=f.facts.stamp,.pins=retained,.bound=m.b};
                for (std::size_t i=0;i<Images;++i) if (auto key=names.images[i];key.valid()) {
                    input.images[i]=m.homes.at(key);
                    input.imageVersions[i]=table.Find(key)->content;
                }
                for (std::size_t i=0;i<Buffers;++i) if (auto key=names.buffers[i];key.valid())
                    input.bufferVersions[i]=table.Find(key)->content;
                for (std::size_t i=0;i<2;++i) input.constants[i]=Contents(f,static_cast<Buffer>(i));
#ifdef TLG_LIBRARY_CASE
                if (libraryEncoder) {
                    input=FromTickets(f,m.plan,std::move(input));
                    if (!input.pins) return refusal="unsealed captured device tickets",std::vector<Outcome>{};
                }
#endif
                const auto prepare=[&](Handoff h,std::string& reason) {
                    if (libraryEncoder) return libraryEncoder->Prepare(f.facts,std::move(h),reason);
                    return Packet::Prepare(c_.d.vma,gpu_,f.facts,std::move(h),reason);
                };
                if (!k) {
                    const auto rejected=[&](auto change) {
                        auto broken=input;
                        change(broken);
                        std::string reason;
                        if (prepare(std::move(broken),reason) || reason.empty())
                            Fail("lighting packet accepted invalid handoff");
                    };
                    rejected([](auto& h){h.pins.reset();});
                    rejected([](auto& h){++h.stamp.load;});
                    rejected([](auto& h){++h.stamp.material;});
                    rejected([](auto& h){h.imageVersions[At(Image::SceneColour)]=0;});
                    rejected([](auto& h){h.images[At(Image::Mask)]=h.images[At(Image::SceneColour)];});
                    rejected([](auto& h){h.bufferVersions[At(Buffer::Spots)]=0;});
                    rejected([](auto& h){h.bound.buffers[At(Buffer::Arguments)].bytes=12;});
                    rejected([](auto& h){h.constants[0].pop_back();});
                }
                auto packet=prepare(std::move(input),why);
                if (!packet || !render::Retain(table,names.images[At(Image::SceneColour)],packet))
                    return refusal="packet: "+why,std::vector<Outcome>{};
                m.packet=packet;
            }
            const auto held = flights.Hold(m.decls, table, mark);
            if (q.looks && !q.rehearse) {
                std::set<render::Key> seen;
                for (const auto& pass : m.decls) for (const auto& use : pass.uses) {
                    if (!seen.insert(use.resource).second) continue;
                    const auto* r = table.Find(use.resource);
                    if (!r || !r->lease || !r->lease->bytes) { Fail("declared use without a lease"); continue; }
                    checked.push_back(*r->lease);
                    try_claim(checked.back(), render::Flights::For::Giving, false);
                    ++(r->image ? lease_images : lease_buffers);
                }
            }
            auto reserved = flights.Reserve(held, table);
            if (!render::ok(reserved)) return refusal = "the lifetime of its storage: " + std::get<render::Refusal>(reserved).detail, std::vector<Outcome>{};
            going.push_back(std::move(std::get<render::Flights::Going>(reserved)));
        }
        // From here the reservation alone must keep the actual Vulkan
        // descriptor words and private tile blocks alive. No test-side owner.
        retained.reset();
        if (probe.expired()) std::puts("FAIL private buffers lost before recording"), std::exit(1);
        render::gpu::HostBuffer in, out;
        if (staged.empty() || !in.Make(c_.d.vma, staged.size(), render::gpu::HostBuffer::For::Writing) || !out.Make(c_.d.vma, back, render::gpu::HostBuffer::For::Reading)) std::puts("FAIL no memory for copies"), std::exit(1);
        std::memcpy(in.As<u8>(), staged.data(), staged.size());
        const auto copy = [&](vk::CommandBuffer cb, const CopyIn& x) {
            if (!x.frozen.empty()) {
                auto source = x.frozen;
                ConstantCopy::Record(cb, {x.buffer, x.to, x.bytes}, source);
                // Replace the CPU version before submission. The full image
                // comparison must still see the published values.
                for (volatile u8& byte : source) byte = 0xa5;
                if (x.bytes==32768) ++privateSpots;
                else if (x.bytes >= 16384) ++privateTables;
                else ++frozen;
            } else if (x.image) cb.copyBufferToImage(in.Handle(), x.image, vk::ImageLayout::eGeneral, dataset::Again::Regions(*x.picture, x.from));
            else { const vk::BufferCopy r{x.from, x.to, x.bytes}; cb.copyBuffer(in.Handle(), x.buffer, r); }
        };
        if (q.show) for (const Made& m : made) for (const auto& step : m.planned.steps) {
            std::printf("  %-40s", m.decls[step.pass].name.c_str());
            for (const auto& x : step.before) { std::string what = "memory"; for (const auto& [key, home] : m.homes) if (key == x.resource) what = home.image ? "image" : "buffer+" + std::to_string(home.offset); std::printf(" [%u %s %llx..%llx %x->%x]", x.resource.index, what.c_str(), static_cast<unsigned long long>(x.part.begin), static_cast<unsigned long long>(x.part.end), x.from, x.to); }
            std::puts("");
        }
        if (!q.rehearse) c_.d.Run([&](vk::CommandBuffer cb) { // what was there before: rubbish, but for what nobody writes in this stretch
            headless::Device::Everything(cb);
            for (const Arena& a : arenas_) cb.fillBuffer(a.buffer, 0, VK_WHOLE_SIZE, Poison * 0x01010101u);
            headless::Device::Everything(cb);
            std::set<u64> counts; // (group counts are zeros instead)
            for (const Made& m : made) if (const auto& x = m.b.buffers[At(Buffer::Arguments)]; x.buffer && counts.insert(x.offset).second) cb.fillBuffer(x.buffer, x.offset, x.bytes, 0);
            headless::Device::Everything(cb);
            for (const CopyIn& x : ahead) copy(cb, x);
            headless::Device::Everything(cb);
        });
        const auto all = [&](vk::CommandBuffer cb) {
            for (std::size_t k = 0; k < made.size(); ++k) {
                const Made& m = made[k];
                pushed::Scope scope{audit ? &traces[k] : nullptr};
                for (const auto& step : m.planned.steps) {
                    if (q.packet && m.own[step.pass]>=0) {
                        if (!m.own[step.pass]) {
                            auto packet=m.packet.lock();
                            if (!packet) Fail("lighting packet lost before recording");
                            else if (libraryEncoder) {
                                libraryEncoder->Record(cb,*packet);
                                ++packetChecks;
                                if (q.first+k==0 && std::getenv("CORRUPT")) {
                                    headless::Device::Everything(cb);
                                    cb.clearColorImage(m.sceneColour,
                                        vk::ImageLayout::eGeneral,vk::ClearColorValue{},
                                        vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor,0,1,0,1});
                                    headless::Device::Everything(cb);
                                }
                            } else {
                                pushed::Capture observed;
                                observed.packet=true;
                                {
                                    pushed::Scope watch(&observed);
                                    packet->Record(cb,gpu_);
                                }
                                const auto accepts=[&] {
                                    return pushed::Ordered(observed,frames_[q.first+k],m.plan,m.b,
                                                           packet->DescriptorBlock(),again_);
                                };
                                if (!accepts()) Fail("packet source, dispatch or consumer binding");
                                else {
                                    for (auto& x:observed.moves) {
                                        x.region.srcOffset^=4;
                                        if (accepts()) Fail("shifted packet copy passed");
                                        x.region.srcOffset^=4;
                                    }
                                    for (auto& [dst,v]:observed.versions) {
                                        v.data.back()^=1;
                                        if (accepts()) Fail("incorrect packet update passed");
                                        v.data.back()^=1;
                                    }
                                    std::swap(observed.moves[2].dst,observed.moves[3].dst);
                                    if (accepts()) Fail("exchanged packet destinations passed");
                                    ++packetChecks;
                                }
                            }
                        }
                        continue;
                    }
                    render::gpu::BarrierBatch batch;
                    for (const auto& x : step.before) {
                        if (q.rehearse && q.omitPrivateBarrier && !x.image &&
                            m.homes.at(x.resource).buffer==m.b.buffers[At(Buffer::Table)].buffer) {
                            ++left_out;
                            continue;
                        }
                        batch.Add(x, [&](const render::Key& key) { return m.homes.at(key); });
                    }
                    if (static_cast<int>(k) != q.without[0] || static_cast<int>(step.pass) != q.without[1]) batch.Record(cb);
                    else left_out = step.before.size();
                    if (step.pass < Producers) for (const CopyIn& x : m.in[step.pass]) copy(cb, x);
                    else if (const auto o = m.out.find(step.pass); o != m.out.end()) for (const CopyOut& x : o->second) {
                        if (x.image) cb.copyImageToBuffer(x.image, vk::ImageLayout::eGeneral, out.Handle(), dataset::Again::Regions(*x.picture, x.to));
                        else { const vk::BufferCopy r{x.from, x.to, x.bytes}; cb.copyBuffer(x.buffer, out.Handle(), r); }
                    } else if (q.seedTiles) {
                        auto index=static_cast<u32>(m.own[step.pass]);
                        const auto node=Chain::Step(Chain::Clear+index);
                        if (!m.schedule->Begin(node)) Fail("missing prerequisite on GPU");
                        m.schedule->Sync(cb,node);
                        if (index<3) {
                            auto tiles=m.tiles.lock();
                            if (!tiles) { Fail("tile packet released before recording"); return; }
                            if (audit) traces[k].tileCopies=true;
                            tiles->Record(cb,gpu_,index);
                            if (audit) traces[k].tileCopies=false;
                        }
                        else gpu_.Encode(cb,m.plan.passes.at(index),m.b);
                    } else gpu_.Encode(cb, m.plan.passes[static_cast<std::size_t>(m.own[step.pass])], m.b);
                }
            }
            if (audit && q.seedTiles) {
                // Check the actual command operands, then follow each copy
                // back to the original binding for the independent judge.
                auto& trace=traces.at(0);
                const auto& m=made.at(0);
                auto tiles=m.tiles.lock();
                if (!tiles || trace.moves.size()!=4 || trace.pushes.size()!=6) {
                    Fail("incomplete tile command observation"); return;
                }
                std::set<VkBuffer> targets;
                for (auto& move:trace.moves) {
                    if (!targets.insert(move.dst).second || move.region.dstOffset ||
                        trace.versions.contains(move.dst) || !trace.versions.contains(move.src)) {
                        Fail("invalid table copy"); continue;
                    }
                    unsigned hits=0;
                    for (auto& [slot,b]:trace.pushes.at(2)) if (b.buffer==move.dst) {
                        if (b.offset || b.range!=move.region.size) Fail("tile copy length");
                        b.buffer=move.src; b.offset=move.region.srcOffset; ++hits;
                    }
                    if (hits!=1) Fail("unconsumed tile copy");
                }
                const auto check=[&](unsigned j,unsigned slot,unsigned host,const auto& bytes,const auto& outer) {
                    const auto& src=tiles->Published(host);
                    auto& b=trace.pushes.at(j).at(slot);
                    if (src.Bytes()!=bytes.size()*4 || b.range!=src.Bytes() || b.offset ||
                        b.buffer!=static_cast<VkBuffer>(src.Handle()) ||
                        std::memcmp(src.As<u8>(),bytes.data(),src.Bytes())) Fail("wrong tile words");
                    b={static_cast<VkBuffer>(outer.buffer),outer.offset,outer.bytes};
                };
                for (unsigned j:{1u,2u}) {
                    check(j,j==1?2:0,0,m.plan.tile_constants,m.b.buffers[At(Buffer::TileConstants)]);
                    const auto& spec=*m.plan.passes[j].program;
                    check(j,spec.buffers.size(),j,DescriptorWords(spec,m.plan),m.b.words.at(spec.hash));
                }
            }
            headless::Device::Everything(cb);
        };
        const auto submitted = [&] {
            // A whole burst shares one submission, including the last frame.
            for (auto& ticket : going) render::AtRelease(std::move(ticket), render::Lane::Graphics)(1);
            going.clear();
            for (const Made& m : made) for (const Buffer b : {Buffer::Lights, Buffer::ViewConstants, Buffer::TileLights}) if (!isolate || b==Buffer::TileLights) ++claims, refused_claims += !flights.Claim(render::ResourceNames::Memory, m.plan.buffers[At(b)].address, m.plan.buffers[At(b)].address + 16);
            for (const Made& m : made) for (const Image i : {Image::SceneColour, Image::Depth}) ++claims, refused_claims += !flights.Claim(1ull << 63 | m.plan.images[At(i)].texture, 0, 1);
        };
        if (q.rehearse) {
            c_.d.Rehearse(all);
            submitted(); // synthetic completion for deliberate broken plans only
        } else {
            // Exercise the outstanding lifetime after queue acceptance, not
            // during recording. Do not rely on an idle device to retire it.
            auto& d = c_.d;
            const auto cb = headless::Vk(d.device.allocateCommandBuffers({
                .commandPool=d.pool, .level=vk::CommandBufferLevel::ePrimary, .commandBufferCount=1}))[0];
            headless::Vk(cb.begin({.flags=vk::CommandBufferUsageFlagBits::eOneTimeSubmit}));
            all(cb);
            headless::Vk(cb.end());
            const auto fence = headless::Vk(d.device.createFence(vk::FenceCreateInfo{}));
            const vk::CommandBufferSubmitInfo one{.commandBuffer=cb};
            headless::Vk(d.queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount=1, .pCommandBufferInfos=&one}, fence));
            submitted();
            const auto state = d.device.getFenceStatus(fence);
            if (state == vk::Result::eNotReady) ++pending;
            else headless::Vk(state);
            headless::Vk(d.device.waitForFences(fence, true, ~0ull));
            ++completed;
            d.device.destroyFence(fence);
            d.device.freeCommandBuffers(d.pool, cb);
        }
        // Device completion alone cannot retire a version until the owning
        // queue reports it. Check every declared allocation on both sides.
        for (const bool done : {false,true}) {
            if (done) flights.Reached(render::Lane::Graphics, 1);
            for (const auto& v:versions) if (v.expired()!=done) Fail("private input released at wrong time");
            for (const auto& r:privateRanges)
                if (flights.Claim(r.allocation,r.base,r.base+r.bytes).has_value()!=done)
                    Fail("private range reservation disagrees with completion");
            if (q.packet) for (const auto& m:made)
                if (m.packet.expired()!=done) Fail("lighting packet lost through queue lifetime");
            if (q.seedTiles && made.front().tiles.expired()!=done) Fail("tile packet lifetime");
            if (probe.expired()!=done) Fail("private block lifetime disagrees with queue completion");
            for (const auto& b : checked) {
                try_claim(b, render::Flights::For::Writing, done);
                try_claim(b, render::Flights::For::Giving, done);
            }
        }
        for (const Made& m : made) ++done_claims, granted_claims += flights.Claim(render::ResourceNames::Memory, m.plan.buffers[At(Buffer::Lights)].address, m.plan.buffers[At(Buffer::Lights)].address + 16).has_value();
        if (audit) for (std::size_t k=0;k<q.count;++k)
            (q.reach==Reach::Tiles ? pushedInputs : deferredInputs) += pushed::Judge(traces[k],set_,frames_[q.first+k],made[k].plan,made[k].b,again_);
        isolated += versions.size();
        steps = 0;
        for (const Made& m : made) steps += m.planned.steps.size();
        resources = imports.Size();
        std::vector<Outcome> left(q.count);
        for (const Made& m : made) for (const auto& [pass, all] : m.out) for (const CopyOut& x : all) {
            std::vector<u8> bytes{out.As<u8>() + x.to, out.As<u8>() + x.to + x.bytes};
            if (x.tile >= 0) left[x.frame].tiles[static_cast<Buffer>(x.tile)] = std::move(bytes);
            else left[x.frame].colours.push_back(std::move(bytes));
        }
        return left;
    }
    /// The pass numbers a spec's `without` takes: the recorded producers first, then ours
    static constexpr int Own = Producers;
    /// A buffer's contents as the frame's lighting or tile passes found them (of what the cull writes: as it left them)
    [[nodiscard]] std::vector<u8> Contents(const Shot& f, Buffer b) const {
        // Freeze both blocks when reading the published scene. Only the
        // independent comparison above may consult their dispatch readbacks.
        if (connected::Directory()) {
            if (b == Buffer::ViewConstants) return f.view_constants;
            if (b == Buffer::LightConstants) return f.light_constants;
        }
        if (f.populate && (b == Buffer::MoreProbes || b == Buffer::TileMarks)) {
            const auto* p = Find(0x63375a84);
            for (std::size_t i=0; i<p->buffers.size(); ++i)
                if (p->buffers[i] == b) return set_.Bytes(f.populate->bindings.at(i).piece);
        }
        if (b == Buffer::MoreProbes) return std::vector<u8>(f.facts.buffers[At(b)].bytes, more_probes); // NOT RECORDED: made up. They may only reach the marks, which are held against nothing (main)
        if (b == Buffer::Arguments) return set_.Bytes(f.cull->bindings[0].piece);
        for (const auto* d : f.game) if (const auto p = Find(static_cast<u32>(std::stoull(d->program, nullptr, 16)))) for (std::size_t i = 0; i < p->buffers.size(); ++i) if (p->buffers[i] == b) return set_.Bytes(d->bindings[i].piece);
        const auto p = Find(0xd3bcee20);
        for (std::size_t i = 0; i < p->buffers.size(); ++i) if (p->buffers[i] == b) return set_.Bytes(f.cull->bindings[i].piece);
        return {};
    }
    [[nodiscard]] static const json* Recorded(const Shot& f, Image n) {
        const auto in = [&](const dataset::Dispatch& d) -> const json* {
            const auto p = Find(static_cast<u32>(std::stoull(d.program, nullptr, 16)));
            for (std::size_t i = 0; p != nullptr && i < p->images.size(); ++i) if (p->images[i] == n) return &d.whole["images"][i];
            return nullptr;
        };
        for (const auto* d : f.game) if (const json* x = in(*d)) return x;
        return in(*f.cull);
    }
    u32 barriers{}, programs{};
    u8 more_probes{};
    std::size_t left_out{};
    std::size_t owners{}, places{}, memories{}, overlapping{}, resources{}, steps{};
    u64 packetChecks{}, isolated{}, pushedInputs{}, deferredInputs{}, privateSpots{};
    u64 claims{}, refused_claims{}, done_claims{}, granted_claims{};
    u64 accesses{}, pending{}, completed{}, frozen{}, privateTables{};
    u64 lease_buffers{}, lease_images{}, lease_checks{};
    std::map<Buffer, u64> uploads;
    std::string refusal;

private:
    struct Arena { u64 begin{}, end{}; vk::Buffer buffer; };
    static u64 Token(const std::string& s) { return std::hash<std::string>{}(s) | 1; }
    std::string Text(const json& piece) const { const auto b = set_.Bytes(Set::Of(piece)); return {b.begin(), b.end()}; }
    /// One image for each of the game's textures. What is the level's is made with its contents, the rest gets them in the frame
    render::gpu::ImageBinding Picture(const json& x, bool zero) {
        const bool level = std::none_of(frames_.begin(), frames_.end(), [&](const Shot& f) { for (std::size_t i = 0; i < Images; ++i) if (MadeBy(static_cast<Image>(i)) != Nobody) if (const json* y = Recorded(f, static_cast<Image>(i)); y != nullptr && (*y)["texture"] == x["texture"]) return true; return false; });
        auto& p = pictures_[{x["texture"].get<u64>(), x["view"].get<u64>(), level && zero}];
        if (p.image) return p;
        json own = x;
        own["texture"] = x["texture"].get<u64>() + (1ull << (level && zero ? 41 : 40));
        own["before"] = level ? x["before"] : (*Recorded(frames_[0], Image::SceneColour))["before"]; // (for the others any bytes do as a start)
        if (!level) own["before"] = x["before"];
        const std::vector<u8> nothing(level && zero ? dataset::Again::Bytes(x) : 0);
        if (!level) { // (the same image under each of its views)
            auto& first = textures_[x["texture"]];
            if (first.is_null()) first = own;
            own["before"] = first["before"];
        }
        return p = again_.Bind(own, nothing.empty() ? nullptr : &nothing);
    }
    const Set& set_;
    dataset::Content& c_;
    dataset::Again& again_;
    const std::vector<Shot>& frames_;
    Gpu gpu_;
    std::vector<Arena> arenas_;
    std::map<std::tuple<u64, u64, bool>, render::gpu::ImageBinding> pictures_;
    std::map<u64, json> textures_;
};
const json& Colour(const dataset::Dispatch& d) {
    for (const json& x : d.whole["images"]) if (x["written"].get<bool>()) return x;
    std::puts("FAIL a lighting dispatch without a target"), std::exit(1);
}
} // namespace
int main(int argc, char** argv) {
    Set set;
    if (const std::string why = argc < 2 ? "deferred DATASET" : set.Open(argv[1]); !why.empty()) return std::printf("FAIL %s\n", why.c_str()), 1;
#ifdef TLG_LIBRARY_CASE
    if (argc<3) return 2;
    replay::Mapped* mapped{};
    auto& content=OpenLighting(argv[2],argv[1],mapped,libraryEncoder);
    auto& memory=*mapped;
    const auto frames=Read(set,memory,true);
#else
    replay::Mapped memory;
    const auto frames = Read(set, memory);
#endif
    if (frames.empty()) return std::puts("UNAVAILABLE no G-buffer moment in this dataset"), 3;
    for (const Shot& f : frames) if (f.game.size() != 3 || f.cull == nullptr) return std::printf("UNAVAILABLE frame %" PRIu64 " does not hold the cull and three lighting passes\n", f.n), 3;
    const std::size_t Texel = vk::blockSize(static_cast<vk::Format>(Colour(*frames[0].game[0])["format"].get<u32>()));
    Agreed agreed;
    std::vector<Deferred> plans;
    for (const Shot& f : frames) {
        auto p = Plan(f.facts);
        if (!render::ok(p)) { Fail("frame " + std::to_string(f.n) + " is refused: " + std::get<render::Refusal>(p).detail), plans.emplace_back(); continue; }
        Compare(set, f, std::get<Deferred>(p), agreed);
        plans.push_back(std::move(std::get<Deferred>(p)));
        for (std::size_t k = 0; k < 2; ++k) (void)memory.Guarded([&] { CompareSampler(f.game[2]->whole["samplers"][k], f.facts.samplers[plans.back().passes.back().program->samplers[k]], "frame " + std::to_string(f.n) + " ", agreed); });
    }
    const std::size_t n = frames.size();
    std::printf("%s the engine's objects against the game's bindings, %zu frames: %" PRIu64 " images with texture and size, %" PRIu64 " buffers inside theirs, %" PRIu64 " group counts, %" PRIu64 " samplers, %" PRIu64 " descriptor words the same; constants: %" PRIu64 " final by then, %" PRIu64 " written later; the tile passes': %" PRIu64 " and %" PRIu64 "; passes the recording names but does not hold: %" PRIu64 "\n",
                bad == 0 ? "ok  " : "FAIL", n, agreed.images, agreed.buffers, agreed.groups, agreed.samplers, agreed.words, agreed.constants, agreed.constants_later, agreed.tile_constants, agreed.tile_constants_later, agreed.unrecorded);
    if (bad != 0) return std::puts("FAIL deferred lighting: the plan is not the game's"), 1;
    if (connected::Directory() && (agreed.constants != 6*n || agreed.constants_later ||
                                   agreed.tile_constants != 2*n || agreed.tile_constants_later ||
                                   agreed.unrecorded))
        return std::puts("FAIL missing or changed constants between publication and dispatch"), 1;
    // bursts: frames that follow each other without a gap. The texture that is left is found again in the next one
    std::vector<std::pair<std::size_t, std::size_t>> bursts;
    const std::size_t a_burst = set.about.value("frames_a_burst", 1u);
    for (std::size_t i = 0; i < n; i += a_burst) bursts.emplace_back(i, std::min(a_burst, n - i));

#ifndef TLG_LIBRARY_CASE
    dataset::Content content;
    setenv("VK_LAYER_SYNCVAL_SHADER_ACCESSES_HEURISTIC", "1", 1); // (without it the layer leaves out what programs read and write)
    setenv("VK_LAYER_ENABLE_MESSAGE_LIMIT", "0", 1);              // (with it the eleventh hazard of a kind goes by in silence)
    content.d.Open(headless::Pick::Gpu, true, headless::Programs::Materials);
#endif
    dataset::Again again(set, content, 64, false);
    World ours(set, content, again, frames, plans);
    if (ours.programs != 6) Fail("the recording holds " + std::to_string(ours.programs) + " modules of our six programs");
    const auto recorded = [&](std::size_t i, std::size_t k) { return set.Bytes(Set::Of(Colour(*frames[i].game[k])["after"])); };
    const auto differing = [&](const std::vector<u8>& x, const std::vector<u8>& y) { u64 d = x.size() != y.size(); for (std::size_t b = 0; b < std::min(x.size(), y.size()); b += Texel) d += std::memcmp(&x[b], &y[b], Texel) != 0; return d; };
    // Independent counterfactual. Run the captured dispatches with their original
    // descriptors, arguments and lists. For a published-material comparison
    // use the independently generated expected mask, never the candidate mask.
    const bool published = connected::Directory() && std::getenv("TLG_PUBLISHED_REFERENCE");
    std::vector<std::array<std::vector<u8>, 3>> reference(n);
    if (connected::Directory()) {
        u64 changed[2]{}, raw[3]{};
        for (std::size_t i = 0; i < n; ++i) {
            const Shot& f = frames[i];
            dataset::Change incoming;
            std::set<u64> seen;
            for (std::size_t k = 0; k < 3; ++k) {
                const auto& d = *f.game[k];
                const auto colour = Colour(d).at("texture").get<u64>();
                const auto actual = recorded(i,k);
                const auto clean = again.Run(d);
                if (!clean.refused.empty() || !clean.left.contains(colour) || clean.left.at(colour) != actual)
                    return std::puts("FAIL recorded dispatch on its original inputs"), 1;
                for (const auto& x : d.whole["images"]) {
                    const u64 id = x.at("texture");
                    if (published && id==f.facts.images[At(Image::Mask)].texture) {
                        auto original=set.Bytes(Set::Of(x.at("before")));
                        incoming.textures[id]=connected::Read(f.n,"expectedmask",id,original.size());
                    }
                    if (id == f.facts.images[At(Image::Surface0)].texture || id == f.facts.images[At(Image::Surface1)].texture) {
                        auto original = set.Bytes(Set::Of(x.at("before")));
                        auto bytes = connected::Read(f.n, "surface", id, original.size());
                        if (seen.insert(id).second) changed[id == f.facts.images[At(Image::Surface0)].texture ? 0 : 1] += bytes != original;
                        incoming.textures[id] = std::move(bytes);
                    }
                }
                const auto other = again.Run(d, incoming);
                if (!other.refused.empty() || !other.left.contains(colour)) return std::puts("FAIL surface substitution refused"), 1;
                reference[i][k] = other.left.at(colour);
                raw[k] += differing(reference[i][k], actual);
                incoming.textures[colour] = reference[i][k];
            }
            if (seen.size()!=2) return std::puts("FAIL missing geometry inputs"), 1;
        }
        std::printf("Recorded commands with native geometry (%zu and %zu frames): reference vs raw %zu, %zu, %zu pixels\n",
            std::size_t(changed[0]),std::size_t(changed[1]),std::size_t(raw[0]),std::size_t(raw[1]),std::size_t(raw[2]));
    }
    if (libraryEncoder) {
        if (n!=12 || bursts.size()!=2) Fail("incomplete light11 data");
        u64 exact=0;
        for (const auto& [first,count]:bursts) {
            const auto got=ours.Run({.first=first,.count=count,.reach=Reach::Lighting,.packet=true});
            if (got.size()!=count) { Fail("library packet: "+ours.refusal); continue; }
            for (std::size_t k=0;k<count;++k) {
                if (got[k].colours.size()!=1) { Fail("lighting readback missing"); continue; }
                const auto wrong=differing(got[k].colours[0],recorded(first+k,2));
                if (!wrong) ++exact;
                else Fail("the picture, lighting frame "+std::to_string(first+k)+" differs in "+std::to_string(wrong)+" texels");
            }
        }
        if (ours.packetChecks!=n) Fail("incomplete library lighting");
        std::printf("%s library lighting %zu/%zu, invalid handoffs checked %zu\n",
                    bad?"FAIL with":"PASS",std::size_t(exact),n,bursts.size()*8);
        std::fflush(stdout);
        std::_Exit(bad!=0);
    }
    const auto picture = [&](std::size_t i, std::size_t k) { return connected::Directory() ? reference[i][k] : recorded(i,k); };
    // what the tile passes left against what the game's lighting found. Unsaid words: never written by us since the rubbish the stretch began with, and the game's are from earlier frames
    struct { u64 args{}, lists{}, reordered{}, tails{}, depths{}, words{}, unsaid{}, differ{}; } tiles;
    const auto judge = [&](std::size_t i, const Outcome& left, bool count) {
        u64 wrong = 0;
        const auto its = [&](Buffer b) { return ours.Contents(frames[i], b); };
        const auto args = its(Buffer::Arguments), lists = its(Buffer::TileLists);
        if (left.tiles.at(Buffer::Arguments) != args) ++wrong; else tiles.args += count;
        auto mine = left.tiles.at(Buffer::TileLists);
        if (mine != lists) { // (the order of a list is whoever came first; behind its end nobody reads)
            const std::size_t half = lists.size() / 2;
            for (std::size_t l = 0; l < 2; ++l) { u32 length{}; std::memcpy(&length, &args[l * 12], 4); for (std::size_t at = l * half + length * 4ull; at < (l + 1) * half; ++at) tiles.tails += count && mine[at] != lists[at], mine[at] = lists[at]; }
            if (const auto why = tile_lists::ButForOrder(args, lists, mine); !why.empty()) ++wrong; else tiles.reordered += count;
        } else tiles.lists += count;
        if (left.tiles.at(Buffer::TileDepths) != its(Buffer::TileDepths)) ++wrong; else tiles.depths += count;
        for (const Buffer b : {Buffer::TileLights, Buffer::TileProbes}) {
            const auto &x = left.tiles.at(b), y = its(b);
            for (std::size_t w = 0; w < y.size(); w += 2) {
                const bool equal = std::memcmp(&x[w], &y[w], 2) == 0, unsaid = x[w] == Poison && x[w + 1] == Poison;
                if (equal) tiles.words += count; else if (unsaid) tiles.unsaid += count; else ++wrong, tiles.differ += count;
            }
        }
        return wrong;
    };
    if (argc > 2 && std::string_view{argv[2]} == "--plan") { // what would be recorded, and no more
        (void)ours.Run({.count = 2, .rehearse = true, .show = true});
        std::printf("%d messages\n", content.d.validation);
        return std::fflush(stdout), std::_Exit(0), 0;
    }
    if (argc > 2 && std::string_view{argv[2]} == "--again") { // the same stretches many times over: does anything depend on luck?
        u64 runs = 0, off = 0, longest = 0;
        for (int k = 0; k < 60; ++k) for (const std::size_t i : {std::size_t{0}, n / 2, n - 1}) for (const Reach reach : {Reach::Tiles, Reach::Lighting}) {
            const auto start = std::chrono::steady_clock::now();
            const auto got = ours.Run({.first = i, .reach = reach, .looks = k % 4 == 3});
            longest = std::max<u64>(longest, static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count())), ++runs;
            off += got.empty() || got[0].colours.back() != picture(i, 2);
        }
        std::printf("%s %" PRIu64 " runs, %" PRIu64 " not the game's picture, the longest %" PRIu64 " ms, %d messages\n", off == 0 ? "PASS" : "FAIL", runs, off, longest, content.d.validation);
        return std::fflush(stdout), std::_Exit(off != 0), 0;
    }
    for (const Reach reach : {Reach::Lighting, Reach::Tiles}) {
        u64 texels = 0, differ = 0, equal_frames = 0, wrong = 0;
        for (const auto& [first, count] : bursts) {
            const auto left = ours.Run({.first = first, .count = count, .reach = reach, .looks = true});
            if (left.size() != count) { Fail("the frames from " + std::to_string(first) + " on are refused: " + ours.refusal); continue; }
            for (std::size_t k = 0; k < count; ++k) {
                u64 here = left[k].colours.size() != 3;
                for (std::size_t p = 0; p < left[k].colours.size(); ++p) here += differing(left[k].colours[p], picture(first + k, p)), texels += left[k].colours[p].size() / Texel;
                if (reach == Reach::Tiles && !here && published && std::getenv("TLG_M5_FORWARD_CHAIN")) {
                    // Matched inputs for both S16 arms. Save the original-order
                    // oracle separately so a damaged import cannot self-confirm.
                    const auto i=first+k;
                    connected::Write(frames[i].n,"scene-reference",1,picture(i,2));
                    connected::Write(frames[i].n,"scene-native",1,left[k].colours[2]);
                }
                if (reach == Reach::Tiles) wrong += judge(first + k, left[k], true);
                differ += here, equal_frames += here == 0;
                // Diagnostic only. The strict comparison below still fails.
                // Keep the accepted geometry inputs and substitute the complete
                // upstream mask into the recorded dispatches, never our output.
                if (here && connected::Directory() && std::getenv("TLG_MASK_ATTRIBUTION")
                    && left[k].colours.size()==3) {
                    const auto& f = frames[first+k];
                    dataset::Change changed;
                    const auto mask = f.facts.images[At(Image::Mask)].texture;
                    for (std::size_t step=0; step<3; ++step) {
                        const auto& d = *f.game[step];
                        const auto colour = Colour(d).at("texture").get<u64>();
                        for (const auto& x : d.whole["images"]) {
                            const auto id = x.at("texture").get<u64>();
                            const bool surface = id == f.facts.images[At(Image::Surface0)].texture ||
                                                 id == f.facts.images[At(Image::Surface1)].texture;
                            if (id!=mask && !surface) continue;
                            const auto size = set.Bytes(Set::Of(x.at("before"))).size();
                            changed.textures[id] = connected::Read(f.n,id==mask ? "mask" : "surface",id,size);
                        }
                        auto trial = again.Run(d,changed);
                        if (!trial.refused.empty() || !trial.left.contains(colour) ||
                            trial.left.at(colour).size()!=left[k].colours[step].size()) {
                            Fail("mask counterfactual unavailable");
                            break;
                        }
                        const auto& actual = left[k].colours[step];
                        const auto delta = differing(actual,trial.left.at(colour));
                        std::printf("frame %zu step %zu native vs recorded %llu, vs geometry reference %llu, vs matching mask %llu\n",
                            first+k,step,(unsigned long long)differing(actual,recorded(first+k,step)),
                            (unsigned long long)differing(actual,picture(first+k,step)),(unsigned long long)delta);
                        if (delta) Fail("mask alone does not explain scene colour");
                        changed.textures[colour] = std::move(trial.left.at(colour));
                    }
                }
                if (here != 0) Fail("frame " + std::to_string(frames[first + k].n) + ": " + std::to_string(here) + " texels of the scene colour differ");
            }
        }
        if (wrong != 0) Fail(std::to_string(wrong) + " differences in what the tile passes leave");
        std::printf("%s %s: %" PRIu64 " of %zu frames equal, %" PRIu64 " texels looked at, %" PRIu64 " differ; %zu steps in a command buffer, %u barriers of ours a frame\n", differ + wrong == 0 && texels != 0 ? "ok  " : "FAIL", reach == Reach::Tiles ? "tile passes and lighting ours, connected" : "lighting ours, tile lists recorded", equal_frames, n, texels, differ, ours.steps, ours.barriers);
    }
    std::printf("the tile passes against what the game's left: group counts %" PRIu64 " equal, lists %" PRIu64 " equal and %" PRIu64 " but for their order (%" PRIu64 " bytes behind the ends are others), depths %" PRIu64 " equal; lights and probes of the tiles %" PRIu64 " words equal, %" PRIu64 " never written, %" PRIu64 " differ. Auxiliary marks checked separately with recorded initial bytes\n",
                tiles.args, tiles.lists, tiles.reordered, tiles.tails, tiles.depths, tiles.words, tiles.unsaid, tiles.differ);
    std::printf("storage: %zu buffers in %zu places of %zu stretches of memory, %zu pairs of them overlap over the recording; %zu resources a burst; uploads:", ours.owners, ours.places, ours.memories, ours.overlapping, ours.resources);
    for (const auto& [b, times] : ours.uploads) std::printf(" %s %" PRIu64 "x", NameOf(b), times);
    std::printf("\nlifetime: %" PRIu64 " of %" PRIu64 " writers refused while the frames were on their way, %" PRIu64 " of %" PRIu64 " let in behind them\n", ours.refused_claims, ours.claims, ours.granted_claims, ours.done_claims);
    std::printf("GPU submissions fenced %zu, still pending after claim checks %zu\n",std::size_t(ours.completed),std::size_t(ours.pending));
    if (!ours.completed) Fail("no GPU completion");
    std::printf("private constant updates %zu\n",std::size_t(ours.frozen));
    std::printf("private table updates %zu\n",std::size_t(ours.privateTables));
    // Three tables for deferred alone. Tile-list generation needs a fourth.
    if (std::getenv("TLG_TEST_PRIVATE_LIGHTING")) {
        std::printf("private destinations %zu\n",std::size_t(ours.isolated));
        std::printf("private descriptors matched to recorded bytes %zu\n",std::size_t(ours.pushedInputs));
        if (frames.front().populate && ours.pushedInputs!=17*frames.size()) Fail("missing descriptor trace");
        std::printf("private spot copies %zu\n",std::size_t(ours.privateSpots));
        if (frames.front().populate && ours.deferredInputs!=13*frames.size()) Fail("missing L3 descriptor trace");
        std::printf("private L3 bindings %zu, L4 bindings %zu, %zu substitutions checked\n",std::size_t(ours.deferredInputs),std::size_t(ours.pushedInputs),8*frames.size());
        if (ours.privateSpots!=2*frames.size()) Fail("missing spot copies");
        if (ours.isolated!=ours.frozen+ours.privateTables+ours.privateSpots) Fail("uncovered private destination");
    }
    if (ours.privateTables != 7*frames.size()) Fail("missing private table transfers");
    if (ours.frozen != 4*frames.size()) Fail("missing private constants");
    std::printf("lease tests: %zu buffer and %zu image uses, %zu checks\n", std::size_t(ours.lease_buffers), std::size_t(ours.lease_images), std::size_t(ours.lease_checks));
    std::printf("dispatch ranges checked against capture and reversed individually: %zu\n",std::size_t(ours.accesses));
    if (connected::Directory() && !ours.accesses) Fail("no declared ranges checked");
    if (!ours.lease_buffers || !ours.lease_images || ours.lease_checks != 5*(ours.lease_buffers+ours.lease_images)) Fail("incomplete lease checks");
    if (ours.refused_claims != ours.claims || ours.granted_claims != ours.done_claims || ours.claims == 0) Fail("the lifetime contract");
    if (frames.front().populate) {
        std::size_t edges=0;
        for (const auto& f:frames) {
            auto a=Plan(f.mask);
            auto b=Plan(f.facts,Reach::Tiles);
            if (!ok(a) || !ok(b)) { Fail("missing chain plan"); continue; }
            auto& m=std::get<Mask>(a);
            auto& d=std::get<Deferred>(b);
            Versions v;
            const Imports::Content published{.token=f.n+1};
            v.images.fill(published); v.buffers.fill(published); v.shadows.fill(published);
            auto chain=Connect(m,d,v);
            if (!ok(chain)) { Fail("connected graph: "+std::get<Refusal>(chain).detail); continue; }
            const auto& c=std::get<Chain>(chain);
            for (const auto& node:c.graph.needs) {
                const auto step=Chain::Step(node.id-1);
                const u32 before=(1u<<step)-1;
                if (!c.Ordered(step,before) || c.Ordered(step,before|(1u<<step))) Fail("chain execution order");
                for (auto k:node.after) {
                    if (c.Ordered(step,before^(1u<<(k-1)))) Fail("missing prerequisite ignored");
                    ++edges;
                }
            }
            const auto reject=[&]{if (ok(Connect(m,d,v))) Fail("invalid handoff accepted");};
            ++m.stamp.frame; reject(); m.stamp=f.mask.stamp;
            ++m.target.texture; reject(); m.target=f.mask.target;
            for (auto& s:v.shadows) {s={}; reject(); s=published;}
            for (auto r:{Image::SceneColour,Image::Depth,Image::DepthDrawn,Image::Mask}) {
                v.images[At(r)].pending=true; reject(); v.images[At(r)]=published;
            }
            for (auto r:TileMade) {
                v.buffers[At(r)]={}; reject(); v.buffers[At(r)]=published;
            }
        }
        std::printf("connected graph missing-edge refusals %zu\n",edges);
        std::size_t ranges=0;
        for (std::size_t i=0;i<n;++i) {
            const auto one=ours.Run({.first=i,.looks=true,.seedTiles=true});
            if (one.size()!=1) { Fail("tile entry replay refused: "+ours.refusal); continue; }
            if (one[0].colours.size()!=3) Fail("tile packet missing final lighting");
            else for (unsigned j=0;j<3;++j) if (differing(one[0].colours[j],picture(i,j))) Fail("tile packet changed lighting");
            for (auto role:TileMade) {
                const auto& got=one[0].tiles.at(role);
                const auto expected=ours.Contents(frames[i],role);
                // Lists are unordered only inside the two counted prefixes.
                // All padding and unused entries must survive untouched.
                bool same=got==expected && !got.empty();
                if (role==Buffer::TileLists && got.size()==expected.size() && !got.empty()) {
                    auto args=ours.Contents(frames[i],Buffer::Arguments);
                    same=tile_lists::ButForOrder(args,expected,got).empty();
                    for (unsigned j=0;same && j<2;++j) {
                        u32 length{};
                        std::memcpy(&length,args.data()+12*j,4);
                        const auto half=got.size()/2;
                        same=length<=half/4 && std::equal(got.begin()+j*half+length*4,
                            got.begin()+(j+1)*half,expected.begin()+j*half+length*4);
                    }
                }
                if (same) ++ranges;
                else Fail("tile storage mismatch frame "+std::to_string(i)+" "+NameOf(role));
            }
        }
        std::printf("tile ranges including marks and untouched tails %zu/%zu\n",ranges,n*std::size(TileMade));
    }
    if (!frames.front().populate) {
    ours.more_probes = 0x3f; // (the made-up table otherwise: many small probes in front of the camera instead of none)
    const auto otherwise = ours.Run({.count = 2, .looks = true});
    if (otherwise.size() != 2 || judge(0, otherwise[0], false) + judge(1, otherwise[1], false) != 0 || otherwise[1].colours.back() != picture(1, 2)) Fail("the table nobody recorded reaches what is compared");
    else std::puts("missing in the recording: the second table of probes. Made up two ways, it changes nothing of the above");
    ours.more_probes = 0;
    }
    if (bad != 0) return std::puts("FAIL deferred lighting: not the game's picture"), std::fflush(stdout), std::_Exit(1), 1;
    if (content.d.validation != 0) Fail(std::to_string(content.d.validation) + " messages of the validation layer");

    if (std::getenv("TLG_TEST_LIGHT_PACKET")) {
        u64 exact=0;
        for (const auto& [first,count]:bursts) {
            const auto got=ours.Run({.first=first,.count=count,.reach=Reach::Lighting,.packet=true});
            if (got.size()!=count) { Fail("lighting packet: "+ours.refusal); continue; }
            for (std::size_t k=0;k<count;++k)
                if (got[k].colours.size()==1 && got[k].colours[0]==picture(first+k,2)) ++exact;
        }
        if (ours.packetChecks!=n) Fail("incomplete packet observations");
        std::printf("packet Vulkan observations %zu, damaged transfers rejected %zu\n",
                    std::size_t(ours.packetChecks),std::size_t(ours.packetChecks*7));
        if (exact!=n || content.d.validation) Fail("ordered packet output or synchronization");
        std::printf("ordered packet exact %zu/%zu, invalid handoffs checked %zu, validation %d\n",
                    std::size_t(exact),n,bursts.size()*8,content.d.validation);
    }
    // 3. inputs as zeros: felt in the last picture (or, for the tile passes, in what they leave), in any of the frames looked at
    const std::size_t some[] = {0, n / 2, n - 1};
    const auto last = [&](std::size_t i) { return picture(i, 2); };
    const auto all_zero = [](const std::vector<u8>& b) { return std::all_of(b.begin(), b.end(), [](u8 v) { return v == 0; }); };
    const auto list = [](const std::set<std::string>& s) { std::string t; for (const auto& x : s) t += (t.empty() ? "" : ", ") + x; return t.empty() ? std::string{"none"} : t; };
    for (const Reach reach : {Reach::Lighting, Reach::Tiles}) {
        std::set<std::string> unfelt, zero;
        u64 felt = 0, asked = 0;
        const auto control = [&](const std::string& what, Spec q, const std::function<std::vector<u8>(std::size_t)>& content_of) {
            ++asked;
            bool all_empty = true;
            for (const std::size_t i : some) {
                if (all_zero(content_of(i))) continue;
                all_empty = false, q.first = i, q.reach = reach, q.looks = reach == Reach::Tiles;
                const auto got = ours.Run(q);
                if (got.empty()) return Fail("zeros in " + what + " are refused: " + ours.refusal);
                if (reach == Reach::Lighting ? got[0].colours.back() != last(i) : judge(i, got[0], false) != 0) { ++felt; return; }
            }
            (all_empty ? zero : unfelt).insert(what);
        };
        std::set<std::size_t> images, buffers;
        for (const Pass& p : plans[0].passes) if ((p.program->hash == 0xd3bcee20 || p.program->hash == 0x63375a84) == (reach == Reach::Tiles)) {
            for (const Image i : p.program->images) if (i != Image::SceneColour) images.insert(At(i));
            for (std::size_t k = 0; k < p.program->buffers.size(); ++k) if (const Buffer b = p.program->buffers[k]; b != Buffer::Arguments && (reach == Reach::Lighting || !IsTile(b))) buffers.insert(At(b));
        }
        if (reach == Reach::Lighting) std::erase_if(images, [](std::size_t i) { return static_cast<Image>(i) == Image::DepthDrawn; });
        for (const std::size_t k : images) control(NameOf(static_cast<Image>(k)), {.image = static_cast<int>(k)}, [&](std::size_t i) { return set.Bytes(Set::Of((*World::Recorded(frames[i], static_cast<Image>(k)))["before"])); });
        for (const std::size_t k : buffers) control(NameOf(static_cast<Buffer>(k)), {.buffer = static_cast<int>(k)}, [&](std::size_t i) { return ours.Contents(frames[i], static_cast<Buffer>(k)); });
        std::printf("%s inputs made zeros: %" PRIu64 " of %" PRIu64 " noticed; not noticed: %s; nothing but zeros in the recording: %s\n", reach == Reach::Tiles ? "the tile passes'" : "the lighting's", felt, asked, list(unfelt).c_str(), list(zero).c_str());
    }
    // the texels the lighting leaves alone are the frame before's: another picture there comes out again, there and nowhere else
    dataset::Survivors through;
    for (const std::size_t i : some) {
        const auto before = set.Bytes(Set::Of(Colour(*frames[i].game[0])["before"])), its = last(i), other = dataset::OtherBefore(before, its, Texel);
        const auto got = ours.Run({.first = i, .colour = &other});
        if (got.empty()) { Fail("another picture before is refused: " + ours.refusal); continue; }
        through += dataset::Follow(before, its, got[0].colours.back(), set.Bytes(Set::Of(frames[i].game[0]->whole["images"][0]["before"])), Texel);
    }
    std::printf("the texels left alone: %" PRIu64 " changed beforehand, %" PRIu64 " of them found changed behind the lighting; %" PRIu64 " lit to the value they had, %" PRIu64 " of those changed; %" PRIu64 " others changed\n", through.left, through.followed, through.lit, through.lit_changed, through.elsewhere);
    if (!through.Good()) Fail("the picture of the frame before does not come through as it should");
    // barriers: each pass of the second frame without its own, and the second frame without what the first one hands on
    if (content.d.validation != 0) Fail(std::to_string(content.d.validation) + " messages of the validation layer behind the controls");
    const auto heard = [&](const Spec& q) { const int was = content.d.validation; const bool ran = !ours.Run(q).empty(); if (!ran) Fail("a control is refused: " + ours.refusal); return ran ? content.d.validation - was : 0; };
    u64 caught = 0, taken = 0;
    for (int p = 0; p < World::Own + static_cast<int>(plans[0].passes.size()); ++p) {
        ours.left_out = 0;
        const bool noticed = heard({.count = 2, .without = {1, p}, .rehearse = true}) != 0;
        if (ours.left_out == 0) continue; // (none of its own: what the second frame waits for is in front of its first pass)
        ++taken, caught += noticed;
    }
    const bool handed = heard({.count = 2, .handed_on = false, .rehearse = true}) != 0;
    std::printf("a pass of the second frame without its barriers: %" PRIu64 " of the %" PRIu64 " that have any caught by the validation layer; the second frame not knowing the first: %s\n", caught, taken, handed ? "caught" : "NOT caught");
    if (caught != taken || taken < 6 || !handed) Fail("a missing barrier went by");
    // a producer that does not say what it writes, storage that lies or lies wrong: no plan
    u64 refused_plans = 0, asked_plans = 0;
    const auto no_plan = [&](const char* what, const Spec& q) { ++asked_plans; if (!ours.Run(q).empty()) Fail(std::string{"a plan with "} + what); else ++refused_plans; };
    for (int p = 0; p < 3; ++p) no_plan("a silent tile pass", {.silent = p});
    no_plan("a buffer nobody owns", {.change = [](Deferred& d) { d.buffers[At(Buffer::Lights)].owner = 0; }});
    no_plan("a texture nobody owns", {.change = [](Deferred& d) { d.images[At(Image::Mask)].texture = 0; }});
    no_plan("a binding larger than its buffer", {.change = [](Deferred& d) { d.buffers[At(Buffer::Lights)].bytes += 16; }});
    no_plan("a pass writing over what it reads, under another name", {.change = [](Deferred& d) { auto &x = d.buffers[At(Buffer::TileMarks)], &y = d.buffers[At(Buffer::Spots)]; x.address = x.base = y.base; }});
    // two owners on the same memory: what the lists leave lies where the second lighting pass looks its table up. The planner has to see it by the memory, the names are two
    const auto same_memory = [](Deferred& d) { auto &x = d.buffers[At(Buffer::TileMarks)], &y = d.buffers[At(Buffer::Table)]; x.address = x.base = y.base; };
    const bool told = heard({.change = same_memory, .sharedAliasTest=true, .rehearse = true}) != 0, untold = heard({.behind = same_memory, .sharedAliasTest=true, .rehearse = true}) != 0;
    std::printf("storage that does not hold: %" PRIu64 " of %" PRIu64 " refused; two owners on the same memory: %s, and when the planner is not told: %s\n", refused_plans, asked_plans, told ? "HAZARD" : "kept apart", untold ? "caught" : "NOT caught");
    if (std::getenv("TLG_TEST_PRIVATE_LIGHTING")) {
        // With isolated destinations the same guest alias must disappear.
        if (heard({.behind=same_memory, .rehearse=true})) Fail("private table still aliases the guest");
        ours.left_out=0;
        if (!heard({.omitPrivateBarrier=true, .rehearse=true}) || !ours.left_out)
            Fail("missing private transfer barrier went unnoticed");
        else std::puts("private table separated from alias, missing transfer barrier caught");
    }
    if (told || !untold) Fail("two owners on the same memory");

    // 4. refusals
    const Facts good = frames[0].facts;
    u64 asked = 0;
    const auto refused = [&](const std::string& what, const std::function<void(Facts&)>& change) { Facts f = good; change(f); if (render::ok(Plan(f))) Fail("not refused: " + what); else ++asked; };
    refused("lit by draws", [](Facts& f) { f.compute = false; });
    refused("no direct light", [](Facts& f) { f.options |= 2; });
    refused("no baked light", [](Facts& f) { f.options &= ~1u; });
    refused("baked light of another kind", [](Facts& f) { f.volumes = false; });
    refused("a second list of lights", [](Facts& f) { f.second_list = 1; });
    refused("another program", [](Facts& f) { f.programs[2] = 0x720f6273; });
    refused("no program", [](Facts& f) { f.programs[9] = 0; });
    refused("no size", [](Facts& f) { f.width = 0; });
    refused("truncated camera", [](Facts& f) { f.buffers[At(Buffer::ViewConstants)].bytes = 684; });
    refused("truncated light", [](Facts& f) { f.buffers[At(Buffer::LightConstants)].bytes = 188; });
    refused("group counts outside their buffer", [](Facts& f) { f.buffers[At(Buffer::Arguments)].bytes = 12; });
    refused("the tile programs in another order", [](Facts& f) { std::swap(f.tile_programs[0], f.tile_programs[2]); });
    refused("tiles of another picture", [](Facts& f) { f.tiles[0] = 60; });
    refused("constants of another number of tiles", [](Facts& f) { f.tile_constants[33] = 7; });
    refused("another number of groups", [](Facts& f) { f.tile_groups = 2; });
    refused("a list too short for its tiles", [](Facts& f) { f.buffers[At(Buffer::TileLights)].bytes -= 128; });
    for (std::size_t k = 0; k < Images; ++k) refused(NameOf(static_cast<Image>(k)), [&](Facts& f) { f.images[k] = {}; });
    for (std::size_t k = 0; k < Buffers; ++k) if (static_cast<Buffer>(k) != Buffer::TileConstants) refused(NameOf(static_cast<Buffer>(k)), [&](Facts& f) { f.buffers[k] = {}; });
    std::printf("%" PRIu64 " views these passes have no proof for or lack something of: refused\n", asked);
    Facts dark = good;
    dark.lights = 0;
    if (const auto p = Plan(dark); !render::ok(p) || !std::get<Deferred>(p).passes.empty()) Fail("a view without lights");
    std::printf("%s deferred lighting as passes of our own: %zu frames, %d failures\n", bad == 0 ? "PASS" : "FAIL", n, bad);
    std::fflush(stdout), std::_Exit(bad == 0 ? 0 : 1);
}
