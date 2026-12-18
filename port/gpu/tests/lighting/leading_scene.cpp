// SPDX-License-Identifier: GPL-2.0-or-later
// First S16 list. Reuse the native early-depth selection. Read the game's
// list only after selection and compare object, surface and indexed range.
#include <iostream>
#include "scene_replay/dataset.h"
#include "geometry_live/forward_scene.h"

int main(int argc,char** argv) try {
    using namespace Core::NativeGuest;
    using namespace geometry;
    using namespace geometry::live;
    using dataset::Set;
    const auto checked=[](const std::string& why){if(!why.empty()) throw std::runtime_error(why);};
    if(argc!=2) throw std::runtime_error("expected a dataset");
    Set set;
    checked(set.Open(argv[1]));
    replay::Mapped memory;
    g_image_base=set.about.at("image_base");
    std::vector<replay::Range> ranges;
    for(const auto& r:set.about.at("base").at("ranges")) ranges.push_back({r.at(0),r.at(1)});
    checked(memory.Reserve(ranges));
    checked(memory.Put(set.Runs(set.about.at("base").at("runs")),set.pieces));
    std::map<u64,const dataset::Frame*> at;
    for(const auto& f:set.passes) if(f.line.value("pass","")=="gbuffer") {
        if(!at.emplace(Set::Order(f.line,"memory_batches"),&f).second) throw std::runtime_error("duplicate camera moment");
    }
    // A previous capture has camera lists but no earlier draw tap. Keep
    // its selection-only result distinct from proof of the bound programs.
    std::map<u64,const nlohmann::json*> taps;
    const auto library=nlohmann::json::parse(set.Bytes(Set::Of(set.about.at("library").at("piece"))));
    for(const auto& frame:set.about.at("whole_frames")) {
        if(!frame.contains("s16") || !frame.at("s16").contains("leading_inputs")) continue;
        const auto& s=frame.at("s16");
        const auto& data=s.at("leading_inputs");
        if(!frame.at("seen_to_the_end").get<bool>() || s.contains("error") || data.contains("error") ||
           s.at("n")!=frame.at("n") || data.at("n")!=s.at("n") || data.at("view")!=s.at("view") ||
           data.at("list")!="700" || data.at("reference").at("unread")!=0 ||
           !taps.emplace(s.at("n").get<u64>(),&data.at("reference").at("draws")).second)
            throw std::runtime_error("unpaired earlier draws");
    }
    u32 actual{},controls{};
    Mirror mirror;
    const Catalogue stub{[](ProgramName,bool,bool){return 0u;},1};
    using Range=std::tuple<u64,u64,u32,u32>;
    u32 frames{},matched{},ordered{},draws{},keys{},variants{};
    std::map<ProgramName,u32> programs;
    for(auto& [order,runs]:set.memory) {
        checked(memory.Put(set.Runs(runs),set.pieces));
        if(!at.contains(order)) continue;
        const auto& f=*at.at(order);
        Facts facts;
        facts.frame=f.Number()+1;
        u32 seen{};
        std::optional<Refusal> bad;
        const u64 camera=f.line.at("frame_view");
        if(memory.Guarded([&]{
            bad=Core::GeometryLive::ReadFrame(f.line.at("scene"),f.line.at("view"),camera,facts,seen);
        }) || bad || mirror.Sync(facts,stub,320,180)) throw std::runtime_error("incomplete scene");
        const auto& s=mirror.Get();
        const auto selected=Select(s.frame,facts.camera,0);
        std::vector<Range> ours,reference;
        for(auto& item:std::get<Selection>(selected).bodies) {
            const auto& body=*s.frame.Get<BodyRec>(item.body);
            if(body.placed.flags&0x101020 || body.placed.instance_group) continue;
            const auto& model=*s.frame.Get<ModelRec>(body.placed.mesh);
            for(const auto& section:model.sections) {
                const auto& mat=*s.frame.Get<SurfaceRec>(section.surface);
                if(LayerOf(mat)!=Layer::Early) continue;
                ours.emplace_back(s.bodies.at(item.body),s.surfaces.at(section.surface),section.first,section.count);
            }
        }
        std::vector<ForwardVariant> chosen;
        if(memory.Guarded([&]{
            for(const auto& [id,m,first,n]:ours) {
                const auto body=std::find_if(facts.bodies.begin(),facts.bodies.end(),[&](const auto& b){return b.object.id==id;});
                if(body==facts.bodies.end()) throw std::runtime_error("missing camera body");
                const auto& o=body->object;
                const auto templ=R<u64>(m+0x48);
                const auto token=R<u32>(m+0x1bc);
                const auto handle=token?token:templ?R<u32>(templ+0x24):0;
                u32 name=0;
                if(handle) {
                    const u64 text=R<u64>(Global(0x02716230)+32ull*handle);
                    const auto value=ColourName([&](u32 i){return R<u8>(text+i);});
                    if(!value) throw std::runtime_error("bad technique");
                    name=*value;
                }
                const bool special=R<u64>(m+0x18)==R<u64>(Global(0x069ae968));
                const bool extra=facts.models.at(o.model).streams[0].address!=0;
                const ColourKey expected{R<u32>(m+0x164),0x10000080u|(body->previous_pose?0x80000000u:0u)|
                    (extra?0x100u:0u)|(special?0x200u:0u),R<u32>(o.model+0x78)&0xffffu,name};
                if(auto v=Core::GeometryLive::ReadCachedForward(m,expected)) {
                    chosen.push_back(*v);
                    ++variants;
                    ++programs[v->program];
                } else if(!frames) {
                    const auto variant=R<u64>(m+0x1d0);
                    std::cerr<<"unresolved "<<std::hex<<m<<" wanted "<<expected[1]<<" found "<<(variant?R<u32>(variant+0x24):0)<<std::dec<<'\n';
                }
            }
            const auto array=R<u64>(camera+0x700);
            const auto count=R<u32>(camera+0x708);
            if(!array || !count || count>1024) throw std::runtime_error("bad +700 list");
            for(u32 j=0;j<count;++j) {
                const auto batch=R<u64>(array+8*j);
                if(R<u64>(batch+0x38) || !R<u64>(batch+0x20)) continue;
                const auto primitives=R<u64>(batch+0x58);
                for(u32 i=0;i<R<u16>(batch+100);++i) {
                    const auto p=primitives+i*0x38;
                    const auto m=R<u64>(p+0x18);
                    reference.emplace_back(R<u64>(batch+0x70),m,R<u32>(p+0x10),3*R<u32>(p+0x14));
                    keys+=R<u64>(m+0x1d0)!=0;
                }
            }
        })) throw std::runtime_error("missing batch pages");
        if(!taps.empty()) {
            const auto& recorded=*taps.at(f.Number());
            if(!recorded.is_array() || recorded.size()!=ours.size() || chosen.size()!=ours.size())
                throw std::runtime_error("incomplete leading draw reference");
            for(u32 i=0;i<ours.size();++i) {
                const auto& d=recorded.at(i);
                const auto& program=library.at(d.at("program").get<u32>());
                const auto name=[&](const char* stage) {
                    return std::stoull(program.at(stage).at("hash").get<std::string>(),nullptr,16);
                };
                const auto same=[&](const ForwardVariant& v) {
                    return d.at("submitted")==true && d.at("vs_object")==v.vertex && d.at("ps_object")==v.pixel &&
                        name("vs")==v.program.vertex && name("ps")==v.program.pixel &&
                        std::get<2>(ours.at(i))==d.at("a").at(1) && std::get<3>(ours.at(i))==d.at("a").at(0);
                };
                if(!same(chosen.at(i))) throw std::runtime_error("draw identity mismatch at "+std::to_string(i));
                ++actual;
                auto changed=chosen.at(i);
                changed.program.pixel^=1;
                if(!same(changed)) ++controls;
            }
        }
        ++frames;
        draws+=reference.size();
        ordered+=ours==reference;
        std::sort(ours.begin(),ours.end());
        std::sort(reference.begin(),reference.end());
        matched+=ours==reference;
        std::cout<<"frame "<<f.Number()<<" ours "<<ours.size()<<" reference "<<reference.size()<<" membership "<<(ours==reference)<<'\n';
    }
    for(const auto& [name,n]:programs)
        std::cout<<"pair "<<std::hex<<name.vertex<<"/"<<name.pixel<<std::dec<<" draws "<<n<<'\n';
    std::cout<<"keys "<<variants<<"/"<<draws<<'\n';
    std::cout<<"frames "<<frames<<" ordered "<<ordered<<" matched "<<matched<<" draws "<<draws<<" material cache present "<<keys<<std::endl;
    if(taps.empty()) std::cout<<"Selection only, no leading draw tap"<<std::endl;
    else {
        std::cout<<"recorded shader identities and ranges "<<actual<<", corruptions caught "<<controls<<std::endl;
        if(frames!=taps.size() || actual!=draws || controls!=actual) return 1;
    }
    return frames && draws && matched==frames && ordered==frames && variants==draws ? 0 : 1;
} catch(const std::exception& e) {std::cerr<<"FAIL "<<e.what()<<std::endl;return 1;}
