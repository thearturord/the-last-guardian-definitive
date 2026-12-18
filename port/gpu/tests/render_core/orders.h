// SPDX-License-Identifier: GPL-2.0-or-later
// orders: a frame that goes out, a writer and the device, in every order their steps can take (each step is one call or one act; the calls are atomic, so there is nothing between them).
// What is true here is one word of memory; the device has to find in it what the plan was made from.
#pragma once
#include <string>
#include "render_core/flights.h"

namespace orders {
using namespace render;
enum class Writer { InPlace, InPlaceThenRenamed, GivesAway };
enum class Broken { Nothing, ReservedAfterSubmission, ClaimOverBeforeTheCopy, MarkAfterTheFacts };
struct Found {
    u64 orders{}, sent{}, refused_claims{}, wrong{};
    u64 between{}; ///< wrong, with the claim granted between the look at the plan and the word that it was submitted
    std::string first;
};
struct One {
    Writer writer;
    Broken broken;
    static constexpr int Steps[3] = {7, 4, 2};
    Found r;
    void Run(const std::string& order) {
        const Key k{1, 1, 1, Kind::Resource};
        const std::vector<PassDecl> passes{{"reads it", {{k, Stage::Compute, false, {}}}}};
        Flights f;
        struct { u64 word; bool alive; } memory[2] = {{5, true}, {0, true}}; // allocations 1 and 2; what version of the resource stands in them
        u64 content = 5, storage = 1, mark = 0, planned = 0, planned_in = 0;
        bool there = true, approved = false, sent = false, wrong = false, read = false;
        ResourceTable facts{{1, 1, 1}};
        Flights::Id id = 0;
        std::optional<Flights::Going> going;
        std::optional<Flights::Claimed> claim;
        bool claimed = false;
        int at[3]{};
        std::size_t looked = 0, granted = 0, told = 0;
        const auto table = [&] {
            ResourceTable t{{1, 1, 1}};
            if (there) t.Set({.resource = k, .content = content, .storage = storage, .lease = std::make_shared<Backing>(Backing{storage, 0, 64, storage}), .provenance = Provenance::EngineImport});
            return t;
        };
        std::string trace;
        for (std::size_t n = 0; n < order.size(); ++n) {
            const char who = order[n];
            if (who == 'S') switch (at[0]++) {
            case 0: mark = f.Mark(); break;
            case 1: facts = table(), planned = there ? content : 0, planned_in = storage, trace += " facts"; break;
            case 2: id = f.Hold(passes, facts, broken == Broken::MarkAfterTheFacts ? f.Mark() : mark), trace += " hold"; break;
            case 3:
                looked = n;
                if (broken == Broken::ReservedAfterSubmission) approved = !f.Stale(id, table());
                else if (auto x = f.Reserve(id, table()); std::holds_alternative<Flights::Going>(x)) approved = true, going.emplace(std::move(std::get<Flights::Going>(x)));
                approved &= planned != 0; // (it was gone before anybody planned)
                trace += approved ? " approved" : " refused"; break;
            case 4: sent = approved, trace += sent ? " submit" : ""; break;
            case 5:
                told = n;
                if (broken == Broken::ReservedAfterSubmission && sent) if (auto x = f.Reserve(id, table()); std::holds_alternative<Flights::Going>(x)) going.emplace(std::move(std::get<Flights::Going>(x)));
                if (sent && going) going->Submitted(Lane::Compute, 1);
                trace += sent ? " submitted" : ""; break;
            default: going.reset(), f.Cancel(id), trace += " done"; break;
            }
            if (who == 'W') switch (at[1]++) {
            case 0:
                granted = n;
                claim = f.Claim(1, 0, 64, writer == Writer::GivesAway ? Flights::For::Giving : Flights::For::Writing), claimed = claim.has_value();
                trace += claimed ? " claim" : " no-claim";
                if (broken == Broken::ClaimOverBeforeTheCopy) claim.reset();
                break;
            case 1: // the bytes
                if (!claimed) { if (writer != Writer::GivesAway) memory[1].word = 6; }
                else if (writer == Writer::GivesAway) memory[0].alive = false, memory[0].word = 99;
                else memory[0].word = 6;
                trace += " bytes"; break;
            case 2: // and everybody may know
                if (writer == Writer::GivesAway) { if (claimed) there = false; }
                else if (!claimed) storage = 2, content = 6;
                else if (writer == Writer::InPlace) content = 6;
                else memory[1].word = 7, storage = 2, content = 7;
                trace += " publish"; break;
            default: claim.reset(), trace += " over"; break;
            }
            if (who == 'D') {
                if (at[2]++ == 0) { if (!sent) return; read = true, wrong = memory[planned_in - 1].word != planned || !memory[planned_in - 1].alive, trace += " DEVICE"; }
                else f.Reached(Lane::Compute, 1), trace += " reached";
            }
            if (who == 'D' && !read) return;
        }
        ++r.orders, r.sent += sent, r.refused_claims += !claimed, r.wrong += wrong;
        if (wrong && claimed && looked < granted && granted < told) ++r.between;
        if (wrong && r.first.empty()) r.first = trace;
    }
    /// (an order in which the frame was refused has no place for the device's steps and ends there: the writer has nobody to disturb)
    void All(std::string& order, std::array<int, 3> left) {
        if (left[0] + left[1] + left[2] == 0) { Run(order); return; }
        for (int i = 0; i < 3; ++i) {
            if (left[i] == 0 || (i == 2 && left[0] > Steps[0] - 5)) continue; // (the device comes behind the submission)
            --left[i], order.push_back("SWD"[i]), All(order, left), order.pop_back(), ++left[i];
        }
    }
};
inline Found Every(Writer w, Broken b) {
    One one{w, b, {}};
    std::string order;
    one.All(order, {One::Steps[0], One::Steps[1], One::Steps[2]});
    return one.r;
}
} // namespace orders
