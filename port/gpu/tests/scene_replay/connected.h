// SPDX-License-Identifier: GPL-2.0-or-later
// Private offline readbacks between separate Vulkan replay processes. Use a fresh
// directory per dataset/run. A missing producer must never fall back to a reference.
#pragma once
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>
#include <cstdint>
#include <stdexcept>
namespace connected {
inline const char* Directory() { return std::getenv("TLG_REPLAY_CHAIN"); }
inline std::string Path(std::uint64_t frame, const char* role, std::uint64_t texture) {
    if (!Directory() || !*Directory() || !texture) throw std::runtime_error("invalid connected replay key");
    return std::string{Directory()} + "/" + std::to_string(frame) + "-" + role + "-" + std::to_string(texture);
}
template<class T>
void Write(std::uint64_t frame, const char* role, std::uint64_t texture, const std::vector<T>& data) {
    if (!Directory()) return;
    const auto path = Path(frame, role, texture);
    if (std::ifstream(path).good() || data.empty()) throw std::runtime_error("duplicate or empty producer " + path);
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(data.data()), data.size()*sizeof(T));
    out.close();
    if (!out) throw std::runtime_error("write failed " + path);
}
inline std::vector<std::uint8_t> Read(std::uint64_t frame, const char* role, std::uint64_t texture, std::size_t n) {
    const auto path = Path(frame, role, texture);
    std::ifstream in(path, std::ios::binary);
    std::vector<std::uint8_t> bytes(n);
    if (!n || !in.read(reinterpret_cast<char*>(bytes.data()), n) || in.peek()!=EOF)
        throw std::runtime_error("missing or wrong-sized producer " + path);
    return bytes;
}
}
