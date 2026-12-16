// SPDX-License-Identifier: GPL-2.0-or-later
#include "shadow_live/offline.h"

namespace shadow::live {
namespace {
struct Collect final : CommandSink {
    std::vector<Command>& to;
    explicit Collect(std::vector<Command>& t) : to(t) {}
    bool Submit(std::vector<Command>&& unit) override {
        to = std::move(unit);
        return true;
    }
};
std::string Text(const char* what, const Refusal& r) {
    return std::string(what) + CodeName(r.code) + ": " + r.detail;
}
} // namespace
std::string OfflineView::Make(const ViewFacts& v) {
    scene = std::make_unique<Scene>();
    if (const auto bad = Import(v, *scene)) return Text("facts refused: ", *bad);
    return MakeOver(v, *scene);
}
std::string OfflineView::MakeOver(const ViewFacts& v, const Scene& from) {
    commands.clear(), caster_objects.clear(), schedule.reset();
    auto sel = Select(from.snap, RequestOf(v, from));
    if (!ok(sel)) return Text("selection refused: ", std::get<Refusal>(sel));
    selection = std::get<Selection>(std::move(sel));
    for (const Key& k : selection.casters) caster_objects.push_back(v.objects[from.ObjectOf(k)].id);
    auto pass = Describe(from.snap, selection, from.target);
    if (!ok(pass)) return Text("plan refused: ", std::get<Refusal>(pass));
    return Finish(std::get<Pass>(std::move(pass)), from);
}
std::string OfflineView::Finish(Pass&& pass, const Scene& from) {
    commands.clear(), schedule.reset();
    auto made = Compile(std::move(pass), from.table, {});
    if (!ok(made)) return Text("unit refused: ", std::get<Refusal>(made));
    schedule = std::get<Schedule>(std::move(made));
    Unit unit{schedule};
    for (u32 i = 0; i < schedule->spans.size(); ++i) {
        auto chunk = RecordSpan(schedule, i);
        if (!ok(chunk)) return Text("unit refused: ", std::get<Refusal>(chunk));
        if (const auto bad = unit.Deliver(std::get<Chunk>(std::move(chunk)))) return Text("unit refused: ", *bad);
    }
    Collect sink{commands};
    if (const auto bad = unit.Commit(sink, Live{from.snap.Stamp().load, from.atlas})) return Text("unit refused: ", *bad);
    return {};
}
} // namespace shadow::live
