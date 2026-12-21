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
    bool small{}, visible_groups{};
};
constexpr Options Parse(std::string_view path, std::string_view shadow, std::string_view detail) {
    return {path == "1" && shadow == "1024", path == "1" && detail == "1"};
}
inline const Options& Get() {
    static const Options options = [] {
        const auto env = [](const char* key) -> std::string_view {
            if (const char* value = std::getenv(key)) return value;
            return {};
        };
        return Parse(env("TLG_IGPU"), env("TLG_IGPU_SHADOW"), env("TLG_IGPU_DETAIL"));
    }();
    return options;
}
inline std::uint32_t ShadowSize() { return Get().small ? Small : Standard; }
// An imported full-size shadow is still valid during a change of extent.
constexpr bool ShadowInput(std::uint32_t size) {
    return size == Standard || (size == Small && Get().small);
}
}
