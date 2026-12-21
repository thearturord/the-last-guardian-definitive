// SPDX-License-Identifier: GPL-2.0-or-later
// Replay the ordered lookup part of the production decoders on actual slot types.
// This does not execute programs or read game pointers. A rejection is metadata,
// not proof that the original caller's lifetime and generation tests still pass.
#include "native/native_vkb_compute.h"
#include "native/slot_index.h"
#include <chrono>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <random>
#include <set>
#include <string>

namespace {
using namespace slot_replay;
using G=Core::Vkb::Graphics::SlotBinding;
using C=Core::Vkb::Compute::SlotRef;
template<class T> struct Command {
    std::vector<T> slots;
    std::vector<Query> probes;
};
template<class T> using Batch=std::vector<Command<T>>;
void check(bool good) {
    if(!good)throw std::runtime_error("invalid trace or incorrect slot result");
}
template<class T> T make(Key k,U gen) {
    T s{};
    if constexpr(requires {s.stage;}) s.stage=k.stage;
    s.kind=k.kind;
    s.slot=k.slot;
    (s.kind==3?s.cb.buffer:s.object).pointer_gen=gen;
    return s;
}
template<class T> void read(Batch<T>& batch,std::istream& line) {
    U n{},m{};
    check(bool(line>>n>>m) && n<=1024 && m<=4096);
    auto& c=batch.emplace_back();
    c.slots.reserve(n);
    for(U i=0;i<n;++i) {
        Key k{};
        U g{};
        check(bool(line>>k.stage>>k.kind>>k.slot>>g) && k.stage<=1 && k.kind<=4 && k.kind>0 && k.slot<=255);
        const auto s=make<T>(k,g);
        check(key(s)==k && (!i || key(c.slots.back())<=k));
        c.slots.push_back(s);
    }
    for(U i=0;i<m;++i) {
        Query q{};
        check(bool(line>>q.k.stage>>q.k.kind>>q.k.slot>>q.expected));
        check(q.expected>=-1 && q.expected<int(n));
        c.probes.push_back(q);
    }
    std::string extra;
    check(!(line>>extra));
}
template<class T> bool verify(const Batch<T>& batch) {
    Index index;
    for(const auto& [slots,queries]:batch)for(auto [k,expected]:queries){
        auto it=std::find_if(slots.begin(),slots.end(),[&](const auto& s){return key(s)==k;});
        const T* want=it==slots.end()?nullptr:&*it;
        if((want?int(want-slots.data()):-1)!=expected ||
           lookup(slots,k)!=want || index.get(slots,k)!=want)return false;
    }
    return true;
}
template<class T> void self() {
    Batch<T> batch;
    std::mt19937 rng(228);
    for(int row=0;row<500;++row){
        auto& c=batch.emplace_back();
        for(unsigned i=0,n=rng()%60;i<n;++i){
            Key k{std::is_same_v<T,G>?U(rng()%2):0u,U(1+rng()%3),U(rng()%10)};
            c.slots.push_back(make<T>(k,row));
        }
        std::sort(c.slots.begin(),c.slots.end(),[](auto& a,auto& b){return key(a)<key(b);});
        for(int i=0;i<80;++i){
            Key k{U(rng()%2),U(1+rng()%4),U(rng()%12)};
            if(i==0)k={99,0,500};
            int match=-1;
            for(size_t j=0;j<c.slots.size();++j)if(key(c.slots[j])==k){match=int(j);break;}
            c.probes.push_back({k,match});
        }
    }
    check(verify(batch));
    batch.back().probes[0].expected=0;
    check(!verify(batch));
    for(auto line:{"1 1 0 1 1 1","2 0 0 1 2 0 0 1 0 0","0 1 0 1 1 0","0 0 tail"}){
        std::istringstream input(line);
        bool failed=false;
        try {read(batch,input);} catch(const std::runtime_error&){failed=true;}
        check(failed);
    }
}
using Clock=std::chrono::steady_clock;
template<bool indexed,class T> [[gnu::noinline]] uint64_t run(const Batch<T>& data,Index& index) {
    uint64_t sum=0;
    for(const auto& [slots,q]:data)for(const auto& probe:q){
        auto hit=indexed?index.get(slots,probe.k):lookup(slots,probe.k);
        sum+=hit?1+size_t(hit-slots.data()):0;
    }
    return sum;
}
template<class T> void benchmark(char pass,Batch<T>& data) {
    if(data.empty())return;
    // Count repeated requests independently of the timed loop. The same
    // slot in a different command can name a different object or generation.
    size_t probes=0,miss=0,distinct=0;
    for(const auto& c:data){
        std::set<Key> keys;
        for(auto q:c.probes){
            ++probes;
            miss+=q.expected<0;
            keys.insert(q.k);
        }
        distinct+=keys.size();
    }
    check(probes>0 && verify(data));
    auto& bad=*std::find_if(data.begin(),data.end(),[](auto& c){return !c.probes.empty();});
    int& expected=bad.probes.front().expected;
    int before=expected;
    expected=expected==-1?0:-1;
    check(!verify(data));
    expected=before;
    std::cout<<pass<<" commands="<<data.size()<<" lookups="<<probes<<" missing="<<miss<<" repeated_within_command="<<probes-distinct<<" verified=1 corruption_caught=1\n";
    Index idx;
    auto reference=run<false>(data,idx);
    check(reference==run<true>(data,idx));
    unsigned repeats=std::clamp<size_t>(1000000/probes,1,1000);
    auto sample=[&](bool trial){
        auto start=Clock::now();
        uint64_t result=0;
        for(unsigned i=0;i<repeats;++i) {
            asm volatile("" ::: "memory");
            result+=trial?run<true>(data,idx):run<false>(data,idx);
        }
        double elapsed=std::chrono::duration<double,std::nano>(Clock::now()-start).count();
        check(result==reference*repeats);
        return elapsed/repeats/probes;
    };
    for(int pair=0;pair<12;++pair){
        bool reverse=pair%2;
        bool trial=pair>=4;
        double a=sample(reverse&&trial);
        double b=sample(!reverse&&trial);
        if(reverse)std::swap(a,b);
        std::cout<<pass<<' '<<(trial?"AB":"AA")<<" ns_per_lookup "<<a<<' '<<b<<'\n';
    }
}
}
int main(int argc,char** argv) try {
    self<G>(); self<C>();
    if(argc==1){std::cout<<"PASS 80000 synthetic probes and negative controls\n";return 0;}
    check(argc==2);
    std::ifstream in(argv[1]);
    std::string row;
    Batch<G> draws;
    Batch<C> graphics,async;
    unsigned rows=0,other=0;
    std::set<unsigned long long> ids;
    while(std::getline(in,row)){
        check(++rows<=65536 && row.size()<=262144);
        std::istringstream line(row);
        std::string version;
        char pass;
        U serial,outcome,why;
        unsigned long long id;
        check(bool(line>>version>>serial>>pass>>id>>outcome>>why) && version=="D1" &&
              serial==rows && outcome<=3);
        other+=outcome!=3;
        ids.insert(id);
        if(pass=='P')read(draws,line);
        else if(pass=='C')read(graphics,line);
        else if(pass=='A')read(async,line);
        else check(false);
    }
    check(rows && in.eof() && !in.bad());
    std::cout<<"commands="<<rows<<" shader_ids="<<ids.size()<<" non_recorded="<<other<<'\n';
    benchmark('P',draws);benchmark('C',graphics);benchmark('A',async);
} catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
