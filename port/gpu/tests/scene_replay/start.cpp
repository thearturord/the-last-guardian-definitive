// SPDX-License-Identifier: GPL-2.0-or-later
// How a light starts, with the built library itself over a cave dataset's memory (no game, no device): start LIB DATASET. The calls a frame of the running game makes, in their order, for
// each light view: Publish, Plan, Settle, and then the pass, which must still be known as that light's when its plan was refused - the first pass shows the values every plan needs, so a
// light whose refused frames are nobody's is never drawn by us (launch two1: 112 refusals of the second light, no attempt).
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <optional>
#include <string>
#include "dataset.h"
#include "scene_replay/guest.h"
#include "shadow_live/own.h"
extern "C" { __thread void* runtime_fault_recover = nullptr; } // (the game's program gives the library this; a fault here ends in the dataset's own guard)
namespace {
using dataset::u32, dataset::u64;
template <class T> T* Find(void* lib, const char* name) { auto* p = reinterpret_cast<T*>(dlsym(lib, name)); if (p == nullptr) std::printf("FAIL the library has no %s\n", name), std::exit(1); return p; }
u32 checks = 0, failed = 0;
void Check(bool ok, const std::string& what) { ++checks; if (!ok) ++failed, std::printf("FAIL %s\n", what.c_str()); }
} // namespace
int main(int, char** argv) {
    setenv("TLG_SHADOW_OWN", "1", 1), setenv("TLG_SHADOW_LIGHTS", "2", 1);
    dataset::Set set;
    if (const std::string why = set.Open(argv[2]); !why.empty()) return std::printf("FAIL %s\n", why.c_str()), 1;
    replay::Mapped memory;
    const std::array<replay::Range, 2> places{{{0x8'0000'0000ull, 0x8'4000'0000ull}, {0x10'0000'0000ull, 0x20'0000'0000ull}}};
    if (const std::string why = memory.Reserve(places); !why.empty()) return std::printf("FAIL %s\n", why.c_str()), 1;
    void* lib = dlopen(argv[1], RTLD_LAZY | RTLD_GLOBAL);
    if (lib == nullptr) return std::printf("FAIL %s\n", dlerror()), 1;
    namespace O = Core::ShadowOwn;
    Find<void(u64)>(lib, "_ZN4Core10NativeDraw12SetImageBaseEm")(set.about["image_base"].get<u64>());
    auto* publish = Find<bool(u64, u64, u64, bool)>(lib, "_ZN4Core9ShadowOwn7PublishEmmmb"); auto* plan = Find<void(u32)>(lib, "_ZN4Core9ShadowOwn4PlanEj"); auto* settle = Find<bool(u32)>(lib, "_ZN4Core9ShadowOwn6SettleEj");
    auto* light_of = Find<std::optional<u32>(u64)>(lib, "_ZN4Core9ShadowOwn7LightOfEm"); auto* draw = Find<bool(const O::PassIn&, O::Drawn&)>(lib, "_ZN4Core9ShadowOwn4DrawERKNS0_6PassInERNS0_5DrawnE"); auto* report = Find<nlohmann::json()>(lib, "_ZN4Core9ShadowOwn6ReportB5cxx11Ev");
    const auto put = [&](const std::string& runs) { if (const std::string why = memory.Put(set.Runs(runs), set.pieces); !why.empty()) std::printf("FAIL %s\n", why.c_str()), std::exit(1); };
    put(set.about["base"]["runs"]);
    const auto tried = [&](const nlohmann::json& r) { u64 n = 0; for (const auto& [why, k] : r["views_left_to_the_game"].items()) if (why.find("depth view") != std::string::npos) n += k.get<u64>(); return n; }; // (as far as a pass comes without a device)
    u32 frames = 0;
    for (const auto& [order, runs] : set.memory) {
        put(runs);
        for (const auto& f : set.frames) {
            if (dataset::Set::Order(f.line) != order) continue;
            const std::string at = "frame " + std::to_string(f.Number());
            const u64 scene = f.line["scene"], first = f.line["frame_view"];
            const auto missing = memory.Guarded([&] {
                const u64 a = Core::NativeGuest::R<u64>(scene + 0x1bb38), b = Core::NativeGuest::R<u64>(a);
                const std::array<u64, 2> views{a, b}, records{first, first + 0xa60};
                Check(a != 0 && b != 0, at + ": two light views");
                for (u32 n = 0; n < 2; ++n) Check(publish(scene, views[n], records[n], false), at + ": light " + std::to_string(n) + " is published"), plan(n);
                for (u32 n = 0; n < 2; ++n) settle(n);
                for (u32 n = 0; n < 2; ++n) {
                    const auto is = light_of(records[n]);
                    Check(is == n, at + ": the pass of light " + std::to_string(n) + " is known as " + (is ? std::to_string(*is) : "nobody's"));
                    const auto before = report();
                    O::Drawn out;
                    draw({.frame_view = records[n], .view_type = n + 1}, out);
                    const auto after = report();
                    const auto& x = n == 0 ? before : before["second_light"]; const auto& y = n == 0 ? after : after["second_light"];
                    Check(tried(y) == tried(x) + 1, at + ": the pass of light " + std::to_string(n) + " is attempted under its own name");
                }
                Check(!light_of(first + 2 * 0xa60), at + ": another view's pass is nobody's");
                Check(!light_of(0), at + ": no record is nobody's");
                // the order of the records may change: whoever was published last under one has it
                Check(publish(scene, b, records[0], false) && light_of(records[0]) == 1u, at + ": a record given to the other light is that light's"), plan(1), settle(1);
                Check(light_of(records[0]) == 1u, at + ": and stays so when its plan is refused");
                Check(publish(scene, a, records[0], false) && light_of(records[0]) == 0u, at + ": and comes back"), plan(0), settle(0);
            });
            if (missing) { char hex[32]; std::snprintf(hex, sizeof hex, "%llx", static_cast<unsigned long long>(*missing)); Check(false, at + ": memory that is not in the dataset was read: " + hex); }
            ++frames;
        }
    }
    std::printf("%s a light's start, the library itself: %u frames, %u checks, %u failed\n", failed == 0 && frames != 0 ? "PASS" : "FAIL", frames, checks, failed);
    std::fflush(stdout), std::_Exit(failed != 0 || frames == 0);
}
