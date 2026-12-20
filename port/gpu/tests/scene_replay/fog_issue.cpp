// SPDX-License-Identifier: GPL-2.0-or-later
// Loaded after libtlggpu, so every stream operation below (including Hazard)
// resolves to the library under test. The replay supplies the Vulkan commands
// instead of the game's context decoder. Keep jobs in a local sink, never in
// the game's submission queue.
#include "native/fog_live/issue.h"
#include "native/native_vkb.h"
#include <string_view>
#include <type_traits>

namespace S = Core::Vkb::Stream;
using Result = Core::Vkb::Compute::DispatchResult;
using Outcome = Core::Vkb::Graphics::DrawOutcome;
using Core::FogOwn::IssuePrivate;

// AO draws and computes both use the graphics queue. Test the same helpers that
// publish their jobs and write their target/context stamps. Each failed site
// must leave the preceding command alone, then allow one legacy replacement.
template<S::Work Kind, class Enqueue>
static bool GraphicsRollback(S::Splice& sink, Enqueue add) {
    constexpr bool draw = Kind == S::Work::Draw;
    constexpr auto other = draw ? S::Work::Dispatch : S::Work::Draw;
    using Answer = std::conditional_t<draw, Core::Vkb::Graphics::DrawResult, Result>;
    using Core::FramePasses::IssuePrivate;
    for (int fault = 0; fault <= 9; ++fault) {
        add(other, 0);
        const auto* prior = sink.jobs.front().get();
        unsigned effects = 0;
        const auto attempt = [&](int f) {
            return IssuePrivate<Kind>(0, [&] {
                if (f == 0) return Answer{};
                if (f == 1) return Answer{.outcome = Outcome::Dropped};
                if (f == 2) add(S::Work::Upload, 0);
                else add(f == 3 ? other : Kind, f == 4 ? 1 : 0);
                if (f == 5) add(other, 0);
                if (f == 6) add(Kind, 0);
                if (f == 7) return Answer{.outcome = Outcome::Dropped};
                if (f == 8) {
                    if constexpr (!draw) return Answer{.outcome = Outcome::Recorded, .killed = true};
                    else return Answer{.outcome = Outcome::Accepted};
                }
                return Answer{.outcome = Outcome::Recorded};
            }, [&] { ++effects; }, f == 9);
        };
        const char* refused = attempt(fault);
        if (!refused || effects || S::Staging() || sink.jobs.size() != 1 || sink.jobs.front().get() != prior) return false;
        if (fault == 9 && std::string_view(refused) != "exercise_discard") return false;
        add(Kind, 0);
        if (attempt(10) || effects != 1 || S::Staging() || sink.jobs.size() != 3 ||
            sink.jobs[1]->work != Kind || sink.jobs[2]->work != Kind || sink.jobs[2]->queue != 0) return false;
        sink.jobs.clear();
    }
    return true;
}

extern "C" bool FogRollback() {
    S::Splice sink;
    S::SinkTo(&sink);
    struct Reset { ~Reset() { S::SinkTo(nullptr); } } reset;
    auto add = [](S::Work work, u32 queue) {
        Core::Vkb::QueueScope scope(queue);
        S::Defer(work, [](vk::CommandBuffer) {});
    };
    if (!GraphicsRollback<S::Work::Draw>(sink, add) || !GraphicsRollback<S::Work::Dispatch>(sink, add)) return false;
    const auto* badQueue = IssuePrivate(0, [] { return Result{}; }, [] {});
    if (!badQueue || std::string_view(badQueue) != "unknown_queue") return false;
    for (u32 queue : {3u, 4u, 5u}) {
        u32 effects = 0;
        const auto run = [&](int fault) {
            return IssuePrivate(queue, [&] {
                if (fault == 0) return Result{};
                if (fault == 1) return Result{.outcome = Outcome::Dropped};
                if (fault == 2) return Result{.outcome = Outcome::Recorded, .killed = true};
                if (fault == 3) add(S::Work::Copy, queue);
                if (fault >= 4) add(S::Work::Dispatch, fault == 4 ? queue + 1 : queue);
                if (fault == 5) add(S::Work::Dispatch, queue);
                if (fault == 6) return Result{.outcome = Outcome::Dropped};
                return Result{.outcome = Outcome::Recorded};
            }, [&] { ++effects; });
        };
        for (int fault = 0; fault <= 6; ++fault) {
            const auto before = sink.jobs.size();
            if (!run(fault) || effects != before || S::Staging() || sink.jobs.size() != before) return false;
            if (run(7) || effects != before + 1 || S::Staging() || sink.jobs.size() != before + 1 ||
                sink.jobs.back()->queue != queue) return false;
        }
        if (!S::StageBegin()) return false;
        add(S::Work::Copy, queue);
        const bool kept = run(7) && S::Staging() && S::StagedJobs() == 1;
        if (S::StageDiscard() != 1 || !kept) return false;
        sink.jobs.clear();
    }
    return true;
}

// Model the prior graphics depth write separately. Recording only, never submitted.
extern "C" bool FogDepth(vk::CommandBuffer cb, vk::Image depth, vk::ImageView view, bool omit) {
    S::Hazard(cb, {S::ImageUse(depth, true)}, S::Agent::Graphics);
    const vk::RenderingAttachmentInfo attachment{.imageView = view, .imageLayout = vk::ImageLayout::eGeneral,
        .loadOp = vk::AttachmentLoadOp::eClear, .storeOp = vk::AttachmentStoreOp::eStore};
    cb.beginRendering({.renderArea = {{0, 0}, {320, 180}}, .layerCount = 1, .pDepthAttachment = &attachment});
    cb.endRendering();
    return omit || S::Hazard(cb, {S::ImageUse(depth, false)}, S::Agent::Compute);
}

// Omit one wait at a time only while recording the negative controls.
using Images = std::vector<std::pair<vk::Image, bool>>;
using Command = std::function<void(vk::CommandBuffer)>;
extern "C" bool FogRecord(vk::CommandBuffer cb, const Images* images, const Command* commands, u32 omit, int rollback) {
    S::Splice sink;
    S::SinkTo(&sink);
    struct Reset { ~Reset() { S::SinkTo(nullptr); } } reset;
    for (int i = 0; i < 3; ++i) {
        std::vector<S::Use> uses;
        for (const auto& [image, write] : images[i]) uses.push_back(S::ImageUse(image, write));
        auto enqueue = [&] {
            Core::Vkb::QueueScope q(3);
            S::DeferDeclared(S::Work::Dispatch, uses, [&, i, uses](vk::CommandBuffer cmd) {
                if (omit != u32(i)) S::Hazard(cmd, uses, S::Agent::Compute);
                commands[i](cmd);
            });
        };
        int effects = 0;
        const char* refused = IssuePrivate(3, [&] {
            enqueue();
            return Result{.outcome = i == rollback ? Outcome::Dropped : Outcome::Recorded};
        }, [&] { ++effects; });
        if (i == rollback) {
            if (!refused || std::string_view(refused) != "dropped" || effects || sink.jobs.size() != size_t(i)) return false;
            enqueue(); // replay the original captured dispatch exactly once at the failed site
        } else if (refused || effects != 1) return false;
        if (sink.jobs.size() != size_t(i+1) || sink.jobs.back()->queue != 3) return false;
    }
    for (auto& job : sink.jobs) job->Run(cb);
    return true;
}
