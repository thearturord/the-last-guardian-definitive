// SPDX-License-Identifier: GPL-2.0-or-later
#include "scene_replay/memory.h"
#include <atomic>
#include <csetjmp>
#include <csignal>
#include <fstream>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

namespace replay {
std::vector<u8> Pack(std::vector<Run> runs) {
    std::sort(runs.begin(), runs.end(), [](const Run& a, const Run& b) { return a.address < b.address; });
    std::vector<u8> out(runs.size() * 24);
    for (std::size_t i = 0; i < runs.size(); ++i) {
        std::memcpy(&out[24 * i], &runs[i].address, 8), std::memcpy(&out[24 * i + 8], &runs[i].name.a, 8), std::memcpy(&out[24 * i + 16], &runs[i].name.b, 8);
    }
    return out;
}
std::optional<std::vector<Run>> Unpack(std::span<const u8> b) {
    if (b.size() % 24 != 0) return std::nullopt;
    std::vector<Run> out(b.size() / 24);
    for (std::size_t i = 0; i < out.size(); ++i) {
        std::memcpy(&out[i].address, &b[24 * i], 8), std::memcpy(&out[i].name.a, &b[24 * i + 8], 8), std::memcpy(&out[i].name.b, &b[24 * i + 16], 8);
        if (i != 0 && out[i].address <= out[i - 1].address) return std::nullopt;
    }
    return out;
}

std::vector<Run> TracedMemory::Keep(PieceWriter& to) {
    std::vector<Run> out;
    out.reserve(pages_.size());
    for (const auto& [page, bytes] : pages_) {
        if (bytes != nullptr) out.push_back({page, to.Put(std::span<const u8>{bytes.get(), PageBytes})}); // (null: it faulted)
    }
    pages_.clear(), last_ = ~0ull, last_bytes_ = nullptr;
    std::sort(out.begin(), out.end(), [](const Run& a, const Run& b) { return a.address < b.address; });
    return out;
}

std::vector<Run> Sweep::Take(std::span<const Range> ranges, PieceWriter& to, u32 threads) {
    std::vector<Range> work; // (aligned runs, one after another)
    for (const Range& r : ranges) {
        for (u64 at = r.from & ~(RunBytes - 1); at < r.to; at += RunBytes) work.push_back({std::max(at, r.from), std::min(at + RunBytes, r.to)});
    }
    struct Part { std::vector<Run> runs; std::vector<std::pair<u64, u64>> seen; Counts n; };
    std::vector<Part> parts(std::max(threads, 1u));
    std::atomic<std::size_t> next{0};
    const auto run = [&](Part& p) {
        static constexpr u8 zero[PageBytes]{};
        static const u64 zero_hash = NameOf({zero, PageBytes}).a;
        std::vector<u8> bytes(RunBytes);
        for (std::size_t i; (i = next.fetch_add(1, std::memory_order_relaxed)) < work.size();) {
            const Range w = work[i];
            const std::size_t pages = (w.to - w.from + PageBytes - 1) / PageBytes;
            unsigned char in[RunBytes / PageBytes]{};
            p.n.pages += pages;
            if (mincore(reinterpret_cast<void*>(w.from), w.to - w.from, in) != 0) { // (unmapped meanwhile)
                p.n.unreadable += pages;
                continue;
            }
            std::memset(bytes.data(), 0, RunBytes);
            std::size_t changed = 0, held = 0;
            std::uint32_t which = 0;
            const auto read = [&](std::size_t k, std::size_t n) {
                const iovec mine{&bytes[k * PageBytes], n * PageBytes}, theirs{reinterpret_cast<void*>(w.from + k * PageBytes), n * PageBytes};
                if (process_vm_readv(getpid(), &mine, 1, &theirs, 1, 0) == static_cast<ssize_t>(n * PageBytes)) return true;
                return in_place && in_place(w.from + k * PageBytes, n * PageBytes, &bytes[k * PageBytes]);
            };
            const bool whole = std::all_of(in, in + pages, [](unsigned char c) { return (c & 1) != 0; }) && read(0, pages);
            for (std::size_t k = 0; k < pages; ++k) {
                const u64 page = w.from + k * PageBytes;
                bool there = (in[k] & 1) != 0;
                if (there && !whole) {
                    there = read(k, 1);
                    if (!there) ++p.n.unreadable, std::memset(&bytes[k * PageBytes], 0, PageBytes);
                }
                held += there;
                const u64 hash = there ? NameOf({&bytes[k * PageBytes], PageBytes}).a : zero_hash;
                const auto known = seen_.find(page);
                if (known != seen_.end() ? known->second == hash : hash == zero_hash) continue;
                p.seen.emplace_back(page, hash), ++changed, which |= 1u << k;
            }
            p.n.held += held, p.n.changed += changed;
            if (changed == 0) continue;
            if (changed * 2 > pages) {
                p.runs.push_back({w.from, to.Put(std::span<const u8>{bytes.data(), pages * PageBytes})});
            } else {
                for (std::size_t k = 0; k < pages; ++k) if ((which >> k & 1) != 0) p.runs.push_back({w.from + k * PageBytes, to.Put(std::span<const u8>{&bytes[k * PageBytes], PageBytes})});
            }
        }
    };
    std::vector<std::thread> t;
    for (std::size_t i = 1; i < parts.size(); ++i) t.emplace_back(run, std::ref(parts[i]));
    run(parts[0]);
    for (auto& x : t) x.join();
    n_ = {};
    std::vector<Run> out;
    for (Part& p : parts) {
        out.insert(out.end(), p.runs.begin(), p.runs.end());
        for (const auto& [page, hash] : p.seen) seen_[page] = hash;
        n_.pages += p.n.pages, n_.held += p.n.held, n_.changed += p.n.changed, n_.unreadable += p.n.unreadable;
    }
    std::sort(out.begin(), out.end(), [](const Run& a, const Run& b) { return a.address < b.address; });
    return out;
}
std::vector<Range> ReadableRanges(u64 from, u64 to) {
    std::vector<Range> out;
    std::ifstream maps{"/proc/self/maps"};
    for (std::string line; std::getline(maps, line);) {
        unsigned long long a = 0, b = 0;
        char rights[5]{};
        if (std::sscanf(line.c_str(), "%llx-%llx %4s", &a, &b, rights) != 3 || rights[0] != 'r' || b <= from || a >= to) continue;
        const Range r{std::max<u64>(a, from), std::min<u64>(b, to)};
        if (!out.empty() && out.back().to == r.from) out.back().to = r.to;
        else out.push_back(r);
    }
    return out;
}

Mapped::~Mapped() {
    for (const Range& r : ranges_) munmap(reinterpret_cast<void*>(r.from), r.to - r.from);
}
std::string Mapped::Reserve(std::span<const Range> ranges) {
    for (const Range& r : ranges) {
        void* at = reinterpret_cast<void*>(r.from);
        if (mmap(at, r.to - r.from, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0) != at) return "the addresses " + std::to_string(r.from) + " .. " + std::to_string(r.to) + " are taken in this process";
        ranges_.push_back(r);
    }
    return {};
}
void Mapped::Protect(std::vector<u64>& pages, bool writable) const { // (neighbours together: a mapping per page would run out)
    std::sort(pages.begin(), pages.end());
    for (std::size_t i = 0; i < pages.size();) {
        std::size_t n = 1;
        while (i + n < pages.size() && pages[i + n] == pages[i] + n * PageBytes) ++n;
        (void)mprotect(reinterpret_cast<void*>(pages[i]), n * PageBytes, writable ? PROT_READ | PROT_WRITE : PROT_READ);
        i += n;
    }
}
std::string Mapped::Write(std::span<const Run> runs, const PieceReader& from, bool keep_old) {
    std::vector<u64> pages;
    for (const Run& r : runs) {
        const auto bytes = from.Bytes(r.name);
        if (!bytes) return "piece " + r.name.Text() + " is not in the file";
        if (r.address % PageBytes != 0 || *bytes % PageBytes != 0 || std::none_of(ranges_.begin(), ranges_.end(), [&](const Range& x) { return r.address >= x.from && r.address + *bytes <= x.to; })) return "a run outside the reserved addresses";
        for (u64 p = r.address; p < r.address + *bytes; p += PageBytes) pages.push_back(p);
    }
    if (keep_old) {
        for (const u64 p : pages) {
            const auto* old = reinterpret_cast<const u8*>(p);
            under_.push_back({p, held_.contains(p) ? std::vector<u8>{old, old + PageBytes} : std::vector<u8>{}});
        }
    }
    Protect(pages, true);
    std::string why;
    for (const Run& r : runs) {
        const auto bytes = from.Get(r.name, why);
        if (!bytes) return why;
        std::memcpy(reinterpret_cast<void*>(r.address), bytes->data(), bytes->size());
    }
    Protect(pages, false);
    held_.insert(pages.begin(), pages.end());
    return {};
}
std::string Mapped::Put(std::span<const Run> runs, const PieceReader& from) {
    return under_.empty() ? Write(runs, from, false) : "a moment still lies over the frame";
}
std::string Mapped::Overlay(std::span<const Run> runs, const PieceReader& from) {
    return Write(runs, from, true);
}
void Mapped::Lift() {
    for (std::size_t i = under_.size(); i-- > 0;) { // (the last put first)
        void* at = reinterpret_cast<void*>(under_[i].page);
        if (under_[i].bytes.empty()) {
            (void)mmap(at, PageBytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
            held_.erase(under_[i].page);
        } else {
            (void)mprotect(at, PageBytes, PROT_READ | PROT_WRITE);
            std::memcpy(at, under_[i].bytes.data(), PageBytes);
            (void)mprotect(at, PageBytes, PROT_READ);
        }
    }
    under_.clear();
}
void Mapped::Clear() {
    under_.clear(), held_.clear();
    for (const Range& r : ranges_) (void)mmap(reinterpret_cast<void*>(r.from), r.to - r.from, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
}
bool Mapped::Holds(u64 address, u64 bytes) const {
    for (u64 p = address & ~(PageBytes - 1); p < address + bytes; p += PageBytes) if (!held_.contains(p)) return false;
    return true;
}
namespace {
thread_local sigjmp_buf* t_back = nullptr;
thread_local u64 t_wanted = 0;
void OnFault(int sig, siginfo_t* info, void*) {
    if (t_back == nullptr) { // (not ours: as if there were no handler)
        std::signal(sig, SIG_DFL);
        return;
    }
    t_wanted = reinterpret_cast<u64>(info->si_addr);
    siglongjmp(*t_back, 1);
}
} // namespace
std::optional<u64> Mapped::Guarded(const std::function<void()>& fn) const {
    static const bool installed = [] {
        struct sigaction a{};
        a.sa_sigaction = OnFault, a.sa_flags = SA_SIGINFO | SA_NODEFER;
        return sigaction(SIGSEGV, &a, nullptr) == 0 && sigaction(SIGBUS, &a, nullptr) == 0;
    }();
    (void)installed;
    sigjmp_buf back;
    sigjmp_buf* const before = t_back;
    if (sigsetjmp(back, 1) != 0) { // (what `fn` held is leaked: a replay that gets here reports and ends)
        t_back = before;
        return t_wanted;
    }
    t_back = &back;
    fn();
    t_back = before;
    return std::nullopt;
}
} // namespace replay
