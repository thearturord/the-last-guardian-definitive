// SPDX-License-Identifier: GPL-2.0-or-later
// Included next to the mesh reader. The scene adapter retains all context
// updates and fence boundaries. No pointers survive a call to GenerateSkin.
namespace SK = frame_passes::skin;
namespace SKC = Core::Vkb::Compute;
namespace SKG = Core::Vkb::Graphics;
namespace SKS = Core::Vkb::Stream;
namespace SKO = SKS::Outcheck;
enum class M4SkinMode { Off, Check, Exercise, Own };
M4SkinMode SkinMode() {
    static const auto mode=[] {
        const auto* v=std::getenv("TLG_M4_SKIN");
        if(v && !std::strcmp(v,"check")) return M4SkinMode::Check;
        if(v && !std::strcmp(v,"exercise")) return M4SkinMode::Exercise;
        if(v && !std::strcmp(v,"1")) return M4SkinMode::Own;
        return M4SkinMode::Off;
    }();
    return mode;
}
struct SkinStats {
    struct Row {
        std::atomic<u64> offered{}, same{}, wrong{}, sampled{}, taken{}, gpu{}, discarded{}, aborted{};
    } rows[2*SK::count];
    std::atomic<u64> lists{}, async{}, planned{}, diverged{}, cpu_ns{}, owned_cb{}, split{}, fallback{};
    std::mutex mutex;
    std::map<std::string,u64> refused;
    render::gpu::PassTimer timer;
    std::once_flag init;
    void Note(std::string why) {
        std::scoped_lock lock{mutex};
        ++refused[why];
    }
    nlohmann::json Report() {
        auto verdict=SKO::Report()["by_view"];
        nlohmann::json programs=nlohmann::json::object();
        for(unsigned i=0;i<2*SK::count;++i) {
            const auto& r=rows[i];
            if(!r.offered.load())continue;
            programs[fmt::format("{}{:08x}",i>=SK::count?"async-":"",SK::layouts[i%SK::count].hash)] = {
                {"offered",r.offered.load()},{"same",r.same.load()},{"wrong",r.wrong.load()},
                {"sampled",r.sampled.load()},{"aborted",r.aborted.load()},
                {"taken",r.taken.load()},{"gpu",r.gpu.load()},{"discarded",r.discarded.load()},
                {"results",verdict[std::to_string(0x510000u+i)]},
                {"damage",verdict[std::to_string(0x520000u+i)]}};
        }
        std::scoped_lock lock{mutex};
        return {{"mode",unsigned(SkinMode())},{"lists",lists.load()},{"async",async.load()},
                {"planned",planned.load()},{"diverged",diverged.load()},{"split",split.load()},
                {"cpu_ns",cpu_ns.load()},{"owned_cb",owned_cb.load()},{"fallback",fallback.load()},
                {"refused",refused},{"programs",programs}};
    }
};
SkinStats& SkinCounters() { static auto* s=new SkinStats; return *s; }

