// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "cascade_program.h"
#include "render_core/frame_plan.h"

namespace frame_passes {
// Offline S1 adapter. One array identity for all views, including consumers.
// The importer must attest which layers are valid at this publication. A
// content stamp for the whole image alone cannot identify preserved layers.
struct CascadeHistory {
    render::Key key{};
    render::u64 storage{}, content{};
    unsigned validLayers{};
};
struct CascadeBindings {
    render::Key target{};
    CascadeHistory history{};
    std::array<render::Key,2> cached{};
    unsigned fullRestore{}; // bit i: restore covers the entire target layer
    // Absent: unclassified caster list. Empty: selected, no batches.
    // Populated: all sampled inputs, constants and vertex/index ranges.
    std::array<std::optional<std::vector<render::PassUse>>,4> batches{};
};
struct CascadeStage {
    CascadeProgram commands;
    std::vector<render::PassDecl> passes;
    render::Key target{};
    unsigned initialized{}; // conditional on execution of this whole program
    // A view of the entire array is the default even when S1 is inactive.
    // Narrowing the read needs an independent layer selection proof.
    std::optional<render::PassUse> Sample(render::Stage stage, unsigned first=0, unsigned end=4) const {
        if (first>=end || end>4 || (stage!=render::Stage::Compute && stage!=render::Stage::Pixel &&
                                  stage!=render::Stage::Vertex)) return {};
        const unsigned needed=(1u<<end)-(1u<<first);
        if ((initialized & needed)!=needed) return {};
        return render::PassUse{target,stage,false,{.mip_end=1,.layer=first,.layer_end=end}};
    }
};
inline render::Result<CascadeStage> DeclareCascades(const CascadeInputs& in, const CascadeBindings& b,
                                                    const render::ResourceTable& frame) {
    using namespace render;
    using enum CascadeOp;
    CascadeStage out{};
    const auto plan=PlanCascades(in);
    if (!plan) return Refusal{Code::MissingProducer,b.target,"unsupported cascade count or missing history/cache"};
    const auto valid=[&](Key key, unsigned layers) -> const ResourceState* {
        const auto* r=frame.Find(key);
        if (!frame.Stamp().valid() || !key.valid() || key.kind!=Kind::Resource || key.epoch!=frame.Stamp().load ||
            !r || !r->image || !r->width || r->height!=r->width || !r->format || r->layers!=layers || r->mips!=1 ||
            !r->storage || !r->lease || r->lease->storage!=r->storage || !r->lease->allocation ||
            !r->lease->bytes || r->lease->base>~u64{}-r->lease->bytes) return nullptr;
        return r;
    };
    const auto* target=valid(b.target,4);
    if (!target && !in.count) return out; // no S1 work and no right to sample
    if (!target) return Refusal{Code::TargetMismatch,b.target,"invalid cascade array"};
    out.target=b.target;
    const auto& h=b.history;
    if (h.key==b.target && h.storage==target->storage && h.content==target->content &&
        h.content && target->ready==Readiness::Ready && target->owner!=Owner::Scratch &&
        target->provenance!=Provenance::Unknown)
        out.initialized=h.validLayers&15;
    unsigned populated=0;
    for (unsigned i=0;i<in.count;++i) {
        const auto& layer=(*plan)[i];
        if (layer.start==Cascade::Start::Preserve) {
            if (!(out.initialized & (1u<<i)))
                return Refusal{Code::Stale,b.target,"unpublished retained cascade"};
            out.initialized|=1u<<i;
        }
        if (!layer.selectCasters) continue;
        if (!b.batches[i]) return Refusal{Code::Undeclared,b.target,"missing cascade list"};
        if (!b.batches[i]->empty()) populated|=1u<<i;
    }
    out.commands=Sequence(*plan,populated);
    for (unsigned n=0;n<out.commands.size;++n) {
        const auto [op,i,cached]=out.commands.ops[n];
        if (op==SetTarget || op==Constants || op==Decompress) continue; // setup, no independent GPU command on PC
        const Part layer{.mip_end=1,.layer=i,.layer_end=i+1};
        const bool draw=op==ZPass;
        PassDecl pass{std::string{"S1."}+std::to_string(i)+(draw ? ".z" : op==Restore ? ".restore" : ".clear"),{}};
        if (op==Restore) {
            const Key key=b.cached[i-2];
            const auto* r=valid(key,1);
            if (!r || r->width!=target->width || !(b.fullRestore & (1u<<i)) ||
                !r->content || r->ready!=Readiness::Ready || r->provenance==Provenance::Unknown)
                return Refusal{Code::MissingProducer,key,"unverified full depth restore"};
            pass.uses.push_back({key,Stage::Pixel});
        } else if (draw) {
            for (const auto& u:*b.batches[i]) {
                if (u.write || u.keeps || u.also || u.resource.epoch!=frame.Stamp().load ||
                    !u.resource.valid() || u.resource.kind!=Kind::Resource ||
                    (u.stage!=Stage::Index && u.stage!=Stage::Vertex && u.stage!=Stage::Indirect && u.stage!=Stage::Pixel))
                    return Refusal{Code::Undeclared,u.resource,"unsupported caster binding"};
                pass.uses.push_back(u);
            }
        }
        pass.uses.push_back({b.target,draw || op==Restore ? Stage::DepthTarget : Stage::Copy,true,layer,draw});
        out.passes.push_back(std::move(pass));
        if (!draw) out.initialized|=1u<<i;
    }
    // Append downstream declarations and run PlanFrame before reserving any
    // work. This declaration alone grants neither readiness nor submission.
    return out;
}
} // namespace frame_passes
