// SPDX-License-Identifier: GPL-2.0-or-later
#include "native/shadps4/video_core/renderer_vulkan/vk_common.h"
#include "geometry_live/capture.h"
#include <algorithm>
#include <cstdlib>
#include <mutex>
#include <string_view>
#include "native/native_draw.h"
#include "native/native_guest.h"
#include "native/native_vkb_graphics.h"
#include "scene_replay/draw_tap.h"
#include "scene_replay/recorder.h"
#include "shadow_live/capture.h"

namespace Core::GeometryCapture {
using Core::SceneCapture::DrawSink;
using Core::SceneCapture::json;
using Core::SceneCapture::Recorder;
using NativeGuest::R;
namespace {
// TLG_SCENE_CAPTURE_FORWARD=4 keeps both S16 references and S21 in one
// burst. Mode 5 adds fog application and the following decal draws.
bool ConnectedCapture() {
    static const bool both=[] {
        const auto* p=std::getenv("TLG_SCENE_CAPTURE_FORWARD");
        return p && (std::string_view(p)=="4" || std::string_view(p)=="5") && Core::SceneCapture::EffectsOn();
    }();
    return both;
}
template <class F>
bool Guarded(F&& fn) {
    return NativeDraw::GuardedCall([](void* p) { (*static_cast<std::remove_reference_t<F>*>(p))(); }, &fn);
}
struct Shot {
    std::shared_ptr<Core::SceneCapture::Frame> frame = std::make_shared<Core::SceneCapture::Frame>();
    u64 view{}, frame_view{};
    DrawSink depth, colour;
};
std::mutex g_m;
std::vector<std::unique_ptr<Shot>> g_culled, g_batched; ///< (g_m) the next frame's cull comes before this one's pass
std::unique_ptr<Shot> g_drawing;                        ///< the render thread's
struct HdrWatch { u64 view{}, target{}; u32 mode{}; };
thread_local HdrWatch hdr;
void GiveUp(std::unique_ptr<Shot> s, const std::string& why) {
    Recorder::Instance().GiveUp(s->frame, why);
    ShadowCapture::Release();
}
std::unique_ptr<Shot> Take(std::vector<std::unique_ptr<Shot>>& from, u64 Shot::* which, u64 value) { // (the oldest: they come in order)
    const std::scoped_lock lock{g_m};
    const auto it = std::find_if(from.begin(), from.end(), [&](const auto& x) { return (*x).*which == value; });
    if (it == from.end()) return nullptr;
    auto s = std::move(*it);
    from.erase(it);
    return s;
}
/// The bound targets' engine views: seven colours, depth
std::array<u64, 8> Targets(u64 rd) {
    std::array<u64, 8> v{};
    (void)Guarded([&] {
        const u64 ctx = R<u64>(rd + 0x2d8);
        const auto id = [](u64 object) { return object != 0 ? R<u64>(object + 0x10) : 0; };
        for (u32 i = 0, n = std::min(R<u32>(ctx + 0x4484), 7u); i < n; ++i) v[i] = id(R<u64>(ctx + 0x4488 + 8ull * i));
        v[7] = id(R<u64>(ctx + 0x44d0));
    });
    return v;
}
void Snapshot(Shot& s, u64 rd, const char* name) {
    Core::Vkb::Graphics::FlushBatch(); // (what is drawn so far goes into the stream first)
    const auto v = Targets(rd);
    if (const std::string why = Recorder::Instance().Snapshot(s.frame, name, v); !why.empty()) s.frame->line["snapshot_failed"] = why;
}
void Open(DrawSink& sink) {
    sink.keep = [](const void* p, u64 n) { return Recorder::Instance().Keep(p, n); };
    Core::SceneCapture::t_draws = &sink;
}
std::string SinkText(const DrawSink& s) {
    json samplers = json::array();
    for (const auto& [id, j] : s.samplers) samplers.push_back({id, j});
    return json{{"draws", s.draws}, {"states", s.states}, {"samplers", std::move(samplers)}}.dump();
}
} // namespace
bool On() {
    return Core::SceneCapture::On();
}
void NoteCull(u64 scene, u64 frame, u64 burst) {
    u64 view = 0;
    if (!Guarded([&] { view = R<u64>(scene + 0x1bb28); }) || view == 0) return;
    if (auto old = Take(g_culled, &Shot::view, view)) GiveUp(std::move(old), "its batches never came here");
    auto s = std::make_unique<Shot>();
    s->view = view;
    s->frame->line = {{"n", frame}, {"pass", "gbuffer"}, {"burst", burst}, {"scene", scene}, {"view", view}};
    ShadowCapture::Hold();
    const std::scoped_lock lock{g_m};
    g_culled.push_back(std::move(s));
}
void NoteBatches(u64 view, u64 frame_view) {
    if (auto old = Take(g_batched, &Shot::frame_view, frame_view)) GiveUp(std::move(old), "its pass never came here");
    auto s = Take(g_culled, &Shot::view, view);
    if (s == nullptr) return;
    s->frame_view = frame_view, s->frame->line["frame_view"] = frame_view;
    Recorder::Instance().TakeMemory(*s->frame, "memory_batches");
    const std::scoped_lock lock{g_m};
    g_batched.push_back(std::move(s));
}
void BeforeDepth(u64 rd, u64 frame_view) {
    hdr={};
    g_drawing = Take(g_batched, &Shot::frame_view, frame_view);
    Recorder::Instance().FrameLit(g_drawing != nullptr ? std::optional<u64>{g_drawing->frame->line["n"].get<u64>()} : std::nullopt);
    if (g_drawing == nullptr) return;
    Snapshot(*g_drawing, rd, "cleared");
    Open(g_drawing->depth);
}
void BeforeColour(u64 rd, u64, u64 env_texture, bool velocity) {
    if (g_drawing == nullptr) return;
    Core::SceneCapture::t_draws = nullptr;
    Snapshot(*g_drawing, rd, "before");
    json& line = g_drawing->frame->line;
    line["rd"] = rd, line["env_texture"] = env_texture, line["velocity"] = velocity, line["ctx"] = R<u64>(rd + 0x2d8);
    Open(g_drawing->colour);
}
void MaskStep(u64 view,u64 target,u64 depth,u32 slot,bool shade) {
    Recorder::Instance().MaskStep(view,target,depth,slot,shade);
}
void MaskBoundary(u64 view, u64 attachment, bool before) { Recorder::Instance().MaskBoundary(view, attachment, before); }
bool GroupsOn() { return Core::SceneCapture::GroupsOn(); }
bool EffectsOn() { return Core::SceneCapture::EffectsOn(); }
bool FogDraws() {
    static const bool capture=[] {
        const auto* p=std::getenv("TLG_SCENE_CAPTURE_FORWARD");
        return p && std::string_view(p)=="5" && Core::SceneCapture::EffectsOn();
    }();
    return capture;
}
void Late(u64 view,const char* name,u64 object,u32 mode,Tap tap,bool list,bool planned) {
    if(!Core::SceneCapture::GroupsOn()) return;
    static thread_local std::unique_ptr<DrawSink> sink;
    if (tap==Tap::None && ConnectedCapture()) {
        // Both sample calls are on this thread. Keep separate boundaries
        // for item and fullscreen work. Only the changing interval is tapped.
        if (std::string_view(name)=="fullscreen21") tap=Tap::Start;
        if (std::string_view(name)=="transparent21") tap=Tap::Finish;
    }
    if(tap==Tap::Finish && sink) Core::SceneCapture::t_draws=nullptr;
    u64 id{};
    if(object) Guarded([&]{
        if(list) object=R<u32>(object+0x80) ? R<u64>(object+0x50) : 0;
        if(object) id=R<u64>(object+0x10);
    });
    auto& r=Recorder::Instance();
    const bool paired=r.LateBoundary(view,name,id,mode);
    if(std::string_view(name)=="ui28" && EffectsOn())
        hdr=paired ? HdrWatch{view,0,mode} : HdrWatch{};
    if(tap==Tap::Start && paired && !Core::SceneCapture::t_draws) {
        sink=std::make_unique<DrawSink>();
        Open(*sink);
    } else if(tap==Tap::Finish) {
        auto done=std::move(sink);
        if(!paired || !done) return;
        Core::SceneCapture::Wanted w;
        for(auto [at,bytes]:done->buffers) w.buffers.push_back({at,bytes});
        w.textures.assign(done->textures.begin(),done->textures.end());
        auto ref=json::parse(SinkText(*done));
        ref["unread"]=done->unread;
        if (planned) ref["planned_smaa"]=true;
        r.LateInputs(view,name,std::move(ref),std::move(w));
    }
}
bool BeginHdr(u64 ctx) {
    if(!hdr.view || hdr.target || Core::SceneCapture::t_draws)return false;
    u64 source{},target{};
    if(!Guarded([&]{
        const auto rd=R<u64>(NativeGuest::Global(0x0689eed8));
        if(!rd || R<u64>(rd+0x2d8)!=ctx || !R<u8>(rd+0x18a51) || R<u64>(rd+0x8930))return;
        const auto ps=R<u64>(rd+0xff8),vs=R<u64>(rd+0x838);
        if(!ps || !vs || R<u64>(ctx+0x4690)!=ps || R<u64>(ctx+0x4698)!=vs || !R<u32>(ctx+0x4484))return;
        source=R<u64>(ctx+0x980);
        target=R<u64>(ctx+0x4488);
    }) || !source || !target)return false;
    hdr.target=target;
    Late(hdr.view,"hdrRead",source,hdr.mode);
    Late(hdr.view,"hdrBefore",target,hdr.mode,Tap::Start);
    return true;
}
void EndHdr() {
    const auto done=hdr;
    hdr={};
    Late(done.view,"hdrAfter",done.target,done.mode,Tap::Finish);
}
void ForwardBoundary(u64 rd, u64 view, bool second, bool after) {
    static const int enabled=[] {
        const auto* p=std::getenv("TLG_SCENE_CAPTURE_FORWARD");
        if (ConnectedCapture()) return 4;
        // 1 snapshots only, 2 sorted list bindings, 3 leading list bindings.
        return p && (p[0]=='1' || p[0]=='2' || p[0]=='3') && !p[1] && Core::SceneCapture::WholeOn() ? p[0]-'0' : 0;
    }();
    if (!enabled) return;
    static thread_local std::unique_ptr<DrawSink> sink;
    const bool record = enabled == 4 || (second ? enabled == 2 : enabled == 3);
    if (record && after && sink) Core::SceneCapture::t_draws=nullptr;
    auto ids=Targets(rd);
    ids[6]=ids[7]; // six colours, then depth with stencil
    const bool paired=Recorder::Instance().ForwardBoundary(view,
        second ? (after ? "after760" : "before760") : (after ? "after700" : "before700"),
        std::span<const u64>{ids.data(),7});
    if (!record) return;
    if (!after) {
        if (paired && !Core::SceneCapture::t_draws) {
            sink=std::make_unique<DrawSink>();
            Open(*sink);
        }
    } else if (auto done=std::move(sink); paired && done) {
        Core::SceneCapture::Wanted w;
        for (const auto& [address,bytes]:done->buffers) w.buffers.push_back({address,bytes});
        w.textures.assign(done->textures.begin(),done->textures.end());
        auto ref=json::parse(SinkText(*done));
        ref["unread"]=done->unread;
        Recorder::Instance().ForwardInputs(view,second,std::move(ref),std::move(w));
    }
}
void After(u64 rd, u64) {
    Core::SceneCapture::t_draws = nullptr;
    if (g_drawing == nullptr) return;
    auto s = std::move(g_drawing);
    Snapshot(*s, rd, "after");
    Recorder::Instance().TakeMemory(*s->frame, "memory_pass");
    json& line = s->frame->line;
    line["draws"] = {{"depth", s->depth.draws.size()}, {"colour", s->colour.draws.size()}};
    if (line.contains("snapshot_failed")) return GiveUp(std::move(s), "a target could not be copied: " + line["snapshot_failed"].get<std::string>());
    s->frame->texts.emplace_back("depth_draws", SinkText(s->depth));
    s->frame->texts.emplace_back("colour_draws", SinkText(s->colour));
    Core::SceneCapture::Wanted w;
    auto buffers = s->depth.buffers;
    buffers.insert(s->colour.buffers.begin(), s->colour.buffers.end());
    auto textures = s->depth.textures;
    textures.insert(s->colour.textures.begin(), s->colour.textures.end());
    for (const auto& [address, bytes] : buffers) w.buffers.push_back({address, bytes});
    w.textures.assign(textures.begin(), textures.end());
    if (const std::string why = Recorder::Instance().Finish(s->frame, std::move(w)); !why.empty()) return GiveUp(std::move(s), why);
    ShadowCapture::Release();
}
} // namespace Core::GeometryCapture
