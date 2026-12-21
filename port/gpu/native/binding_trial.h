// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <utility>
namespace binding_trial {
// A, B and combined trials use the same binary. A mode change is sampled
// once per dispatch/layer. With no environment opt-in there is no control.
inline unsigned read(const char* env) {
    const char* v=std::getenv(env);
    return v && v[0]>='0' && v[0]<='7' && !v[1] ? unsigned(v[0]-'0') : 0;
}
inline const bool meters=read("TLG_BINDING_METERS")==1;
inline const bool verify=read("TLG_BINDING_VERIFY")==1;
inline std::atomic<unsigned> mode{read("TLG_BINDING_TRIAL")};
inline std::atomic<std::uint64_t> reused{}, checked{}, wrong{}, scratch{}, hinted{}, hint_wrong{}, hint_checked{};
struct Stat {
    std::atomic<std::uint64_t> calls{}, ns{};
};
inline Stat build, decode, layer;
struct Timer {
    using Clock=std::chrono::steady_clock;
    Stat* stat;
    Clock::time_point start{};
    explicit Timer(Stat& target, bool arm=true):stat(meters && arm ? &target : nullptr){
        if(stat)start=Clock::now();
    }
    void stop(){
        if(stat){
            stat->ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count(),std::memory_order_relaxed);
            stat->calls.fetch_add(1,std::memory_order_relaxed);
            stat=nullptr;
        }
    }
    ~Timer(){stop();}
};
// A nested call cannot borrow the outer dispatch's live arrays.
template<class T> struct Scratch {
    T& value;
    T* spare{};
    static T& pool(){static thread_local T saved;return saved;}
    Scratch(T& d,bool use):value(d){
        if(!use)return;
        spare=&pool();
        if(meters && spare->slots.capacity())++scratch;
        value=std::move(*spare);
    }
    ~Scratch(){
        if(!spare)return;
        value.Clear();
        if(value.slots.capacity()<=512 && value.constants.capacity()<=65536 && value.staging.capacity()<=4096)
            *spare=std::move(value);
    }
};
// Only between InspectBuffers and issue of this exact local skin description.
// The description and its vectors remain immutable until the scope closes.
struct Pending {
    static inline thread_local Pending* current{};
    const void* desc{};
    const void* variant{};
    std::uint64_t key{};
    void (*clear)(){};
    bool prepare{};
    Pending(const void* input,bool use):prepare(use){
        if((use || meters) && !current){current=this;desc=input;}
    }
    Pending(const Pending&)=delete;
    ~Pending(){
        if(current==this){
            if(clear)clear();
            current=nullptr;
        }
    }
};
inline thread_local bool particles{};
struct Layer {
    bool old=particles;
    Layer(){particles=mode.load(std::memory_order_relaxed)&4; if(particles && meters)++hinted;}
    ~Layer(){particles=old;}
};
}
