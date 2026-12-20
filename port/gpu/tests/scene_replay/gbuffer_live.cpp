// SPDX-License-Identifier: GPL-2.0-or-later
// The G-buffer as the running game's path draws it, without the game: the built library itself over a cave dataset's memory. gbuffer_live LIB DATASET VERDICTS
// Frame after frame the calls the game's frame makes, in their order: Look, Take, Ready, Settle over the memory as its batches stood, then Begin and Draw over the memory of the pass, the submission.
// All seven targets (five colours, depth, stencil) are read back and held against the game's bit for bit; one that differs passes only as the very picture the replay explains (gbuffer.cpp --verdicts).
// CORRUPT=BITS (geometry_live/plan.h fault): one frame wrong on purpose, has to end with FAIL at that same comparison.
#include "library.h"
#include "connected.h"
#include "geometry_live/own.h"
#include "native/native_debug_server.h"
#include "recompiled.h"
#include "verdicts.h"
namespace {
std::map<std::string, Core::DebugServer::Handler> g_endpoints;
constexpr u32 Colours = geometry::Colours, Views = Colours + 1, Targets = Colours + 2; // (depth and stencil are one view)
constexpr std::array<const char*, Targets> Names{"colour 0", "colour 1", "colour 2", "colour 3", "colour 4", "depth", "stencil"};
using Shot = std::array<std::vector<u8>, Targets>;
struct Diff { u64 texels{}; std::array<u64, Targets> by{}; };
Diff Compare(const Shot& a, const Shot& b) {
    Diff d;
    const std::size_t n = b[Targets - 1].size();
    for (std::size_t i = 0; i < n; ++i) {
        bool any = false;
        for (u32 t = 0; t < Targets; ++t) {
            const std::size_t size = b[t].size() / n;
            const bool differs = std::memcmp(a[t].data() + i * size, b[t].data() + i * size, size) != 0;
            d.by[t] += differs, any |= differs;
        }
        d.texels += any;
    }
    return d;
}
std::string Text(const Diff& d) {
    std::string s;
    for (u32 t = 0; t < Targets; ++t) s += std::string{t != 0 ? ", " : ""} + Names[t] + " " + std::to_string(d.by[t]);
    return s;
}
u64 Print(const Shot& s) {
    u64 h = verdicts::Start;
    for (const auto& t : s) h = verdicts::Print(t, h);
    return h;
}
} // namespace
/// The library's endpoints come here: the pass's report has no other way out
namespace Core::DebugServer {
void Register(const std::string& path, const std::string&, Handler handler) { g_endpoints[path] = std::move(handler); }
} // namespace Core::DebugServer

