// SPDX-License-Identifier: GPL-2.0-or-later
#include "scene_replay/pieces.h"
#include <algorithm>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zstd.h>

namespace replay {
namespace {
constexpr char Magic[8] = {'T', 'L', 'G', 'P', 'C', 'S', '1', '\n'};
struct Head { // before each piece
    u64 a, b;
    u32 bytes, packed;
};
static_assert(sizeof(Head) == 24);
u64 Mix(u64 a, u64 b) {
    const unsigned __int128 p = static_cast<unsigned __int128>(a) * b;
    return static_cast<u64>(p) ^ static_cast<u64>(p >> 64);
}
u64 Word(const u8* p) {
    u64 v;
    std::memcpy(&v, p, 8);
    return v;
}
} // namespace

Name NameOf(std::span<const u8> in) {
    constexpr u64 k0 = 0xa0761d6478bd642full, k1 = 0xe7037ed1a0b428dbull, k2 = 0x8ebc6af09c88c6e3ull, k3 = 0x589965cc75374cc3ull;
    u64 s[4] = {k0 ^ in.size(), k1, k2, k3 + in.size()};
    const u8* p = in.data();
    std::size_t n = in.size();
    for (; n >= 64; n -= 64, p += 64) {
        s[0] = Mix(Word(p) ^ k0, Word(p + 8) ^ s[0]), s[1] = Mix(Word(p + 16) ^ k1, Word(p + 24) ^ s[1]);
        s[2] = Mix(Word(p + 32) ^ k2, Word(p + 40) ^ s[2]), s[3] = Mix(Word(p + 48) ^ k3, Word(p + 56) ^ s[3]);
    }
    if (n != 0) {
        u8 rest[64]{};
        std::memcpy(rest, p, n);
        for (int i = 0; i < 4; ++i) s[i] = Mix(Word(rest + 16 * i) ^ k1, Word(rest + 16 * i + 8) ^ s[i] ^ k3);
    }
    Name out{Mix(s[0] ^ k2, s[1] ^ k3) ^ Mix(s[2] ^ k0, s[3] ^ k1), Mix(s[0] ^ k1, s[2] ^ k2) ^ Mix(s[1] ^ k0, s[3] ^ k3)};
    if (!out.valid()) out.a = 1;
    return out;
}
std::string Name::Text() const {
    char t[33];
    std::snprintf(t, sizeof t, "%016llx%016llx", static_cast<unsigned long long>(a), static_cast<unsigned long long>(b));
    return t;
}
std::optional<Name> Name::Parse(const std::string& t) {
    if (t.size() != 32 || t.find_first_not_of("0123456789abcdef") != std::string::npos) return std::nullopt;
    return Name{std::stoull(t.substr(0, 16), nullptr, 16), std::stoull(t.substr(16), nullptr, 16)};
}

bool PieceWriter::Open(const std::string& path, u32 threads, int level) {
    if (file_ != nullptr) return false;
    file_ = std::fopen(path.c_str(), "wbx");
    if (file_ == nullptr) return false;
    failed_ = std::fwrite(Magic, 1, sizeof Magic, file_) != sizeof Magic;
    stop_ = false, level_ = level, n_ = {}, n_.file_bytes = sizeof Magic;
    for (u32 i = 0; i < std::max(threads, 1u); ++i) threads_.emplace_back([this] { Run(); });
    return !failed_;
}
bool PieceWriter::Known(const Name& n, u64 bytes) { // (m_ held)
    ++n_.puts, n_.put_bytes += bytes;
    if (!known_.emplace(n, bytes).second) return true;
    ++n_.pieces, n_.piece_bytes += bytes;
    return false;
}
Name PieceWriter::Put(std::vector<u8>&& bytes) {
    const Name n = NameOf(bytes);
    {
        std::unique_lock lock{m_};
        if (Known(n, bytes.size())) return n;
        done_.wait(lock, [&] { return queued_bytes_ < (u64{3} << 30) || failed_; }); // (memory stays bounded; a capture waits rather than grow)
        queued_bytes_ += bytes.size();
        queue_.push_back({n, std::move(bytes)});
    }
    wanted_.notify_one();
    return n;
}
Name PieceWriter::Put(std::span<const u8> bytes) {
    const Name n = NameOf(bytes);
    {
        const std::scoped_lock lock{m_};
        if (known_.contains(n)) {
            (void)Known(n, bytes.size());
            return n;
        }
    }
    return Put(std::vector<u8>{bytes.begin(), bytes.end()});
}
void PieceWriter::Run() {
    ZSTD_CCtx* z = ZSTD_createCCtx();
    std::vector<u8> packed;
    for (;;) {
        Work w;
        {
            std::unique_lock lock{m_};
            wanted_.wait(lock, [&] { return stop_ || !queue_.empty(); });
            if (queue_.empty()) break;
            w = std::move(queue_.front()), queue_.pop_front(), ++busy_;
        }
        packed.resize(ZSTD_compressBound(w.bytes.size()));
        std::size_t n = ZSTD_compressCCtx(z, packed.data(), packed.size(), w.bytes.data(), w.bytes.size(), level_);
        const bool plain = ZSTD_isError(n) != 0 || n >= w.bytes.size(); // (`packed` == `bytes`: kept as it is)
        if (plain) n = w.bytes.size();
        const Head h{w.name.a, w.name.b, static_cast<u32>(w.bytes.size()), static_cast<u32>(n)};
        {
            const std::scoped_lock lock{m_};
            if (!failed_) failed_ = std::fwrite(&h, 1, sizeof h, file_) != sizeof h || std::fwrite(plain ? w.bytes.data() : packed.data(), 1, n, file_) != n;
            n_.file_bytes += sizeof h + n;
            queued_bytes_ -= w.bytes.size(), --busy_;
        }
        done_.notify_all();
    }
    ZSTD_freeCCtx(z);
}
bool PieceWriter::Flush() {
    std::unique_lock lock{m_};
    done_.wait(lock, [&] { return queue_.empty() && busy_ == 0; });
    return file_ != nullptr && std::fflush(file_) == 0 && !failed_;
}
bool PieceWriter::Close() {
    if (file_ == nullptr) return false;
    bool good = Flush();
    {
        const std::scoped_lock lock{m_};
        stop_ = true;
    }
    wanted_.notify_all();
    for (auto& t : threads_) t.join();
    threads_.clear();
    good = std::fclose(file_) == 0 && good;
    file_ = nullptr;
    return good;
}
PieceWriter::Counts PieceWriter::Now() const {
    const std::scoped_lock lock{m_};
    return n_;
}

PieceReader::~PieceReader() {
    if (map_ != nullptr) munmap(const_cast<u8*>(map_), size_);
}
std::string PieceReader::Open(const std::string& path) {
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    struct stat st{};
    if (fd < 0 || fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(sizeof Magic)) {
        if (fd >= 0) close(fd);
        return "cannot read " + path;
    }
    size_ = static_cast<u64>(st.st_size);
    void* m = mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return "cannot map " + path;
    map_ = static_cast<const u8*>(m);
    if (std::memcmp(map_, Magic, sizeof Magic) != 0) return path + " is not a piece file";
    for (u64 at = sizeof Magic; at < size_;) {
        Head h;
        if (size_ - at < sizeof h) { torn_ = true; break; }
        std::memcpy(&h, map_ + at, sizeof h);
        if (h.packed > h.bytes || size_ - at - sizeof h < h.packed) { torn_ = true; break; }
        at_.emplace(Name{h.a, h.b}, Place{at + sizeof h, h.packed, h.bytes});
        at += sizeof h + h.packed;
    }
    return {};
}
std::optional<u64> PieceReader::Bytes(const Name& n) const {
    const auto it = at_.find(n);
    return it != at_.end() ? std::optional<u64>{it->second.bytes} : std::nullopt;
}
std::optional<std::vector<u8>> PieceReader::Get(const Name& n, std::string& why) const {
    const auto it = at_.find(n);
    if (it == at_.end()) {
        why = "piece " + n.Text() + " is not in the file";
        return std::nullopt;
    }
    std::vector<u8> out(it->second.bytes);
    const u8* from = map_ + it->second.at;
    if (it->second.packed == it->second.bytes) {
        std::memcpy(out.data(), from, out.size());
    } else if (const std::size_t got = ZSTD_decompress(out.data(), out.size(), from, it->second.packed); ZSTD_isError(got) != 0 || got != out.size()) {
        why = "piece " + n.Text() + " does not unpack";
        return std::nullopt;
    }
    if (!(NameOf(out) == n)) {
        why = "piece " + n.Text() + " is not what its name says";
        return std::nullopt;
    }
    return out;
}
} // namespace replay
