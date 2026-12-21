// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <tuple>
#include <vector>

// Record only the interface and selected indices. Never record addresses, constants,
// texture bytes or pointers. The output is local test data, not a command stream.
namespace slot_replay {
using U = std::uint32_t;
struct Key {
    U stage, kind, slot;
    auto operator<=>(const Key&) const = default;
};
template<class T> Key key(const T& s) {
    if constexpr (requires { s.stage; }) return {s.stage,s.kind,s.slot};
    else return {0,s.kind,s.slot};
}
template<class T> const T* lookup(const std::vector<T>& slots, Key k) {
    auto it = std::lower_bound(slots.begin(),slots.end(),k,
        [](const T& s, Key target){return key(s)<target;});
    return it!=slots.end() && key(*it)==k ? &*it : nullptr;
}
inline const char* const path = std::getenv("TLG_SLOT_CAPTURE");
struct Query { Key k; int expected; };
struct Trace {
    const void* owner{};
    std::vector<Query> queries;
};
inline thread_local Trace* active{};
template<class T> const T* find(const std::vector<T>& slots, Key k) {
    const auto* hit=lookup(slots,k);
    if (path && active && active->owner==&slots)
        active->queries.push_back({k,hit?int(hit-slots.data()):-1});
    return hit;
}
struct Writer {
    std::mutex lock;
    FILE* file=std::fopen(path,"wx");
    unsigned rows{};
    ~Writer(){if(file)std::fclose(file);}
};
inline Writer& output() { static Writer w; return w; }
template<class T> void save(char pass, unsigned long long id, const std::vector<T>& slots,
                            const Trace& t, U outcome, U why) {
    auto& w=output();
    std::scoped_lock guard(w.lock);
    if(!w.file || w.rows>=65536)return;
    std::fprintf(w.file,"D1 %u %c %llu %u %u %zu %zu",++w.rows,pass,id,outcome,why,slots.size(),t.queries.size());
    for(const T& s:slots) {
        const auto k=key(s);
        const auto& obj=s.kind==3?s.cb.buffer:s.object;
        std::fprintf(w.file," %u %u %u %u",k.stage,k.kind,k.slot,unsigned(obj.pointer_gen));
    }
    for(const auto& [k,i]:t.queries)std::fprintf(w.file," %u %u %u %d",k.stage,k.kind,k.slot,i);
    std::fputc('\n',w.file);
    std::fflush(w.file);
}
template<class T,class Fn> auto capture(char pass, unsigned long long id, const std::vector<T>& slots, Fn&& fn) {
    if(!path || !*path)return fn();
    Trace trace{&slots,{}};
    struct Restore { Trace* old; ~Restore(){active=old;} } restore{active};
    active=&trace;
    auto result=fn();
    save(pass,id,slots,trace,U(result.outcome),U(result.why));
    return result;
}
} // namespace slot_replay