int main(int argc, char** argv) {
    namespace G = Core::GeometryOwn;
    namespace fault = geometry::live::fault;
    if (argc < 4) return std::puts("gbuffer_live LIB DATASET VERDICTS"), 2;
    const u32 corrupt = std::getenv("CORRUPT") != nullptr ? static_cast<u32>(std::atoi(std::getenv("CORRUPT"))) : 0;
    const auto told = verdicts::Read(argv[3]);
    setenv("TLG_GBUFFER_OWN", "1", 1), setenv("TLG_VKB", "1", 1);
    static Library port;
    port.Open(argv[1], argv[2]);
    auto &set = port.set;
    auto &memory = port.memory;
    auto &d = port.content.d;
    void* const lib = port.lib;
    std::erase_if(set.passes, [](const dataset::Frame& f) { return f.line.value("pass", "") != "gbuffer"; });
    const bool nativeExit=std::getenv("TLG_LIGHT_EXIT") && *std::getenv("TLG_LIGHT_EXIT")=='1';
    auto* getExit=nativeExit ? Find<const lighting::GeometryExit*(u64)>(lib,"_ZN4Core11GeometryOwn7ExitForEm") : nullptr;
    u32 checkedExits{};
    auto* on = Find<bool()>(lib, "_ZN4Core11GeometryOwn2OnEv"); auto* keep = Find<void(G::Program&&)>(lib, "_ZN4Core11GeometryOwn11KeepProgramEONS0_7ProgramE");
    auto* look = Find<void(u64, u64)>(lib, "_ZN4Core11GeometryOwn4LookEmm"); auto* take = Find<bool(std::vector<u32>&)>(lib, "_ZN4Core11GeometryOwn4TakeERSt6vectorIjSaIjEE");
    auto* ready = Find<void(u64, u64, u64, bool)>(lib, "_ZN4Core11GeometryOwn5ReadyEmmmb"); auto* settle = Find<bool(std::vector<u32>&)>(lib, "_ZN4Core11GeometryOwn6SettleERSt6vectorIjSaIjEE");
    auto* begin = Find<bool(u64, u64)>(lib, "_ZN4Core11GeometryOwn5BeginEmm"); auto* draw = Find<G::Counted()>(lib, "_ZN4Core11GeometryOwn4DrawEv");
    auto* before_colour = Find<void()>(lib, "_ZN4Core11GeometryOwn12BeforeColourEv"); auto* after = Find<void()>(lib, "_ZN4Core11GeometryOwn5AfterEv");
    auto* faults = Find<void(u32)>(lib, "_ZN4Core11GeometryOwn9SetFaultsEj"); auto* note_view = Find<void(int, u64, u64)>(lib, "_ZN4Core12NativeDevice8NoteViewENS0_4KindEmm");
    auto* view_image = Find<bool(u64, Core::Vkb::ViewImage&)>(lib, "_ZN4Core3Vkb12ViewImageForEmRNS0_9ViewImageE");
    auto* attach = Find<bool(u64, vk::Format, vk::CommandBuffer, Core::Vkb::Attachment&)>(lib, "_ZN4Core3Vkb13AttachmentForEmN2vk6FormatENS1_13CommandBufferERNS0_10AttachmentE");
    port.StartStream();
    Check(on(), "the pass is switched on");
    // the programs, as the game's backend hands them over when it has made one
    {
        const geometry::live::Recompiled all{set};
        u32 kept = 0;
        for (u32 n = 0; n < all.programs.size(); ++n) {
            const auto& j = all.programs[n];
            if (!all.Unknown(n).empty()) continue;
            auto code = all.Code(n);
            const auto records = all.Records()[n];
            G::Program p;
            const auto stage = [&](G::Program::Stage& to, const geometry::StageInputs& in, std::vector<u32>& words, u32 hash) {
                to.hash = hash, to.spirv = std::move(words), to.images = in.images, to.samplers = in.samplers;
                for (const auto& b : in.buffers) to.buffers.emplace_back(b.kind == geometry::BufferKind::Constants ? G::Program::Reads::Constants : b.kind == geometry::BufferKind::Stream ? G::Program::Reads::Stream : G::Program::Reads::Nothing, b.slot);
            };
            const auto name = all.Name(n);
            stage(p.vertex, records.vertex, code.vertex, name.vertex), stage(p.pixel, records.pixel, code.pixel, name.pixel);
            p.instanced = j["indirect"], p.colour_formats = code.colour_formats, p.depth_format = code.depth_format;
            p.depth_clamp = code.depth_clamp, p.depth_clip = code.depth_clip, p.negative_one_to_one = code.negative_one_to_one, p.provoking_first = code.provoking_first;
            keep(std::move(p)), ++kept;
        }
        std::printf("programs: %zu in the dataset, %u handed over\n", all.programs.size(), kept);
    }
    const auto report = [&]() -> nlohmann::json { const auto it = g_endpoints.find("/gbuffer_own"); return it != g_endpoints.end() ? nlohmann::json::parse(it->second({}).get<std::string>()) : nlohmann::json{}; };
    Check(!report().is_null(), "the pass reports");

    std::array<Core::Vkb::ViewImage, Views> target;
    render::gpu::HostBuffer up, down;
    const auto parts = [&] {
        std::array<vk::BufferImageCopy, Targets> at;
        for (u32 t = 0; t < Targets; ++t) {
            const auto& v = target[std::min(t, Colours)];
            const auto aspect = t < Colours ? vk::ImageAspectFlagBits::eColor : t == Colours ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eStencil;
            at[t] = {.bufferOffset = u64{v.width} * v.height * 4 * t, .imageSubresource = {aspect, v.range.baseMipLevel, v.range.baseArrayLayer, 1}, .imageExtent = {v.width, v.height, 1}};
        }
        return at;
    };
    const auto recorded = [&](const dataset::Frame& f, const char* when) {
        const auto& s = f.line["snapshots"][when];
        Shot x;
        for (u32 t = 0; t < Colours; ++t) x[t] = set.Bytes(dataset::Set::Of(s[t]["piece"]));
        const auto z = set.Bytes(dataset::Set::Of(s[7]["piece"]));
        const std::size_t n = s[7]["size"][0].get<std::size_t>() * s[7]["size"][1].get<std::size_t>();
        x[Colours].assign(z.begin(), z.begin() + n * 4), x[Colours + 1].assign(z.end() - n, z.end());
        return x;
    };
    const auto write = [&](const Shot& x) {
        const auto at = parts();
        for (u32 t = 0; t < Targets; ++t) std::memcpy(up.As<u8>() + at[t].bufferOffset, x[t].data(), x[t].size());
        d.Run([&](vk::CommandBuffer cb) {
            headless::Device::Everything(cb);
            for (u32 t = 0; t < Targets; ++t) cb.copyBufferToImage(up.Handle(), target[std::min(t, Colours)].image, vk::ImageLayout::eGeneral, at[t]);
            headless::Device::Everything(cb);
        });
    };
    const auto read = [&] {
        const auto at = parts();
        d.Run([&](vk::CommandBuffer cb) {
            headless::Device::Everything(cb);
            for (u32 t = 0; t < Targets; ++t) cb.copyImageToBuffer(target[std::min(t, Colours)].image, vk::ImageLayout::eGeneral, down.Handle(), at[t]);
            headless::Device::Everything(cb);
        });
        Shot x;
        const u64 n = u64{target[0].width} * target[0].height;
        for (u32 t = 0; t < Targets; ++t) { const u8* from = down.As<u8>() + at[t].bufferOffset; x[t].assign(from, from + n * (t == Colours + 1 ? 1 : 4)); }
        return x;
    };

    constexpr u32 RunUp = 34; // (frames in a row before the game stops preparing what only this pass reads: render::StreakToTake, 30)
    std::ofstream asked;
    if (const char* to = std::getenv("ASKED"); to != nullptr && corrupt == 0) asked.open(to, std::ios::trunc);
    bool asking = false;
    u32 frames = 0;
    u64 same = 0, explained = 0, differ = 0;
    for (const auto& [order, runs] : set.memory) {
        port.Put(runs);
        const auto found = std::find_if(set.passes.begin(), set.passes.end(), [&](const auto& p) { return dataset::Set::Order(p.line, "memory_batches") == order; });
        if (found == set.passes.end()) continue;
        const dataset::Frame& f = *found;
        const std::string at = "frame " + std::to_string(f.Number());
        g_now = {&f, nullptr};
        const u64 scene = f.line["scene"], view = f.line["view"], record = f.line["frame_view"], rd = f.line["rd"], last_order = dataset::Set::Order(f.line, "memory_pass");
        const auto at_the_pass = [&] { // (what was written from the batches to the pass, the next frame's cull among it)
            for (auto it = set.memory.upper_bound(order); it != set.memory.end() && it->first <= last_order; ++it) if (const std::string why = memory.Overlay(set.Runs(it->second), set.pieces); !why.empty()) Library::End(why);
        };
        Shot start = recorded(f, "before");
        { Shot cleared = recorded(f, "cleared"); start[Colours] = cleared[Colours], start[Colours + 1] = cleared[Colours + 1]; } // (the colours are cleared behind the game's depth passes, the depth ahead of them)
        std::array<u64, Views> texture{};
        const Shot theirs = recorded(f, "after");
        bool taken = false, returned = false, ours = false;
        G::Counted drawn;
        const auto step = [&] { // one frame of the game
            std::vector<u32> rest, complete;
            if (up.Handle()) write(start);
            look(scene,view);
            taken=take(rest);
            // The recording contains a full list. Model what the scene
            // thread would prepare using only the actual Take decision.
            // Keep the full list independent as an exit-state oracle.
            alignas(16) std::array<u8,0xa50> copy;
            std::vector<u64> shared;
            u64 key=record;
            lighting::GeometryExit expected;
            if (taken && nativeExit) {
                std::set<u64> retained;
                auto list=R<u64>(view+0x1b0);
                for (auto index:rest) retained.insert(R<u64>(list+16ull*index));
                const auto heads=R<u64>(record+0x478);
                const auto size=R<u32>(record+0x480);
                for (u32 j=0;j<size;++j) {
                    const auto b=R<u64>(heads+8ull*j);
                    if (retained.contains(R<u64>(b+0x70))) shared.push_back(b);
                    expected.Shared(j,(R<u16>(b+0x66)&4)!=0,R<u64>(b+0x20)!=0,R<u64>(b+0x38)!=0);
                }
                expected.secondary=R<u32>(record+0x6d8)!=0;
                std::memcpy(copy.data(),reinterpret_cast<const void*>(record),copy.size());
                const auto ptr=reinterpret_cast<u64>(shared.data());
                const u32 n=shared.size();
                std::memcpy(copy.data()+0x478,&ptr,sizeof ptr);
                std::memcpy(copy.data()+0x480,&n,sizeof n);
                key=reinterpret_cast<u64>(copy.data());
            }
            ready(scene,view,key,false);
            returned=settle(complete);
            at_the_pass();
            std::set<std::tuple<bool, u64, u64>> looked;
            if (asking) { const std::scoped_lock lock{g_lookup}; g_asked = &looked; }
            ours = begin(rd, key);
            if (nativeExit) {
                const auto* actual=getExit(key);
                if (ours && taken && !returned) {
                    Check(actual && actual->Lit()==expected.Lit() &&
                          actual->Stencil(32)==expected.Stencil(32) &&
                          actual->Binding(false)==expected.Binding(false) &&
                          actual->Binding(true)==expected.Binding(true) && !getExit(record),
                          at+": exit differs from complete preparation");
                    if (actual) ++checkedExits;
                } else Check(!actual,at+": stale exit on original preparation");
            }
            if (ours) drawn = draw();
            else before_colour(), after(); // (here the game draws)
            port.Submit();
            if (asking) { const std::scoped_lock lock{g_lookup}; g_asked = nullptr; }
            if (asking) Told(asked, f.Number(), "g-buffer", looked);
            memory.Lift();
        };
        const auto missing = memory.Guarded([&] {
            { // the frame's targets (the game has more than one set and changes between them)
                at_the_pass();
                const u64 ctx = R<u64>(rd + 0x2d8);
                for (u32 v = 0; v < Views; ++v) {
                    const u64 object = R<u64>(v < Colours ? ctx + 0x4488 + 8ull * v : ctx + 0x44d0);
                    texture[v] = R<u64>(R<u64>(object + 0x30) + 0x10);
                    const auto& was = f.line["snapshots"]["after"][v < Colours ? v : 7];
                    note_view(v < Colours ? COLOUR_KIND : VIEW_KIND, object, object + 0x40);
                    const u64 id = R<u64>(object + 0x10);
                    Core::Vkb::Attachment a;
                    const bool there = view_image(id, target[v]) && attach(id, target[v].format, {}, a);
                    Check(there && id == was["view"].get<u64>() && static_cast<u32>(target[v].format) == was["format"].get<u32>() && target[v].width == was["size"][0].get<u32>() && target[v].height == was["size"][1].get<u32>(),
                          at + ": target " + Names[v] + " is the recorded one");
                }
                memory.Lift();
                port.Submit(); // (the images as they are made)
                if (failed != 0) Library::End("no targets");
            }
            if (frames == 0) {
                const u64 bytes = u64{target[0].width} * target[0].height * 4 * Targets;
                if (!up.Make(d.vma, bytes, render::gpu::HostBuffer::For::Writing) || !down.Make(d.vma, bytes, render::gpu::HostBuffer::For::Reading)) Library::End("no targets");
                for (u32 i = 0; i < RunUp; ++i) step();
                Check(ours && taken && !returned, at + ": after " + std::to_string(RunUp) + " frames the game prepares nothing more for this pass");
            }
            for (u32 i = 0; i < 3; ++i) { step(); Check(ours, at + ": drawn by ours"); } // (a jump to another frame may bring a body the last plan did not have: the game still prepares it, and ours draws)
        });
        if (missing) { char hex[32]; std::snprintf(hex, sizeof hex, "%llx", static_cast<unsigned long long>(*missing)); Check(false, at + ": memory that is not in the dataset was read: " + hex); break; }
        if (frames == 0 && corrupt == 0) {
            const Shot right = read();
            const auto with = [&](u32 bits, u32 count) { const auto no = memory.Guarded([&] { faults(bits); for (u32 i = 0; i < count; ++i) step(); faults(0); }); Check(!no, at + ": faults " + std::to_string(bits) + " do not fault"); };
            // a plan that is refused: the preparation is asked for in the same frame and the game draws
            auto x = report();
            with(fault::Refuse, 1);
            auto y = report();
            Check(taken && returned && !ours, at + ": a refused plan gives the frame back to the game, its preparation completed");
            Check(y["bypass"]["completed_refused"].get<u64>() == x["bypass"]["completed_refused"].get<u64>() + 1 && y["bypass"]["lost_frames"] == x["bypass"]["lost_frames"], at + ": and no frame is lost");
            with(0, RunUp);
            Check(ours && taken && !returned, at + ": ours again after the refusal");
            // a plan that cannot be used when the pass comes: nobody else can draw the frame, so it is planned again
            x = report();
            with(fault::Late, 1);
            y = report();
            Check(taken && ours && y["bypass"]["planned_again"] != x["bypass"]["planned_again"], at + ": a plan lost at the pass is made again and drawn");
            const Diff late = Compare(read(), right);
            Check(late.texels == 0 && y["bypass"]["lost_frames"] == x["bypass"]["lost_frames"], at + ": with the same picture, " + std::to_string(late.texels) + " texels differ");
            // wrong on purpose: every target has to show at least one of them
            std::array<u64, Targets> seen{};
            for (const u32 bits : {fault::PreviousCamera, fault::Eye, fault::Draws, fault::Stencil}) {
                with(bits, 1);
                const Diff w = Compare(read(), right);
                std::printf("  wrong on purpose (%u): %llu texels: %s\n", bits, static_cast<unsigned long long>(w.texels), Text(w).c_str());
                Check(ours && w.texels != 0, at + ": fault " + std::to_string(bits) + " is seen");
                for (u32 t = 0; t < Targets; ++t) seen[t] += w.by[t];
            }
            for (u32 t = 0; t < Targets; ++t) Check(seen[t] != 0, std::string{"a wrong "} + Names[t] + " would be seen");
            with(0, RunUp);
            Check(ours && taken && !returned, at + ": ours again after the faults");
        }
        if (corrupt != 0) (void)memory.Guarded([&] { faults(corrupt), step(), faults(0); });
        if (asked.is_open()) (void)memory.Guarded([&] { asking = true, step(), asking = false; });
        const Shot mine = read();
        const Diff w = Compare(mine, theirs);
        const auto word = told.find(f.Number());
        const std::string wrong = verdicts::Wrong(w.texels, Print(mine), Print(theirs), word != told.end() ? &word->second : nullptr);
        Check(wrong.empty(), "the picture, " + at + ": " + wrong + (wrong.empty() ? "" : " (" + Text(w) + ")"));
        if (!corrupt && wrong.empty() && connected::Directory()) {
            for (u32 t = 0; t < Colours; ++t) connected::Write(f.Number(), "surface", texture[t], mine[t]);
            auto z = mine[Colours];
            z.insert(z.end(), mine.back().begin(), mine.back().end());
            connected::Write(f.Number(), "depth", texture[Colours], z);
        }
        ++(w.texels == 0 ? same : wrong.empty() ? explained : differ);
        std::printf("%s: %u draws, %llu texels differ from the game's: %s\n", at.c_str(), drawn.draws, static_cast<unsigned long long>(w.texels), Text(w).c_str());
        ++frames;
        if (corrupt != 0) break;
    }
    if (corrupt != 0) std::printf("%s with a fault on purpose: %u checks, %u failed\n", failed != 0 ? "FAIL" : "PASS", checks, failed), std::fflush(stdout), std::_Exit(failed != 0);
    const auto r = report();
    const u64 drawn = r["frames"]["drawn_by_ours"], depth = r["gpu"]["our_depth"]["n"], colour = r["gpu"]["our_colour"]["n"];
    std::printf("frames drawn by ours %llu, timed by the GPU %llu (depth), %llu (colour); refused %s; lost %s; bypass %s\n", static_cast<unsigned long long>(drawn), static_cast<unsigned long long>(depth), static_cast<unsigned long long>(colour), r["refused"].dump().c_str(),
                r["lost"].dump().c_str(), r["bypass"].dump().c_str());
    Check(drawn != 0 && colour + 8 >= drawn && depth + 8 >= drawn, "the GPU reports what was recorded");
    if (nativeExit) {
        Check(checkedExits && checkedExits==r["bypass"]["native_exits"].get<u64>(),"no proven camera exits");
        std::printf("camera exits compared with full preparation %u\n",checkedExits);
    }
    Check(r["lost"]["buffers"] == 0 && r["lost"]["draws_left_out"] == 0 && r["bypass"]["lost_frames"] == 0, "nothing was left out, no frame lost");
    Check(frames == set.passes.size(), "every recorded frame was drawn: " + std::to_string(frames) + " of " + std::to_string(set.passes.size()));
    std::printf("pictures, all seven targets: %llu the game's bit for bit, %llu exactly the ones the replay explains, %llu neither; lookups not in the dataset: %llu\n", static_cast<unsigned long long>(same), static_cast<unsigned long long>(explained),
                static_cast<unsigned long long>(differ), static_cast<unsigned long long>(g_not_there.load()));
    std::printf("%s the G-buffer of the running game's path over a dataset: %u frames, %u checks, %u failed\n", failed == 0 && frames != 0 ? "PASS" : "FAIL", frames, checks, failed);
    std::fflush(stdout), std::_Exit(failed != 0 || frames == 0);
}
