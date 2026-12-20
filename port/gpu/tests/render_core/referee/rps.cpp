// SPDX-License-Identifier: GPL-2.0-or-later
// The same frames planned by AMD's Render Pipeline Shaders (null runtime, no GPU) and by PlanFrame. Every change of access RPS finds between two passes has to be an order in ours,
// and every order of ours that comes from an image has to be one in RPS. RPS is not told about shared memory, parts of buffers and undeclared passes: the judge of plan.cpp covers those.
#include <cstring>
#include "rps/rps.h"
#include "recorded.h"
namespace {
using namespace cases;
Case g_case;
std::vector<RpsResourceDesc> g_desc;
std::vector<RpsImageView> g_image;
std::vector<RpsBufferView> g_buffer;
std::vector<RpsParamAttr> g_attr;
RpsTypeInfo g_types[2] = {{sizeof(RpsImageView), RPS_TYPE_IMAGE_VIEW}, {sizeof(RpsBufferView), RPS_TYPE_BUFFER_VIEW}};
std::vector<u32> g_ran; ///< the passes as RPS runs them
bool g_graphics(const PassDecl& p) { return std::any_of(p.uses.begin(), p.uses.end(), [](const PassUse& u) { return u.stage != Stage::Compute && u.stage != Stage::Indirect; }); }
void Ran(const RpsCmdCallbackContext* c) { g_ran.push_back(c->userTag); }
RpsAccessFlags Access(const PassUse& u, RpsShaderStageFlags& stages) {
    stages = RPS_SHADER_STAGE_NONE;
    switch (u.stage) {
    case Stage::Index: return RPS_ACCESS_INDEX_BUFFER_BIT;
    case Stage::Vertex: stages = RPS_SHADER_STAGE_VS; return RPS_ACCESS_SHADER_RESOURCE_BIT;
    case Stage::Indirect: return RPS_ACCESS_INDIRECT_ARGS_BIT;
    case Stage::Pixel: stages = RPS_SHADER_STAGE_PS; return RPS_ACCESS_SHADER_RESOURCE_BIT;
    case Stage::DepthTarget: return u.write ? RPS_ACCESS_DEPTH_WRITE_BIT : RPS_ACCESS_DEPTH_READ_BIT;
    case Stage::ColorTarget: return RPS_ACCESS_RENDER_TARGET_BIT;
    case Stage::Copy: return u.write ? RPS_ACCESS_COPY_DEST_BIT : RPS_ACCESS_COPY_SRC_BIT;
    default: stages = RPS_SHADER_STAGE_CS; return u.write ? RPS_ACCESS_UNORDERED_ACCESS_BIT : RPS_ACCESS_SHADER_RESOURCE_BIT;
    }
}
RpsResult Build(RpsRenderGraphBuilder b, const RpsConstant*, uint32_t) {
    std::vector<RpsResourceId> ids;
    for (u32 i = 0; i < g_case.things.size(); ++i) ids.push_back(rpsRenderGraphDeclareResource(b, g_case.things[i].name.c_str(), i, &g_desc[i]));
    std::size_t at = 0;
    for (u32 p = 0; p < g_case.passes.size(); ++p) {
        std::vector<RpsParameterDesc> d;
        std::vector<RpsVariable> args;
        for (const PassUse& u : g_case.passes[p].uses) {
            const Thing& t = g_case.Of(u.resource);
            RpsShaderStageFlags stages{};
            const RpsAccessFlags a = Access(u, stages);
            rpsInitParamAttrAccess(&g_attr[at], a, stages);
            RpsParameterDesc q{};
            q.typeInfo = g_types[t.image ? 0 : 1], q.attr = &g_attr[at], q.name = t.name.c_str(), q.flags = RPS_PARAMETER_FLAG_RESOURCE_BIT;
            if (t.image) {
                RpsImageView& v = g_image[at];
                v = {}, v.base.resourceId = ids[u.resource.index - 1], v.base.viewFormat = g_desc[u.resource.index - 1].image.format, v.componentMapping = RPS_RESOURCE_VIEW_COMPONENT_MAPPING_DEFAULT;
                const Part x = Both(g_case, u.resource, u.part, {});
                v.subresourceRange.baseMipLevel = static_cast<uint16_t>(x.mip), v.subresourceRange.mipLevels = static_cast<uint16_t>(x.mip_end - x.mip);
                v.subresourceRange.baseArrayLayer = x.layer, v.subresourceRange.arrayLayers = x.layer_end - x.layer;
                args.push_back(&v);
            } else {
                RpsBufferView& v = g_buffer[at];
                v = {}, v.base.resourceId = ids[u.resource.index - 1], v.offset = 0, v.sizeInBytes = t.units * Unit, v.stride = 4;
                args.push_back(&v);
            }
            d.push_back(q), ++at;
        }
        const RpsNodeDeclId decl = rpsRenderGraphDeclareDynamicNode(b, g_case.passes[p].name.c_str(), g_graphics(g_case.passes[p]) ? RPS_NODE_DECL_GRAPHICS_BIT : RPS_NODE_DECL_COMPUTE_BIT, d.data(), static_cast<uint32_t>(d.size()));
        if (rpsRenderGraphAddNode(b, decl, p, Ran, nullptr, RPS_CMD_CALLBACK_FLAG_NONE, args.data(), static_cast<uint32_t>(args.size())) == RPS_CMD_ID_INVALID) return RPS_ERROR_UNSPECIFIED;
    }
    return RPS_OK;
}
struct Change { u32 thing; RpsAccessFlags before, after; Part part; std::size_t place; }; ///< `place`: in front of this many passes
struct Theirs { bool ok{}; std::vector<Change> changes; std::vector<u32> order; };
Theirs Plan(RpsDevice dev) {
    Theirs out;
    std::size_t uses = 0;
    for (const PassDecl& p : g_case.passes) uses += p.uses.size();
    g_desc.assign(g_case.things.size(), {}), g_image.assign(uses, {}), g_buffer.assign(uses, {}), g_attr.assign(uses, {});
    for (std::size_t i = 0; i < g_case.things.size(); ++i) {
        const Thing& t = g_case.things[i];
        RpsResourceDesc& d = g_desc[i];
        d.temporalLayers = 1;
        if (t.image) d.type = RPS_RESOURCE_TYPE_IMAGE_2D, d.image.width = d.image.height = 64, d.image.arrayLayers = t.layers, d.image.mipLevels = t.mips, d.image.sampleCount = 1, d.image.format = t.depth ? RPS_FORMAT_D32_FLOAT : RPS_FORMAT_R16G16B16A16_FLOAT;
        else d.type = RPS_RESOURCE_TYPE_BUFFER, d.buffer.sizeInBytesLo = static_cast<uint32_t>(t.units * Unit);
    }
    const RpsScheduleFlags flags = RPS_SCHEDULE_DISABLE_DEAD_CODE_ELIMINATION_BIT | RPS_SCHEDULE_KEEP_PROGRAM_ORDER_BIT;
    RpsRenderGraphSignatureDesc sig{};
    sig.name = "frame";
    RpsRenderGraphCreateInfo ci{};
    const RpsQueueFlags q = RPS_QUEUE_FLAG_GRAPHICS | RPS_QUEUE_FLAG_COMPUTE | RPS_QUEUE_FLAG_COPY;
    ci.mainEntryCreateInfo.pSignatureDesc = &sig, ci.scheduleInfo.numQueues = 1, ci.scheduleInfo.pQueueInfos = &q, ci.scheduleInfo.scheduleFlags = flags;
    RpsRenderGraph graph{};
    if (rpsRenderGraphCreate(dev, &ci, &graph) != RPS_OK) return out;
    RpsRenderGraphUpdateInfo up{};
    up.gpuCompletedFrameIndex = RPS_GPU_COMPLETED_FRAME_INDEX_NONE, up.pfnBuildCallback = Build, up.scheduleFlags = flags, up.diagnosticFlags = RPS_DIAGNOSTIC_ENABLE_RUNTIME_DEBUG_NAMES;
    RpsRenderGraphDiagnosticInfo info{};
    if (rpsRenderGraphUpdate(graph, &up) == RPS_OK && rpsRenderGraphGetDiagnosticInfo(graph, &info, RPS_RENDER_GRAPH_DIAGNOSTIC_INFO_DEFAULT) == RPS_OK) {
        out.ok = true;
        std::size_t place = 0;
        for (uint32_t i = 0; i < info.numCommandInfos; ++i) {
            const RpsCmdDiagnosticInfo& c = info.pCmdDiagInfos[i];
            if (c.isTransition == 0) { ++place; continue; }
            const auto& x = c.transition;
            const char* name = info.pResourceDiagInfos[x.resourceIndex].name; // (its own numbers may differ from ours)
            for (u32 t = 0; t < g_case.things.size(); ++t) if (g_case.things[t].name == name) {
                Part p{};
                if (g_case.things[t].image) p.mip = x.range.baseMipLevel, p.mip_end = p.mip + x.range.mipLevels, p.layer = x.range.baseArrayLayer, p.layer_end = p.layer + x.range.arrayLayers;
                out.changes.push_back({t, x.prevAccess.accessFlags, x.nextAccess.accessFlags, p, place});
            }
        }
        out.order.resize(place);
    }
    rpsRenderGraphDestroy(graph);
    return out;
}
constexpr RpsAccessFlags Writes = RPS_ACCESS_UNORDERED_ACCESS_BIT | RPS_ACCESS_RENDER_TARGET_BIT | RPS_ACCESS_DEPTH_WRITE_BIT | RPS_ACCESS_COPY_DEST_BIT;
} // namespace
int main(int argc, char** argv) {
    const char* capture=std::getenv("TLG_TEST_LIGHTING_DISPATCHES");
    const u32 n = argc > 1 ? static_cast<u32>(std::atoi(argv[1])) : 1000;
    RpsDeviceCreateInfo dc{};
    RpsNullRuntimeDeviceCreateInfo nc{};
    nc.pDeviceCreateInfo = &dc;
    RpsDevice dev{};
    if (rpsNullRuntimeDeviceCreate(&nc, &dev) != RPS_OK) return std::puts("FAIL no RPS device"), 1;
    u64 frames = 0, refused = 0, changes = 0, missing = 0, ours = 0, unseen = 0, control = 0, around = 0, same_uav = 0;
    for (u32 seed = 0; seed <= n; ++seed) {
        g_case = seed == 0 ? (capture ? Recorded(capture) : Cave(3)) : Random(seed, {.plain = true}); // (three frames of the cave in a row: each starts from what the one before left)
        const auto made = PlanFrame(g_case.passes, g_case.table, {});
        const Theirs t = Plan(dev);
        if (!ok(made) || !t.ok || t.order.size() < g_case.passes.size()) { ++refused; std::printf("seed %u: %s, RPS %s (%zu of %zu passes)\n", seed, ok(made) ? "ours planned" : "ours refused", t.ok ? "planned" : "refused", t.order.size(), g_case.passes.size()); continue; }
        ++frames;
        const std::size_t extra = t.order.size() - g_case.passes.size(); // (its own first and last node, if it counts them)
        const std::size_t passes = g_case.passes.size();
        const FramePlan& plan = std::get<FramePlan>(made);
        std::vector<std::vector<bool>> after(passes, std::vector<bool>(passes));
        for (u32 j = 0; j < passes; ++j) for (const u32 a : plan.needs[j].after) { after[j][a - 1] = true; for (u32 k = 0; k + 1 < a; ++k) if (after[a - 1][k]) after[j][k] = true; }
        // theirs in ours: whoever used the part before the change, a write on either side, and whoever uses it next
        std::vector<std::vector<bool>> theirs(passes, std::vector<bool>(passes));
        for (const Change& c : t.changes) {
            if (((c.before | c.after) & Writes) == 0) continue;
            const std::size_t place = std::min(c.place - std::min(c.place, extra != 0 ? std::size_t{1} : std::size_t{0}), passes);
            const PassUse part{g_case.things[c.thing].key, Stage::Compute, false, c.part};
            const auto uses = [&](std::size_t p) { const PassUse* f = nullptr; for (const PassUse& u : g_case.passes[p].uses) if (u.resource == part.resource && Meet(g_case, u, part)) f = f == nullptr || u.write ? &u : f; return f; };
            for (std::size_t next = place; next < passes; ++next) {
                const PassUse* b = uses(next);
                if (b == nullptr) continue;
                for (std::size_t prev = place; prev-- > 0;) {
                    const PassUse* a = uses(prev);
                    if (a == nullptr || !(a->write || b->write) || !Meet(g_case, *a, *b)) continue;
                    ++changes, theirs[next][prev] = true;
                    if (!after[next][prev]) { ++missing; if (missing <= 5) std::printf("seed %u: RPS orders %s behind %s on %s, ours does not\n", seed, g_case.passes[next].name.c_str(), g_case.passes[prev].name.c_str(), g_case.things[c.thing].name.c_str()); }
                    if (a->write) break;
                }
                if (b->write || ((c.after & Writes) != 0)) break; // (every reader behind one change)
            }
        }
        // the comparison can fail: one order RPS shows, taken out of our plan, is missed unless another way leads there
        for (u32 j = 0; j < passes; ++j) for (const u32 a : plan.needs[j].after) if (theirs[j][a - 1]) {
            auto less = std::vector<std::vector<bool>>(passes, std::vector<bool>(passes));
            for (u32 y = 0; y < passes; ++y) for (const u32 x : plan.needs[y].after) if (y != j || x != a) { less[y][x - 1] = true; for (u32 k = 0; k + 1 < x; ++k) if (less[x - 1][k]) less[y][k] = true; }
            less[j][a - 1] ? ++around : ++control;
        }
        for (std::size_t j = 0; j < passes; ++j) for (std::size_t i = j; i-- > 0;) if (theirs[j][i]) for (std::size_t k = 0; k < i; ++k) if (theirs[i][k]) theirs[j][k] = true;
        for (u32 j = 0; j < passes; ++j) for (const u32 a : plan.needs[j].after) {
            ++ours;
            if (theirs[j][a - 1]) continue;
            bool uav = false; // (RPS gives two unordered writes, and two targets, in a row no change of access)
            for (const PassUse& x : g_case.passes[j].uses) for (const PassUse& y : g_case.passes[a - 1].uses) uav = uav || (x.write && y.write && x.stage == y.stage && x.resource == y.resource && Meet(g_case, x, y));
            if (uav) ++same_uav;
            else if (++unseen <= 5) std::printf("seed %u: ours orders %s behind %s, RPS shows no change there\n", seed, g_case.passes[j].name.c_str(), g_case.passes[a - 1].name.c_str());
        }
    }
    rpsDeviceDestroy(dev);
    std::printf("%llu frames, %llu not planned by both; RPS: %llu ordered pairs, %llu missing in ours; ours: %llu direct orders, %llu where RPS shows none (+ %llu writes of one kind in a row); one of ours taken out: %llu times missed, %llu times another way led there\n", static_cast<unsigned long long>(frames),
                static_cast<unsigned long long>(refused), static_cast<unsigned long long>(changes), static_cast<unsigned long long>(missing), static_cast<unsigned long long>(ours), static_cast<unsigned long long>(unseen), static_cast<unsigned long long>(same_uav), static_cast<unsigned long long>(control), static_cast<unsigned long long>(around));
    const bool good = refused == 0 && missing == 0 && frames == n + 1 && changes > n && control > n;
    std::printf("%s RPS as referee\n", good ? "PASS" : "FAIL");
    return good ? 0 : 1;
}
