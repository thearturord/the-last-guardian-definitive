// SPDX-License-Identifier: GPL-2.0-or-later
// pieces: one append-only file of compressed byte runs named by the hash of their content. The same content is kept once, whichever frame or layer asks.
// The store knows nothing of scenes or passes. Needs libzstd and the C++ library.
#pragma once
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace replay {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

/// 128 bits over content and length. Not for security: the files are our own.
struct Name {
    u64 a{}, b{};
    bool operator==(const Name&) const = default;
    auto operator<=>(const Name&) const = default;
    [[nodiscard]] bool valid() const { return a != 0 || b != 0; } ///< (all zero: nothing)
    [[nodiscard]] std::string Text() const;
    static std::optional<Name> Parse(const std::string& text);
};
Name NameOf(std::span<const u8> bytes);
struct NameHash {
    std::size_t operator()(const Name& n) const { return static_cast<std::size_t>(n.a); }
};

/// Writing: Put answers at once with the name; compression and the file are other threads' work
class PieceWriter {
public:
    PieceWriter() = default;
    PieceWriter(const PieceWriter&) = delete;
    PieceWriter& operator=(const PieceWriter&) = delete;
    ~PieceWriter() { (void)Close(); }
    /// False: the file could not be made (an existing one is never written over)
    bool Open(const std::string& path, u32 threads = 3, int level = 3);
    Name Put(std::vector<u8>&& bytes);
    Name Put(std::span<const u8> bytes); ///< copied only when it is new
    /// Everything put so far is in the file. False: a write failed (then nothing more is written)
    bool Flush();
    bool Close();
    struct Counts { u64 puts{}, put_bytes{}, pieces{}, piece_bytes{}, file_bytes{}; };
    [[nodiscard]] Counts Now() const;

private:
    struct Work { Name name; std::vector<u8> bytes; };
    void Run();
    bool Known(const Name& n, u64 bytes);
    mutable std::mutex m_;
    std::condition_variable wanted_, done_;
    std::deque<Work> queue_;
    std::unordered_map<Name, u64, NameHash> known_;
    std::vector<std::thread> threads_;
    std::FILE* file_{};
    u64 queued_bytes_{}, busy_{};
    Counts n_;
    int level_{3};
    bool stop_{}, failed_{};
};
/// Reading: every piece is checked against its name
class PieceReader {
public:
    PieceReader() = default;
    PieceReader(const PieceReader&) = delete;
    PieceReader& operator=(const PieceReader&) = delete;
    ~PieceReader();
    /// Empty: open. A cut-off last piece (the writer was killed) is left out and said in `Torn`
    std::string Open(const std::string& path);
    [[nodiscard]] bool Has(const Name& n) const { return at_.contains(n); }
    [[nodiscard]] std::optional<u64> Bytes(const Name& n) const;
    /// Empty when it is not there or damaged: `why` says which
    std::optional<std::vector<u8>> Get(const Name& n, std::string& why) const;
    [[nodiscard]] std::size_t Pieces() const { return at_.size(); }
    [[nodiscard]] u64 FileBytes() const { return size_; }
    [[nodiscard]] bool Torn() const { return torn_; }

private:
    struct Place { u64 at{}; u32 packed{}, bytes{}; };
    std::unordered_map<Name, Place, NameHash> at_;
    const u8* map_{};
    u64 size_{};
    bool torn_{};
};
} // namespace replay
