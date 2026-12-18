// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// Compare the six tile and lighting declarations in recording order. No
// program recipe on the observed side. Inline descriptor words have no guest
// allocation and are checked by value in Compare. The indirect byte offsets
// come from the cave ABI, cross-checked against the saved dispatch counts.
namespace access_check {
using Range = std::tuple<u64,u64,u64,render::Stage,bool,bool>;
using Uses = std::multiset<Range>;
inline Uses Observed(const Shot& f, std::size_t step) {
    const dataset::Dispatch* ds[] = {f.clear,f.cull,f.populate,f.game[0],f.game[1],f.game[2]};
    const auto& d = *ds[step];
    Uses out;
    for (const auto& x : d.whole["images"]) {
        const bool w = x.at("written");
        out.emplace((1ull<<63)|x.at("texture").get<u64>(),0,1,render::Stage::Compute,w,w);
    }
    for (std::size_t n=0; n<d.bindings.size(); ++n) {
        const auto& b=d.bindings[n];
        if (!b.address) continue;
        // The two copied tile constant blocks have already been checked
        // word-for-word. They are private on the native side.
        const bool own = (step==1 && n==2) || (step==2 && n==0);
        out.emplace(own ? 0 : render::ResourceNames::Memory, own ? 0 : b.address, b.bytes,
                    render::Stage::Compute,b.written,step==1 && n==0);
    }
    if (d.whole.at("indirect").get<bool>())
        out.emplace(render::ResourceNames::Memory,f.cull->bindings.at(0).address+(step==3?12:0),
                    12,render::Stage::Indirect,false,false);
    return out;
}
inline Uses Declared(const render::PassDecl& d, const render::ResourceTable& table) {
    Uses out;
    for (const auto& u : d.uses) {
        const auto* r=table.Find(u.resource);
        if (!r || !r->lease) throw std::runtime_error("missing declared backing");
        const auto& b=*r->lease;
        const u64 end=u.part.end==~0ull?b.bytes:u.part.end;
        if (end>b.bytes || u.part.begin>=end) throw std::runtime_error("out of range declaration");
        out.emplace(r->owner==render::Owner::Scratch?0:b.allocation,b.base+u.part.begin,end-u.part.begin,u.stage,u.write,u.keeps);
    }
    return out;
}
} // namespace access_check
