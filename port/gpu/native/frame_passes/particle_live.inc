// SPDX-License-Identifier: GPL-2.0-or-later
// Included next to HandleDecal to share its material, binding and boundary
// adapters. Never give the reference DPlan's steps to the candidate encoder.
namespace {
namespace PT = frame_passes::transparency;
namespace PStream = Core::Vkb::Stream;
namespace PGraphics = Core::Vkb::Graphics;
namespace PCheck = PStream::Outcheck;
bool ParticleParallel() {
    static const char* e=std::getenv("TLG_M5_PARTICLE_PLAN");
    return e && e[0]=='1';
}
bool ParticleTrial() {
    static const bool enabled=[] {
        auto setting=[](auto key)->std::string_view {
            const char* p=std::getenv(key);
            return p?p:"";
        };
        return PT::TrialEnabled(setting("TLG_IGPU"),setting("TLG_IGPU_PARTICLE_TRIAL"),
            Particles()==ParticleMode::Own && CompositeEnabled(),
            ParticleParallel() || !setting("TLG_M5_PARTICLE_FUSE").empty() ||
            !setting("TLG_M5_PARTICLE_ROWS").empty());
    }();
    return enabled;
}
struct ParticleLayer {
    std::atomic<u64> offered{}, checked{}, same{}, changed{}, wrong{}, caught{}, blind{},
                     taken{}, draws{}, fallbacks{}, discarded{}, split{}, gpu{}, gpu_ns{}, cpu_ns{}, restored{};
    nlohmann::json Report() const {
        return {{"offered",offered.load()},{"checked",checked.load()},{"same",same.load()},
                {"restored",restored.load()},{"changed_equal",changed.load()},{"wrong",wrong.load()},{"caught",caught.load()},
                {"blind",blind.load()},{"taken",taken.load()},{"draws",draws.load()},
                {"fallbacks",fallbacks.load()},{"discarded",discarded.load()},{"split",split.load()},
                {"gpu",gpu.load()},{"gpu_ns",gpu_ns.load()},{"cpu_ns",cpu_ns.load()}};
    }
};
struct ParticleState {
    struct Entry { std::shared_ptr<const PT::Plan> plan; unsigned pending{}; std::shared_ptr<PT::ParticlePlan> task; unsigned arm{}; };
    std::mutex mutex;
    std::unordered_map<u64,Entry> frames;
    std::map<std::string,u64> refused;
    std::atomic<u64> attempted{}, published{}, publish_ns{};
    std::atomic<u64> queued{}, ready{}, resolved{}, fused{}, rows{};
    std::atomic<unsigned> requested{};
    std::atomic<u64> trial_layers[4]{};
    ParticleLayer layers[2], composite, low;
    std::atomic<u64> detected[3]{}, blind[3]{};
    render::gpu::PassTimer timer;
    std::once_flag endpoint, clock;
    void Note(const char* why) {
        std::scoped_lock lock{mutex};
        ++refused[why?why:"unknown"];
    }
};
ParticleState& ParticleData() {
    static auto* s=new ParticleState; // lifetime of the stream and comparison thread
    return *s;
}
template<class F> bool ParticleRead(F& f) {
    return NativeDraw::GuardedCall([](void* p){(*static_cast<F*>(p))();},&f);
}
using ParticleClock=std::chrono::steady_clock;
u64 ParticleNs(ParticleClock::time_point start) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(ParticleClock::now()-start).count();
}
}
#include "native/frame_passes/particle_composite.inc"
void PublishParticles(u64 scene,u64 camera,u64 frame) {
    auto& s=ParticleData();
    std::call_once(s.endpoint,[]{
        DebugServer::Register("/m4_s21","S21 publication, full and reduced colour comparisons and staged replacements",
            [](const DebugServer::Params& args)->nlohmann::json {
                auto& state=ParticleData();
                std::scoped_lock lock{state.mutex};
                if (const auto i=args.find("arm");i!=args.end() && ParticleTrial())
                    state.requested=PT::TrialArm(i->second,state.requested.load());
                return {{"trial",ParticleTrial()},{"arm",state.requested.load()},
                    {"arms",{state.trial_layers[0].load(),state.trial_layers[1].load(),
                             state.trial_layers[2].load(),state.trial_layers[3].load()}},
                    {"mode",static_cast<int>(Particles())},{"attempted",state.attempted.load()},
                    {"published",state.published.load()},{"publish_ns",state.publish_ns.load()},
                    {"queued",state.queued.load()},{"ready",state.ready.load()},{"resolved",state.resolved.load()},
                    {"fused",state.fused.load()},{"rows",state.rows.load()},
                    {"chain",state.composite.Report()},{"chain_low",state.low.Report()},
                    {"detected",{state.detected[0].load(),state.detected[1].load(),state.detected[2].load()}},
                    {"blind",{state.blind[0].load(),state.blind[1].load(),state.blind[2].load()}},
                    {"refused",state.refused},{"full",state.layers[1].Report()},{"reduced",state.layers[0].Report()}};
            });
    });
    const auto start=ParticleClock::now();
    ++s.attempted;
    // Replace both layers even on a failed publication (rotating frame slots).
    {
        std::scoped_lock lock{s.mutex};
        s.frames.erase(frame);
    }
    PT::Publication pub;
    const char* why=nullptr;
    const auto arm=ParticleTrial()?PT::PublishArm(s.requested.load(),
        s.layers[1].taken.load()>=30,s.layers[0].taken.load()>=30):0u;
    auto task=(ParticleParallel() || (arm&2u))?std::make_shared<PT::ParticlePlan>():nullptr;
    auto read=[&]{why=pub.Read(scene,camera,frame,task?&task->values:nullptr);};
    if(!ParticleRead(read))why="scene-fault";
    if(why)s.Note(why);
    else if(task) {
        if(Core::GeometryOwn::TryPlanValues([task]{task->Resolve();})) ++s.queued;
        std::scoped_lock lock{s.mutex};
        if(s.frames.size()>=8)s.frames.clear();
        // Both readers can consume once. The result can still reject either
        // layer. Re-publication replaces the entry even on a failed read.
        s.frames[frame]={nullptr,3,std::move(task),arm};
        ++s.published;
    } else {
        const unsigned pending=(!pub.plan->reduced.empty()?1u:0u)|(!pub.plan->full.empty()?2u:0u);
        if(pending) {
            auto saved=std::make_shared<PT::Plan>(std::move(*pub.plan));
            std::scoped_lock lock{s.mutex};
            if(s.frames.size()>=8)s.frames.clear(); // overflow -> fallback
            s.frames[frame]={std::move(saved),pending,nullptr,arm};
            ++s.published;
        }
    }
    s.publish_ns+=ParticleNs(start);
}
namespace {
void ParticleCompared(const PCheck::PlaneView& p) {
    auto& l=ParticleData().layers[p.meta->view==10];
    if(p.meta->control) {
        if(p.exact_equal)++l.blind; else ++l.caught;
    } else if(!p.exact_equal)++l.wrong;
    else {
        ++l.same;
        if(p.before && std::memcmp(p.before,p.ref,size_t(p.width)*p.height*p.layers*p.texel))++l.changed;
    }
}
// Bind the material pools at consumption time, under the same game references
// as the fallback. No pool address from the previous publication survives.
const char* ParticleEncode(const std::vector<PT::Batch>& layer,DPlan& out) {
    if(auto why=PT::CheckLayer(out.desc,out.type,layer))return why;
    u64 last=0;
    for(const auto& batch:layer) {
        DBatch b;
        if(batch.model!=last) {
            const u64 data=R<u64>(batch.model+0x38);
            const u64 inner=data?R<u64>(data+0x20):0;
            if(!inner || R<u64>(inner+0x50))return "model";
            const u64 pool=R<u64>(inner+0x48);
            const u64 buffer=pool?R<u64>(pool+0x38):0;
            if(!buffer || !(b.value_580=R<u64>(buffer+0x28)))return "pool";
            b.set_580=true;
            last=batch.model;
        }
        b.first_step=static_cast<u32>(out.steps.size());
        for(const auto& packet:batch.draws)
            out.steps.push_back({0,packet.material,packet.slot,&packet});
        b.step_count=static_cast<u32>(batch.draws.size());
        out.batches.push_back(b);
    }
    out.scanned=out.any_mesh=last!=0;
    return out.steps.empty()?"empty":nullptr;
}
bool RunParticles(DPlan& ref) {
    auto& s=ParticleData();
    const unsigned idx=ref.type==10;
    auto& l=s.layers[idx];
    ++l.offered;
    const auto start=ParticleClock::now();
    const auto refuse=[&](const char* why){++l.fallbacks;s.Note(why);return false;};
    std::shared_ptr<const PT::Plan> pub;
    std::shared_ptr<PT::ParticlePlan> task;
    unsigned arm=0;
    {
        std::scoped_lock lock{s.mutex};
        const auto i=s.frames.find(ref.desc);
        if(i!=s.frames.end() && (i->second.pending&(1u<<idx))) {
            pub=i->second.plan;
            task=i->second.task;
            arm=i->second.arm;
            if(!(i->second.pending&=~(1u<<idx)))s.frames.erase(i);
        }
    }
    if(task) {
        ++s.resolved;
        if(task->ready.load(std::memory_order_acquire)) ++s.ready;
        pub=task->Resolve();
        if(!pub)return refuse("unsupported");
        if((idx?pub->full:pub->reduced).empty())return refuse("unpublished");
    }
    if(!pub)return refuse("unpublished");
    if(!ref.Ok() || !Core::Vkb::Device::Ready() || PStream::Staging())return refuse("not-ready");
    if(!ref.width || !ref.height)return refuse("extent");
    DPlan candidate;
    candidate.render_device=ref.render_device; candidate.ctx=ref.ctx; candidate.view=ref.view;
    candidate.a3=ref.a3; candidate.a4=ref.a4; candidate.desc=ref.desc; candidate.flags=ref.flags;
    candidate.type=ref.type; candidate.width=ref.width; candidate.height=ref.height;
    const char* why=nullptr;
    auto encode=[&]{why=ParticleEncode(idx?pub->full:pub->reduced,candidate);};
    if(!ParticleRead(encode))return refuse("binding-fault");
    if(why)return refuse(why);
    if(candidate.steps.size()!=ref.steps.size())return refuse("reference-size");
    const Core::Vkb::QueueScope queue{Core::Vkb::GraphicsQueue};
    auto& pass=t_c8_decal;
    if(!C8BuildDecalPass(candidate,pass))return refuse(pass.reason);
    if(pass.count!=candidate.steps.size())return refuse("incomplete");
    binding_trial::Layer hints;
    binding_trial::Timer watch_layer(binding_trial::layer);
    const auto mode=Particles();
    const bool exercise=mode==ParticleMode::Exercise;
    const bool compare=mode==ParticleMode::Compare || (exercise && (l.changed<8 || !l.caught));
    // The own path stages the whole layer. DrawNativeEx already checks
    // every live generation, descriptor and decode before Submit. Keep the
    // extra non-mutating probe when the reference loop will run first.
    static const char* fuse=std::getenv("TLG_M5_PARTICLE_FUSE");
    const bool fused=((arm&1u) || (fuse && fuse[0]=='1')) && !compare && !composition.checking;
    auto& first=pass.draws[0].desc;
    if(first.rtv_count!=1 || !first.rtv[0].object || first.rtv[7].object)return refuse("targets");
    if(Core::Vkb::ViewImage image; !Core::Vkb::ViewImageFor(first.rtv[0].id,image) || image.width!=ref.width || image.height!=ref.height)
        return refuse("extent");
    for(u32 i=0;i<pass.count;++i) {
        const auto& d=pass.draws[i].desc;
        const auto& packet=*candidate.steps[i].particle;
        u32 base{};
        if(d.constants.size()<0x1a4)return refuse("constants");
        std::memcpy(&base,d.constants.data()+0x1a0,4);
        if(pass.draws[i].step!=i || d.count!=packet.vertices || d.instances!=packet.instances ||
           base!=packet.firstParticle || !d.fixed || PGraphics::WritesDepthStencil(*d.fixed))return refuse("shape");
        PGraphics::NativeWhy w{};
        if(!fused && !PGraphics::CanDrawNative(d,&w))return refuse(C8WhyName(w));
    }
    if(l.wrong || l.split || s.composite.wrong || s.low.wrong || s.composite.split)return refuse("disabled");
    auto& chain=composition;
    if(chain.rd) {
        if(chain.frame!=ref.desc || chain.rd!=ref.render_device ||
           chain.layers!=(idx?0u:2u) || first.rtv[0].object!=(idx?chain.scene:chain.reduced) ||
           (chain.plan && chain.plan!=pub) || pub->steps.empty() || pub->steps.back()!=PT::Step::Composite)
            return refuse("chain-order");
        chain.plan=pub;
    }
    PGraphics::FlushBatch();
    Target live;
    live.live=true;
    live.base=reinterpret_cast<u8*>(ref.ctx);
    const PGraphics::Site site{.ghidra=DecalDrawSite,.family=static_cast<u8>(Core::C8::Pass::Decal),
        .particle_rows=PT::RowsEnabled() ? &s.rows : nullptr};
    if(chain.rd && chain.checking) {
        if(!SaveLayer(idx,pass))return refuse("chain-save");
        chain.layers|=1u<<idx;
        GenerateDecal(live,ref);
        PGraphics::FlushBatch();
        return true;
    }
    if(!chain.rd && compare) {
        const auto seq=l.checked.load();
        const bool remove=(seq%4)==3;
        const PCheck::Target target{.view_id=R<u64>(first.rtv[0].object+0x10)};
        const PCheck::Meta meta{.frame=DebugServer::PresentCount(),.view=u64(ref.type),.seq=seq,
            .control=remove,.tolerant=ParticleCompared,.keep_reference=true};
        auto* check=PCheck::Begin({&target,1},meta,why);
        if(!check)return refuse(why);
        ++l.checked;
        GenerateDecal(live,ref);
        PGraphics::FlushBatch();
        PCheck::Reference(check);
        bool ok=true;
        if(!remove)for(u32 i=0;i<pass.count;++i) {
            const auto result=PGraphics::DrawNativeEx(pass.draws[i].desc,site);
            if(result.outcome!=PGraphics::DrawOutcome::Recorded){ok=false;break;}
        }
        PGraphics::FlushBatch();
        if(ok)PCheck::Finish(check);
        else {PCheck::Abort(check,"S21 native draw");s.Note("aborted");}
        return true;
    }
    std::call_once(s.clock,[&]{
        const auto& d=Core::Vkb::Device::Instance();
        if(const auto error=s.timer.Make(d.GetDevice(),d.GetAllocator(),d.GetPhysicalDevice().getProperties().limits.timestampPeriod))
            s.Note(error);
    });
    s.timer.Poll([&](u32 layer,std::span<const u64> ns){
        if(layer==2 && !ns.empty()){++s.composite.gpu;s.composite.gpu_ns+=ns[0];}
        if(layer<2 && !ns.empty()){++s.layers[layer].gpu;s.layers[layer].gpu_ns+=ns[0];}
    });
    // Preserve pending map work outside the discardable stage. Only update
    // the engine's exit state after every draw has been staged successfully.
    NativeDraw::FlushPendingMaps();
    PGraphics::FlushBatch();
    if(!PStream::StageBegin())return refuse("stage");
    const auto ticket=s.timer.Take(idx);
    if(ticket)PStream::Defer(PStream::Work::Other,[ticket](vk::CommandBuffer cmd){
        PStream::OwnMemoryOnly(); PStream::BreakPass(cmd); ParticleData().timer.Start(cmd,ticket);
    });
    if(fused) ++s.fused;
    const bool inject=exercise && l.taken==3 && !l.discarded;
    bool ok=true;
    for(u32 i=0;i<pass.count;++i) {
        const auto& desc=pass.draws[i].desc;
        const auto result=slot_replay::capture('P',desc.ps.id,PGraphics::SlotsOf(desc),
            [&]{return PGraphics::DrawNativeEx(desc,site);});
        if(result.outcome!=PGraphics::DrawOutcome::Recorded || (inject && i==pass.count/2)){ok=false;break;}
    }
    PGraphics::FlushBatch();
    if(!ok || !PStream::StagedJobs()) {
        PStream::StageDiscard();
        if(ticket)s.timer.Give(ticket);
        ++l.discarded;
        if(inject && ref.Ok() && BeginRecovery(idx,first.rtv[0].id))
            for(u32 j=0;j<pass.count;++j) recovery.draws.push_back(std::move(pass.draws[j].desc));
        return refuse(inject?"deliberate":"discard");
    }
    if(ticket)PStream::Defer(PStream::Work::Other,[ticket](vk::CommandBuffer cmd){
        PStream::OwnMemoryOnly(); PStream::BreakPass(cmd);
        auto& timer=ParticleData().timer;
        timer.Mark(cmd,ticket,1); timer.Finish(cmd,ticket,2);
    });
    C8DecalBegin(candidate);
    if(PStream::StageCommit().split)++l.split;
    C8BoundaryDevice dev;
    C8DecalEnd(candidate,pass,pass.count,live,false,dev);
    if(chain.rd)chain.layers|=1u<<idx;
    ++l.taken; l.draws+=pass.count; l.cpu_ns+=ParticleNs(start);
    if(ParticleTrial()) ++s.trial_layers[arm];
    return true;
}
}