bool M4SkinRun::Init(u64 matrix_bytes) {
    auto& s=SkinCounters();
    std::call_once(s.init,[&]{
        DebugServer::Register("/m4_skin","M4 pose and normal dispatch ownership",
            [](const DebugServer::Params&){return SkinCounters().Report();});
        if(binding_trial::meters)DebugServer::Register("/binding_trial","Decoder measurements",[](const DebugServer::Params& p) {
            using namespace binding_trial;
            auto i=p.find("mode");
            if(i!=p.end() && i->second.size()==1 && i->second[0]>='0' && i->second[0]<='7')mode.store(i->second[0]-'0');
            return nlohmann::json{{"mode",mode.load()},{"reused",reused.load()},{"checked",checked.load()},{"wrong",wrong.load()},
                {"hint_wrong",hint_wrong.load()},{"hint_checked",hint_checked.load()},{"scratch",scratch.load()},{"hinted",hinted.load()},{"build",build.ns.load()},{"builds",build.calls.load()},
                {"decode",decode.ns.load()},{"decodes",decode.calls.load()},{"layer",layer.ns.load()},{"layers",layer.calls.load()}};
        });
        if(SkinMode()!=M4SkinMode::Check) {
            const auto& d=Core::Vkb::Device::Instance();
            if(const auto error=s.timer.Make(d.GetDevice(),d.GetAllocator(),d.GetPhysicalDevice().getProperties().limits.timestampPeriod))
                s.Note(error);
        }
    });
    ++s.lists;
    if(plan.async)++s.async;
    if(!matrix_bytes){s.Note("no-frame-copy");return false;}
    if(plan.async && !R<u8>(plan.ctx+0x1c7c)){s.Note("idle-async");return false;}
    std::vector<SK::Mesh> meshes;
    meshes.reserve(plan.nodes.size());
    auto read=[&] {
        for(const auto& n:plan.nodes) {
            if(!n.active && !n.normals)continue;
            SK::Mesh m{n.node,R<u32>(n.node+0x34),n.normals?R<u32>(n.node+0x3c):0u,
                       n.active?R<u32>(n.node+0x50):0u,n.active,n.normals,{}};
            if(n.active)m.shaders[0]=R<u64>(plan.device+0x1008+16ull*n.variant);
            if(n.normals)for(unsigned j=1;j<=3;++j)m.shaders[j]=R<u64>(plan.device+0x1438+16*j);
            meshes.push_back(m);
        }
        // Bindings 0..3 can be inherited by the first pose. All the
        // remaining mesh slots are supplied by the mesh publication.
        std::memcpy(srv.data(),reinterpret_cast<const void*>(plan.ctx+(plan.async?0x1d18:0x1980)),32);
    };
    if(!NativeDraw::GuardedCall([](void* f){(*static_cast<decltype(read)*>(f))();},&read) ||
       !SK::Schedule(meshes,matrix_bytes,commands)){s.Note("publication");return false;}
    ++s.planned;
    if(SkinMode()!=M4SkinMode::Check)s.timer.Poll([&](u32 i,std::span<const u64> ns){
        if(i<2*SK::count && !ns.empty())++s.rows[i].gpu;
    });
    return true;
}
void M4SkinRun::Update(u64 object,const u8* data,u32 limit) {
    const auto size=R<u32>(object+0x180);
    for(auto& u:updates) if(!u.object || u.object==object) {
        u.object=object;
        u.bytes.clear();
        if(size && size<=limit)u.bytes.assign(data,data+size);
        return;
    }
}
bool M4SkinRun::Issue(u32 groups,bool fenced,u64 site) {
    auto& s=SkinCounters();
    const auto refuse=[&](std::string why){s.Note(std::move(why));++s.fallback;return false;};
    if(cursor>=commands.size()){++s.diverged;return refuse("extra-command");}
    const auto& cmd=commands[cursor++];
    constexpr u64 sites[]={SkinSiteDispatch,SkinSiteClear,SkinSiteCalculate,SkinSiteNormalize};
    const bool pose=cmd.phase==SK::Phase::Pose;
    const auto ctx=plan.ctx;
    if(cmd.key!=mesh || cmd.groups!=groups || fenced==pose || sites[unsigned(cmd.phase)]!=site ||
       (pose && cmd.matrix!=matrix) || cmd.shader!=R<u64>(ctx+(plan.async?0x1d10:0x4670))) {
        ++s.diverged;return refuse("boundary");
    }
    const auto trial=binding_trial::mode.load(std::memory_order_relaxed);
    binding_trial::Timer build_time(binding_trial::build);
    SKC::DispatchDesc d;
    binding_trial::Scratch storage(d,(trial&2)!=0);
    const auto queue=plan.async?NativeDraw::AsyncContextQueue(ctx):Core::Vkb::GraphicsQueue;
    if(plan.async) {
        C8AsyncDescribeWords(reinterpret_cast<const u8*>(ctx),cmd.shader,cmd.groups,1,queue,d,nullptr,nullptr);
    } else {
        d.queue=SKC::DispatchDesc::Queue::Graphics;
        d.x=cmd.groups;d.y=d.z=1;
        d.cs=C8IcRef(cmd.shader);
        d.gds_base=R<u32>(ctx+0x130b8);
        for(u32 i=0;i<128;++i) {
            const auto view=i<srv.size()?srv[i]:R<u64>(ctx+0x1980+8*i);
            if(view)d.slots.push_back({.kind=1,.slot=u8(i),.object=C8IcRef(view)});
        }
        for(u32 i=0;i<16;++i)if(const auto v=R<u64>(ctx+0x2000+8*i))
            d.slots.push_back({.kind=2,.slot=u8(i),.object=C8IcRef(v)});
        for(u32 i=0;i<16;++i) {
            const auto v=i<cb.size()?cb[i]:R<u64>(ctx+0x500+8*i);
            if(v)d.slots.push_back({.kind=3,.slot=u8(i),.cb={.kind=SKG::ConstRange::Kind::Engine,.buffer=C8IcRef(v)}});
        }
        for(u32 i=0;i<8;++i)if(uav[i])
            d.slots.push_back({.kind=4,.slot=u8(i),.object=C8IcRef(uav[i]),.initial_count=R<u32>(ctx+0x20d8+4*i)});
    }
    for(auto& slot:d.slots) {
        if(slot.kind==3) {
            if(slot.slot<cb.size() && slot.cb.buffer.object!=cb[slot.slot])return refuse("constant-version");
            for(const auto& u:updates)if(u.object && u.object==slot.cb.buffer.object) {
                if(u.bytes.empty())return refuse("constant-size");
                slot.cb.kind=SKG::ConstRange::Kind::Owned;
                slot.cb.offset=u32(d.constants.size());
                slot.cb.size=u32(u.bytes.size());
                d.constants.insert(d.constants.end(),u.bytes.begin(),u.bytes.end());
                ++s.owned_cb;
                break;
            }
        }
        if((slot.kind==1 && slot.slot<srv.size() && srv[slot.slot]!=slot.object.object) ||
           (slot.kind==4 && uav[slot.slot]!=slot.object.object))return refuse("binding-version");
    }
    build_time.stop();
    binding_trial::Pending pending(&d,(trial&1) && SkinMode()!=M4SkinMode::Check);
    SKC::BufferWrites writes;
    SKC::NativeWhy why=SKC::NativeWhy::NotReady;
    if(!SKC::InspectBuffers(d,writes,why))return refuse(C8IcWhy(why));
    const auto layout=SK::Match(writes.program,cmd.phase,writes.buffers,writes.mask,writes.images,writes.samplers);
    if(layout==SK::count)return refuse(fmt::format("layout-{:08x}-{}-{:x}-{}-{}",writes.program,writes.buffers,writes.mask,writes.images,writes.samplers));
    const auto i=layout+(plan.async?SK::count:0u);
    auto& r=s.rows[i];
    const auto serial=++r.offered;
    NativeDraw::FlushPendingMaps();
    SKG::FlushBatch();
    const Core::Vkb::QueueScope scope{queue};
    const SKG::Site where{.ghidra=site,.family=static_cast<u8>(Core::C8::Pass::Skin)};
    if(SkinMode()==M4SkinMode::Check) {
        // Compare every description. Sample actual buffers, including each
        // intermediate normal output before its next in-place write.
        Core::C8::DrawRecord ours;
        Core::C8::PassRecord ref;
        if(!SKC::DescribeNative(d,ours))return refuse("description");
        SKO::Check* check=nullptr;
        const u64 seq=r.sampled.load()+1;
        const bool control=seq%4==0;
        const bool damage=seq%8==0;
        Core::Vkb::BufferWindow probe{};
        // Spread across loading and the animated cave. The async list
        // first appears at the transition. Sample both contexts separately.
        const bool late=s.async.load()>=8;
        if(seq<=(late?40:12) && serial%(plan.async?7:(pose?13:11))==1) {
            std::vector<SKO::Target> targets;
            u32 mask=0;
            for(const auto& slot:d.slots)if(slot.kind==4 && (writes.uavs&(1u<<slot.slot))) {
                SKO::Target t;
                if(!C8SkUavTarget(slot,i,t) || !t.buffer)return refuse("unresolved-output");
                mask|=1u<<slot.slot;
                targets.push_back(t);
            }
            if(mask!=writes.uavs)return refuse("incomplete-outputs");
            if(damage) {
                const auto& t=targets.front();
                if(!Core::Vkb::BufferOfObject(t.buffer,t.offset,t.size,probe) ||
                   !probe.device || probe.offset%4)return refuse("damage-target");
            }
            const char* reason=nullptr;
            check=SKO::Begin(targets,{.frame=DebugServer::PresentCount(),.view=(damage?0x520000u:0x510000u)+i,.seq=seq,
                    .control=control,.queue=queue,.keep_reference=true},reason);
            if(check)++r.sampled;
            else s.Note(reason?reason:"outcheck-busy");
        }
        SKC::SetReferenceSink(&ref,plan.async);
        NativeDraw::IssueDispatch(ctx,groups,1,1,fenced,site,plan.async);
        SKC::SetReferenceSink(nullptr);
        const bool same=ref.draws.size()==1 && Core::C8::SameContent(ours,ref.draws.front());
        if(same)++r.same;else ++r.wrong;
        if(check) {
            SKO::Reference(check);
            bool ok=same;
            if(ok && (!control || damage)) {
                const auto res=SKC::DispatchNativeEx(d,where);
                ok=res.outcome==SKG::DrawOutcome::Recorded && !res.killed;
            }
            if(ok && damage) {
                // A skipped dispatch is invisible if the previous output
                // already matches. Independently break one GPU word after
                // N, inside the saved device range. Finish puts R back.
                const auto use=SKS::BufferUse(probe.buffer,probe.offset,4,true);
                SKS::DeferDeclared(SKS::Work::Other,{use},[probe,use](vk::CommandBuffer buf) {
                    SKS::BreakPass(buf);
                    SKS::Hazard(buf,{use},SKS::Agent::Transfer);
                    buf.fillBuffer(probe.buffer,probe.offset,4,0xdeadbeefu);
                });
            }
            if(ok)SKO::Finish(check);
            else {SKO::Abort(check,"skin-compare");++r.aborted;}
        }
        return true;
    }
    if(!SKS::StageBegin())return refuse("stage");
    const auto ticket=(serial%97==1 || (serial<=5 && !r.gpu.load())) ? s.timer.Take(i) : render::gpu::PassTimer::Ticket{};
    if(ticket)SKS::Defer(SKS::Work::Other,[ticket](vk::CommandBuffer buf){
        SKS::OwnMemoryOnly();SKS::BreakPass(buf);SkinCounters().timer.Start(buf,ticket);
    });
    const auto res=slot_replay::capture(plan.async?'A':'C',d.cs.id,d.slots,
        [&]{return SKC::DispatchNativeEx(d,where);});
    const bool inject=SkinMode()==M4SkinMode::Exercise && serial==12;
    if(res.outcome!=SKG::DrawOutcome::Recorded || res.killed || SKS::StagedJobs()<=u32(bool(ticket)) || inject) {
        SKS::StageDiscard();
        if(ticket)s.timer.Give(ticket);
        ++r.discarded;
        return refuse(inject?"deliberate":"discard");
    }
    if(ticket)SKS::Defer(SKS::Work::Other,[ticket](vk::CommandBuffer buf){
        SKS::OwnMemoryOnly();SKS::BreakPass(buf);auto& timer=SkinCounters().timer;
        timer.Mark(buf,ticket,1);timer.Finish(buf,ticket,2);
    });
    if(SKS::StageCommit().split)++s.split;
    if(plan.async)NativeDraw::AsyncContextEffects(ctx,cmd.groups,1,1,true);
    else NativeDraw::DispatchContextEffects(ctx,cmd.groups,1,1,false,true);
    ++r.taken;
    return true;
}
