// SPDX-License-Identifier: GPL-2.0-or-later
// Inside NativeZPassGen. A check saves the scene just before the first
// layer and the smaller colour attachment immediately after its clear.
// The two depth inputs are read only and shared with the reference.
namespace {
struct Composition {
    u64 rd{}, frame{}, scene{}, reduced{}, low{}, smallDepth{}, depth{}, dsv{};
    bool checking{}, described{};
    unsigned layers{}, fault{};
    u32 width{}, height{}; ///< the full picture's
    PCheck::Check* checks[2]{};
    std::vector<PGraphics::DrawDesc> strips[2];
    PGraphics::DrawDesc triangle;
    std::shared_ptr<const PT::Plan> plan;
};
thread_local Composition composition;
// Only the explicit exercise branch can arm a sample. The original
// command runs through its usual caller before we read its output.
struct RecoveryPicture {
    PCheck::Check* check{};
    std::vector<PGraphics::DrawDesc> draws;
    u32 site{};
};
thread_local RecoveryPicture recovery;
bool BeginRecovery(u32 site, u64 id) {
    if (recovery.check) return false;
    const PCheck::Target t{.view_id=id};
    const PCheck::Meta m{.frame=DebugServer::PresentCount(),.view=0x1c0ull+site,
        .seq=DebugServer::PresentCount(),.keep_reference=true};
    const char* why=nullptr;
    recovery.site=site;
    recovery.check=PCheck::Begin({&t,1},m,why);
    if(!recovery.check) ParticleData().Note(why ? why : "no_recovery_check");
    return recovery.check!=nullptr;
}
constexpr PGraphics::Site CompositeSite{.ghidra=0x01c71500,.family=static_cast<u8>(Core::C8::Pass::Post)};

void ComposedImage(const PCheck::PlaneView& p) {
    auto& s=ParticleData();
    const auto tag=p.meta->tag;
    auto& result=p.meta->view==21?s.composite:s.low;
    if(tag==4) {
        if(p.exact_equal)++result.restored; else ++result.wrong;
    } else if(tag) {
        if(p.meta->view==21) {
            if(p.exact_equal)++s.blind[tag-1]; else ++s.detected[tag-1];
        }
    } else if(!p.exact_equal)++result.wrong;
    else {
        ++result.same;
        if(p.before && std::memcmp(p.before,p.ref,size_t(p.width)*p.height*p.layers*p.texel))++result.changed;
    }
}
bool SaveLayer(unsigned idx,C8DecalPass& pass) {
    auto& r=composition;
    const PCheck::Target t{.view_id=pass.draws[0].desc.rtv[0].id};
    const PCheck::Meta m{.frame=DebugServer::PresentCount(),.view=idx?21ull:9ull,
        .seq=ParticleData().composite.checked.load(),.control=r.fault!=0,
        .tolerant=ComposedImage,.tag=r.fault,.keep_reference=true,.verify_restored=r.fault==4};
    const char* why=nullptr;
    auto* check=PCheck::Begin({&t,1},m,why);
    if(!check){ParticleData().Note(why);return false;}
    r.checks[idx]=check;
    for(u32 i=0;i<pass.count;++i)r.strips[idx].push_back(std::move(pass.draws[i].desc));
    return true;
}
bool ReplayStrips(const std::vector<PGraphics::DrawDesc>& draws) {
    const PGraphics::Site site{.ghidra=DecalDrawSite,.family=static_cast<u8>(Core::C8::Pass::Decal),
        .particle_rows=PT::RowsEnabled() ? &ParticleData().rows : nullptr};
    for(const auto& d:draws)
        if(PGraphics::DrawNativeEx(d,site).outcome!=PGraphics::DrawOutcome::Recorded)return false;
    return !draws.empty();
}
void CompareComposite(const Composition& r) {
    auto& s=ParticleData();
    const Core::Vkb::QueueScope queue{Core::Vkb::GraphicsQueue};
    PGraphics::FlushBatch();
    for(auto* c:r.checks)if(c)PCheck::Reference(c);
    // Never count a partial chain as proof. Restore every acquired attachment
    // even if the second layer was refused or the terminal hook did not run.
    bool ok=r.described && r.layers==3 && r.checks[0] && r.checks[1];
    if(ok && r.fault!=1)ok=ReplayStrips(r.strips[1]);
    if(ok && r.fault!=2)ok=ReplayStrips(r.strips[0]);
    if(ok && r.fault!=3 && r.fault!=4)
        ok=PGraphics::DrawNativeEx(r.triangle,CompositeSite).outcome==PGraphics::DrawOutcome::Recorded;
    PGraphics::FlushBatch();
    for(auto* c:r.checks)if(c) {
        if(ok && r.fault!=4)PCheck::Finish(c);
        else PCheck::Abort(c,ok?"s21_restore_control":"s21_incomplete");
    }
    if(ok)++s.composite.checked;
    else if(r.described) {s.Note("chain-aborted");++s.composite.wrong;}
}
}
ParticleScope::ParticleScope(bool eligible,u64 rd,u64 view,u64 set,u64 environment) {
    if(!eligible || composition.rd || !rd || !view || !set || !environment)return;
    auto& s=ParticleData();
    ++s.composite.offered;
    if(s.composite.wrong || s.low.wrong || s.composite.split)return;
    Composition& r=composition;
    auto gather=[&]{
        r.width=R<u32>(set+0x84); r.height=R<u32>(set+0x88);
        if(R<u32>(set+0x80)!=1 || !r.width || !r.height ||
           R<u32>(rd+0x4090)!=r.width/2 || R<u32>(rd+0x4094)!=r.height/2)return;
        r.frame=view;
        r.scene=R<u64>(set+0x50);
        r.reduced=R<u64>(rd+0x40a0);
        r.low=R<u64>(rd+0x40b0);
        r.smallDepth=R<u64>(rd+0x40c8);
        r.depth=R<u64>(R<u64>(environment+0x50)+0x48);
        r.dsv=R<u64>(R<u64>(rd+0x3b0)+0x48);
        if(r.scene && r.reduced && r.scene!=r.reduced && r.low && r.smallDepth && r.depth && r.dsv)r.rd=rd;
    };
    if(!ParticleRead(gather) || !r.rd){r={};s.Note("composite-input");return;}
    active=true;
    const bool ready=s.composite.changed>=16 && s.low.changed>=8 && s.composite.restored && s.low.restored &&
        s.detected[0] && s.detected[1] && s.detected[2];
    r.checking=Particles()==ParticleMode::Compare || (Particles()==ParticleMode::Exercise && !ready);
    // Four ordinary checks, omit each of the three operations, and force
    // rollback after native draws. The original picture always wins.
    if(r.checking) {
        const unsigned n=s.composite.checked%8;
        r.fault=n<4?0:n-3;
    }
}
void CheckParticleRecovery() {
    if (!recovery.check) return;
    auto& r=recovery;
    const Core::Vkb::QueueScope queue{Core::Vkb::GraphicsQueue};
    PGraphics::FlushBatch();
    PCheck::Reference(r.check);
    bool ok=r.site==2 ? (r.draws.size()==1 &&
        PGraphics::DrawNativeEx(r.draws.front(),CompositeSite).outcome==PGraphics::DrawOutcome::Recorded)
        : ReplayStrips(r.draws);
    PGraphics::FlushBatch();
    if(ok) PCheck::Finish(r.check);
    else {PCheck::Abort(r.check,"s21_failed_recovery_probe");ParticleData().Note("recovery_aborted");}
    r={};
}
ParticleScope::~ParticleScope() {
    if(!active)return;
    auto& r=composition;
    if(r.checking && (r.checks[0] || r.checks[1]))CompareComposite(r);
    if(!r.described)++ParticleData().composite.fallbacks;
    r={};
}
bool CompositeTriangle(u64 rd,u64 ctx,u64 low,u64 smallDepth,u64 depth) {
    auto& r=composition;
    if(!r.rd || r.rd!=rd || r.layers!=3 || r.described || PStream::Staging())return false;
    auto& s=ParticleData();
    auto& c=s.composite;
    auto& d=r.triangle;
    bool valid=false;
    auto describe=[&]{
        if(low!=r.low || smallDepth!=r.smallDepth || depth!=r.depth ||
           R<u64>(rd+0x2d8)!=ctx || R<u32>(ctx+0x4484)!=1 || R<u64>(ctx+0x4488)!=r.scene ||
           R<u64>(ctx+0x44d0)!=r.dsv || R<u64>(ctx+0x130e0))return;
        FrameFullscreen::DrawFacts f;
        f.ps=R<u64>(rd+0x8e8+0x70*16);
        f.target=r.scene; f.dsv=r.dsv;
        f.width=r.width; f.height=r.height; f.blend_field=0x3d50;
        f.depth_state_field=0x3c18; f.factors=0x02523af0;
        f.inputs={r.low,r.smallDepth,r.depth,0}; f.input_count=4;
        if(!f.ps || !FrameFullscreen::DescribeDraw(rd,ctx,f,d) || PGraphics::WritesDepthStencil(*d.fixed))return;
        // TransparentListPass binds a real triangle, like the shading draw of S11.
        // The layout and fetch participate in the backend variant identity.
        d.input_layout=R<u64>(rd+0x3d68);
        const u64 buffer=R<u64>(rd+0x4018);
        if(!d.input_layout || !buffer || R<u64>(ctx+0x68)!=d.input_layout ||
           R<u64>(ctx+0x70)!=buffer || R<u32>(ctx+0x170)!=16 || R<u32>(ctx+0x1f0)!=0)return;
        d.fetch=NativeDraw::FetchObjectFor(d.input_layout,d.vs.object);
        if(!d.fetch)return;
        d.vertex[0]={.slot=0,.buffer=FrameFullscreen::Ref(buffer),.stride=16,.offset=0};
        d.vertex_count=1;
        std::array<u64,24> key{};
        valid=NativeDraw::FixedStateOf(ctx,&key) && key==d.fixed_key;
    };
    if(!ParticleRead(describe) || !valid){s.Note("composite-state");return false;}
    const Core::Vkb::QueueScope queue{Core::Vkb::GraphicsQueue};
    PGraphics::NativeWhy why{};
    if(!PGraphics::CanDrawNative(d,&why)){s.Note(C8WhyName(why));return false;}
    if(r.checking){r.described=true;return false;} // reference first, replay at scope exit
    NativeDraw::FlushPendingMaps();
    PGraphics::FlushBatch();
    if(!PStream::StageBegin())return false;
    const auto ticket=s.timer.Take(2);
    if(ticket)PStream::Defer(PStream::Work::Other,[ticket](vk::CommandBuffer cmd){
        PStream::OwnMemoryOnly(); PStream::BreakPass(cmd); ParticleData().timer.Start(cmd,ticket);
    });
    const auto result=PGraphics::DrawNativeEx(d,CompositeSite);
    PGraphics::FlushBatch();
    const bool inject=Particles()==ParticleMode::Exercise && c.taken==5 && !c.discarded;
    if(result.outcome!=PGraphics::DrawOutcome::Recorded || !PStream::StagedJobs() || inject) {
        PStream::StageDiscard();
        if(ticket)s.timer.Give(ticket);
        ++c.discarded;
        if(inject && result.outcome==PGraphics::DrawOutcome::Recorded && BeginRecovery(2,d.rtv[0].id))
            recovery.draws.push_back(std::move(d));
        s.Note(inject?"composite-deliberate":"composite-discard");
        return false;
    }
    if(ticket)PStream::Defer(PStream::Work::Other,[ticket](vk::CommandBuffer cmd){
        PStream::OwnMemoryOnly(); PStream::BreakPass(cmd);
        auto& timer=ParticleData().timer;
        timer.Mark(cmd,ticket,1);timer.Finish(cmd,ticket,2);
    });
    const std::array<u64,7> views{r.scene};
    NativeDraw::TargetSideEffects(1,views.data(),r.dsv,R<u32>(ctx+0x47ac));
    if(PStream::StageCommit().split)++c.split;
    NativeDraw::DrawContextEffects(ctx,1,3,0,0,true);
    ++c.taken;
    r.described=true;
    return true;
}
