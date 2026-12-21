// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <cstdlib>
#include <string_view>

// Startup-only experiments. The GPU type alone never changes rendering.
// A published view and all device objects for it must agree on one size.
namespace igpu {
inline constexpr std::uint32_t Standard = 2048, Small = 1024;
struct Options {
    bool small{}, visible_groups{}, deferred_positions{}, share{}, audit{}, dry_alpha{}, sphere_ballot{}, feather_forces{};
};
// "1" retains the individual experiments. "low" combines them, with
// explicit per-feature overrides for comparisons on the same build.
constexpr Options Parse(std::string_view path, std::string_view shadow, std::string_view detail,
                        std::string_view wet = {}, std::string_view share = {}, std::string_view dry = {},
                        std::string_view sphere = {}, std::string_view feathers = {}) {
    const bool low = path == "low";
    if (!low && path != "1") return {};
    const auto on = [low](std::string_view option) { return option == "1" || (low && option.empty()); };
    return {shadow == "1024" || (low && shadow.empty()), on(detail), on(wet), on(share), share == "check", on(dry),
            on(sphere), on(feathers)};
}
inline const Options& Get() {
    static const Options options = [] {
        const auto env = [](const char* key) -> std::string_view {
            if (const char* value = std::getenv(key)) return value;
            return {};
        };
        return Parse(env("TLG_IGPU"), env("TLG_IGPU_SHADOW"), env("TLG_IGPU_DETAIL"),
                     env("TLG_IGPU_WET"), env("TLG_IGPU_SHARE"), env("TLG_IGPU_DRY"), env("TLG_IGPU_SPHERE"),
                     env("TLG_IGPU_FEATHERS"));
    }();
    return options;
}
inline std::uint32_t ShadowSize() { return Get().small ? Small : Standard; }
// An imported full-size shadow is still valid during a change of extent.
constexpr bool ShadowInput(std::uint32_t size) {
    return size == Standard || (size == Small && Get().small);
}
}
