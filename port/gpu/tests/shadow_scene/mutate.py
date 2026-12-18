#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Are the shadow scene's tests able to fail? Breaks one rule at a time in a temporary copy and runs the tests: every change must be caught.
# Usage: mutate.py [text]   (only the mutations whose file or text contains it; host g++; the sources themselves are never changed)
import os,shutil,subprocess,sys,tempfile
root=os.path.abspath(os.path.join(os.path.dirname(__file__),'../..')); tmp=tempfile.mkdtemp()
M=[('visibility.cpp',a,b) for a,b in [
 ("return s > -p.d;","return s >= -p.d;"),("(o.flags & policy::ObjectMask) != 0","false"),("(o.flags & policy::PassOneExclude) != 0","false"),
 ("!o.component_active","false"),("o.state_low == 0","false"),("bool test = !o.component_bypass;","bool test = true;"),
 ("if (s > -r) return false;","if (s > r) return false;"),("if (all) return false; // seen","if (false) return false; // seen"),
 ("a.first < b.first : a.second < b.second","a.first > b.first : a.second < b.second"),("a.first < b.first : a.second < b.second","a.first < b.first : b.second < a.second"),
 ("p.d /= len;",";"),("out.force_once_consumed.push_back(k);",";"),("return (dx * dx + dz * dz) + dy * dy;","return dx * dx + dy * dy;"),
 ("(q.n[2] * cz + w * q.d);\n        const float r = (std::fabs(q.n[0])","(q.n[2] * cz + q.d);\n        const float r = (std::fabs(q.n[0])")]]
M+=[('depth_planner.cpp',a,b) for a,b in [("if (o.instance_group) { // (the instances","if (false) { // (the instances"),("light.camera ? light.camera->view_projection : light.clip_from_world","light.clip_from_world"),
 ("c[4 + row] * w[4 + col]","c[4 + row] * w[4 + row]"),("if (col == 3) v += c[12 + row];",""),("(mat->flags & 0x200) != 0","false"),("(mat->flags & 0x800) != 0 && (*target.view_bits & 0xc) != 0","false"),("(mat->flags & 0x800) != 0 && !target.view_bits","false"),
 ("(o->flags & 0x20) != 0","false"),("split && policy::SurfaceKind","policy::SurfaceKind"),("(mat.flags & 0x2e) != 0 ? 1 : 0","0"),("t.depth.front == FrontFace::Unknown","false"),
 ("p.base_vertex = sec.base_vertex","p.base_vertex = 0"),("t.light != sel.light","false"),("t.slot >= AtlasSlots","false"),("t.slot >= AtlasSlots","t.slot != 0"),("if (t.cached)","if (false)"),
 ("> 1.f + radius","> radius"),("> 1.f + radius","> 1.f"),("p.source = DrawSource::AllInstances;","p.source = DrawSource::AllInstances, p.instances /= 2;"),("(u64{s} * 9 + g->pass) * 0x18","(u64{s} + g->pass) * 0x18"),
 ("g->list_frame != snap.Stamp().frame","false"),("mesh.sections.size() > 1 && g->rule == GroupRule::Sphere && !g->sections_share_instances","false"),("mesh.sections.size() > 1 && g->rule == GroupRule::Sphere","mesh.sections.size() > 1"),
 ("mesh.fetch == VertexFetch::Unknown","false"),("mesh.fetch == VertexFetch::Packed","false"),("cutout || mesh.skinned || o.instance_group","false"),("!mesh.packed_ids.valid() || !mesh.packed_matrices.valid()","!mesh.packed_ids.valid()"),
 ("!Finite(a.floor) || ",""),("a.uv == UvSet::Second","false"),("!mesh.uv1_buffer.valid()","false"),("p.uv_offset = 0, p.uv1_buffer","p.uv1_buffer"),("cutout && mat.alpha_test.cells != 0","false"),
 ("|| sec.base_vertex != 0",""),("!mesh.cell_ids.valid() || !mesh.cell_table.valid()","!mesh.cell_ids.valid()"),("if (!cutout) return refuse(Code::GroupShapeUnimplemented","if (false) return refuse(Code::GroupShapeUnimplemented"),
 ("!mesh.blend_weights.valid()","false"),("cutout && mat.alpha_test.uv != UvSet::First) return refuse(Code::UnprovenFeature, \"instances","false) return refuse(Code::UnprovenFeature, \"instances"),("g->shape == GroupShape::Blend","false"),("g->rule == GroupRule::Sphere)","true)"),
 ("mesh.skinned && mesh.pose_frame != snap.Stamp().frame","false"),("(o.state_high == 1) != mesh.skinned","false"),("a.sampler == 0 ||",""),("!Finite(a.uv_transform)","false"),("mesh.uv_offset > mesh.vertex_stride - 8","false"),
 ("mat.program == VertexProgram::Custom","false"),("mat.program == VertexProgram::Unknown","false"),("p.source == DrawSource::AllInstances && p.instances == 0","false"),("if (collect == nullptr)","if (true)")]]
M+=[('pass_graph.cpp',a,b) for a,b in [
 ("r->lease->storage != r->storage","false"),("bytes > r->lease->bytes - offset","false"),("waits_.push_back(r->writer);",";"),("mark->second == Mark::Open","false"),
 ("std::max(out.uses.back().bytes, u.offset + u.bytes - out.uses.back().offset)","out.uses.back().bytes"),("std::min(opt.packets_per_span, n - at)","opt.packets_per_span"),
 ("if (Overlap(","if (false && Overlap("),("u64{p.first_index} * p.index_bytes","0"),("u64{p.instances} * GroupRec::RecordBytes","128"),("Stage::Indirect, p.args_offset, 20","Stage::Indirect, 0, 20"),
 ("if (p.alpha_texture.valid())","if (false)"),("p.packed_matrices, p.blend_weights, p.cell_ids","p.blend_weights, p.cell_ids"),("if (!k.valid()) continue;","continue;")]]
M+=[('scene_store.h',a,b) for a,b in [("if (p.use_count() > 1)","if (false)"),("++s->generation;","s->generation = 1;"),("s->generation == k.generation ? &*s->value : nullptr;\n    }\n    template <typename R>\n    u64","true ? &*s->value : nullptr;\n    }\n    template <typename R>\n    u64")]]
M+=[('record.cpp',a,b) for a,b in [("if (last == now) return false;","if (last) return false;"),("c.of != schedule_","false"),("if (chunks_[c.span]) return","if (false) return"),("if (!c) return Refusal","if (false) return Refusal"),
("live.load == s.pass.stamp.load && live.atlas == s.pass.target.atlas","live.load == s.pass.stamp.load"),("live.load == s.pass.stamp.load && live.atlas == s.pass.target.atlas","live.atlas == s.pass.target.atlas"),
("state_ = taken ? State::Committed : State::Failed;","state_ = taken ? State::Committed : State::Open;"),("if (state_ == State::Committed) schedule_.reset();",""),
("all.emplace_back(cmd::Clear{p.clear_depth});",""),("s->spans[span].first + i","i"),("bind(instances, cmd::Instances{p.records, p.list});","bind(instances, cmd::Instances{p.records, {}});"),("if (p.alpha_texture.valid()) bind(alpha, cmd::Alpha{p.alpha_texture, p.alpha_test});",""),("p.position_offset, p.uv_offset, pass","p.position_offset, ~0u, pass"),("!(x == cmd::Streams{})","false"),("if (vertex != cmd::Vertex{p.vertex_buffer}) streams.reset();",""),("pass.target.depth.front, p.uv1_buffer.valid()","pass.target.depth.front, false"),("for (const u32 w : s.waits) all.emplace_back(cmd::Wait{w});","")]]
M+=[('depth_planner.cpp',a,b) for a,b in [("if (o.detail_lists)","if (false)"),("!mesh.index_buffer.valid() ||","false ||"),("|| !mesh.vertex_buffer.valid()",""),("(o.flags & 0x9e) != 0","false"),("if (!Finite(o.world_w))","if (false)"),("light.camera ? policy","false ? policy"),("last ? w[col] - cam.eye[0] : w[col]","w[col] - cam.eye[0]"),
 ("((cam.view[4 + c] * y) + (cam.view[c] * x)) + ((cam.view[8 + c] * z) + (unit * ww[col]))","(((cam.view[4 + c] * y) + (cam.view[c] * x)) + (cam.view[8 + c] * z)) + (unit * ww[col])"),("(unit * ww[col])","unit"),
 ("((p[4 + row] * t[1]) + (p[row] * t[0])) + ((p[8 + row] * t[2]) + (p[12 + row] * t[3]))","(((p[4 + row] * t[1]) + (p[row] * t[0])) + (p[8 + row] * t[2])) + (p[12 + row] * t[3])")]]
M+=[('shadow_live/facts.cpp',a,b) for a,b in [("& 0x3fffu","& 0xffffu"),("& 0xfffu}","& 0xffu}"),("(stride != 0 ? stride : 1u)","stride"),("own || tested ? AlphaMode::Cutout","tested ? AlphaMode::Cutout"),
 ("{c(0x10), c(0x14), c(0x18), c(0x1c)}","{c(0x10), c(0x14), c(0x1c), c(0x18)}"),("a.reference = c(0x34);","a.reference = c(0x30);"),("(m.word_d0 & 1) != 0","false"),("a.floor = v.second_reference","a.floor = 0"),("a.reference = tested ? c(0x34) : 0.f","a.reference = c(0x34)"),
 ("tested && (m.flags & 0x10) != 0","(m.flags & 0x10) != 0"),("case 0: r.program = VertexProgram::Unknown; break;",""),("r.program = VertexProgram::SharedDepth, a.uv_transform = {1, 1, 0, 0}; break;","r.program = VertexProgram::SharedDepth; break;"),
 ("m.columns.value_or(unknown)","c(0x18)"),("n <= 4096.f","n <= 4097.f"),("n >= 1.f","n >= -5.f"),("&& n == std::floor(n)",""),("g.cull == 53 ? GroupRule::SphereFacing : GroupRule::Unknown","GroupRule::SphereFacing"),("r.pass = v.pass","r.pass = 1"),
 ("m.vertices.stride == 4 && ",""),("&& m.vertices.bytes % VertexBytes == 0",""),("mesh.vertex_stride = VertexBytes","mesh.vertex_stride = m.vertices.stride"),("if (m.streams_known) mesh.fetch","mesh.fetch"),("m.At(Stream::PackedMatrices).address != 0 ?","m.At(Stream::PackedIds).address != 0 ?"),
 ("buffer(m.At(Stream::CellTable)), mesh.cell_ids = buffer(m.At(Stream::CellIds))","buffer(m.At(Stream::CellIds)), mesh.cell_ids = buffer(m.At(Stream::CellTable))"),("s.triangles * 3","s.triangles"),("static_cast<std::int32_t>(o.base_vertex)","0"),
 ("r.world[4 * c + row] = o.world[4 * row + c]","r.world[4 * c + row] = o.world[4 * c + row]"),("o.world[4 * row + 3]","o.world[12 + row]"),("r.detail_lists = o.detail_lists;",""),("l.camera = v.camera, ",""),("l.cached = v.cached, ",""),
 ("!v.list_owner ? ListMode::Unknown : ",""),("*v.list_owner > 1 ? ListMode::Single : ListMode::Split","ListMode::Split"),("t.slot = v.slot, ","t.slot = 0, "),
 ("r.skin_bounds_ready = o.skin_ready, ","r.skin_bounds_ready = true, "),("mesh.skinned = o.path == 1, ","")]]
M+=[('shadow_live/depth_diff.cpp',a,b) for a,b in [("ba == bb","a == b"),("a < b, d.farther","a > b, d.farther"),("a == clear && b != clear","b != clear"),("!(gap <= d.max_abs)","gap > d.max_abs"),("if (a != clear && b != clear) d.max_steps","if (a != clear) d.max_steps"),("ours.size() != theirs.size() || width == 0","width == 0")]]
M+=[('hidden.cpp',a,b) for a,b in [("!p.posed && ",""),(" && p.source == DrawSource::Single",""),("ago >= o_.again || fresh >= o_.growth","fresh >= o_.growth"),(" || fresh >= o_.growth",""),
 ("return n_.holds && !want_whole_ ? resting_ : none;","return n_.holds ? resting_ : none;"),("!(viewport_ == pass.viewport) || ",""),(" || !(light_ == pass.light)",""),("s.seen + 1 != frame_ || !(s.packet == p)","!(s.packet == p)"),("s.seen + 1 != frame_ || !(s.packet == p)","s.seen + 1 != frame_"),
 ("s.since = frame_, s.hidden = false, s.unseen = 0;\n    };","s.hidden = false, s.unseen = 0;\n    };"),("s.since = frame_, s.hidden = false, s.unseen = 0;\n    };","s.since = frame_, s.unseen = 0;\n    };"),("!(it->second == k)","false"),
 ("it->second.seen == frame_ && it->second.since <= held_from_","it->second.seen == frame_"),("it->second.seen == frame_ && it->second.since <= held_from_","it->second.since <= held_from_"),("if (s.seen == frame_) --s.seen;","{}"),
 ("(asked && !IsCutout(p.variant) ? order : rest)","(asked ? order : rest)"),("(asked && !IsCutout(p.variant) ? order : rest)","(!IsCutout(p.variant) ? order : rest)"),("if (m.opaque[i]) witnesses_","if (false) witnesses_"),("it->second.since <= m.frame && ",""),
 ("if (!whole) resting_.erase(i)","if (false) resting_.erase(i)"),("samples.size() != m.sections.size()","false"),("measure != open_.number) return;","false) return;"),("measure == open_.number) open_ = {}","true) open_ = {}"),("open_.sections.size() >= o_.probes","false"),("&& room != 0;",";"),
 # launch two3: what is behind the names, two measurements, the rule's own check
 ("s.content != 0 && CanBeStill(s.packet)","CanBeStill(s.packet)"),("} else if (s.content != content) {","} else if (false) {"),("s.content != content) {\n                another(s), s.content = content, ++n_.rewritten, out.again = true;","false) {\n                another(s), s.content = content, ++n_.rewritten, out.again = true;"),
 ("if (contents) contents(asked_, answers_);",""),("if (CanBeStill(p)) asked_.push_back(&p);","asked_.push_back(&p);"),("(unsure_ && ago >= o_.confirm)","false"),("(unsure_ && ago >= o_.confirm)","unsure_"),("(unsure_ && ago >= o_.confirm)","ago >= o_.confirm"),
 ("(o_.confirm != 0 ? 1u : 0u)","0u"),("n_.contradicted == 0 && ",""),("n_.contradicted++ == 0) n_","false) n_"),("if (n_.contradicted != 0) return Break(), ","if (false) return Break(), "),("s.hidden = false, s.unseen = 0;\n    n_.broken","s.hidden = false;\n    n_.broken")]]
M+=[('still.cpp',a,b) for a,b in [("return !p.posed && ","return "),(" && p.source == DrawSource::Single",""),("!same && !resting.empty()","false"),("!(it->second == k) || names","names"),
 ("if (!same) n_.forgotten += n_.holds, Drop(), sections_.clear(), facts_ = facts;","if (false) {}"),("if (away || other) {","if (other) {"),("if (away || other) {","if (away) {"),
 ("it->second.member && it->second.seen == frame_) return false","it->second.member) return false"),("frame_ - s.since >= o_.still && ",""),(" && frame_ >= s.shunned && !s.proving; };"," && !s.proving; };"),("if (!full) resting_.erase(i), resting_sections_.erase(i);","(void)full;"),
 ("indices * 100 >= u64{o_.least} * whole","true"),("frame_ - made_at_ >= o_.pause","true"),("waiting * 100 >= u64{o_.growth} * n_.indices","false"),("if (may_join && !may_join(s.packet).ok)","if (false)"),("pass.keep = true, ",""),
 # review of 098cb83b: generations, proving, the alpha test's own facts, what a copy is worth
 ("|| !(it->second.packet.instance == n.instance)) continue;",") continue;"),("if (!(s.packet.instance == p.instance) || ","if ("),("!(s.packet.vertex_buffer == p.vertex_buffer) || ",""),(" || !(s.packet.index_buffer == p.index_buffer)) s.shunned = 0",") s.shunned = 0"),
 ("(same_alpha || !IsCutout(s->second.packet.variant))","true"),("(same_alpha || !IsCutout(s->second.packet.variant))","same_alpha"),("else if (!same_alpha) {","else if (false) {"),("if (IsCutout(s.packet.variant)) lost_ = lost_ || s.member, s.member = false, s.since = frame_;","lost_ = lost_ || s.member, s.member = false, s.since = frame_;"),
 ("lost_ = lost_ || s.member, s.member = false, s.since = frame_;\n    }","lost_ = lost_ || s.member, s.member = false;\n    }"),("Bits(a.second_reference, b.second_reference) && a.sampler == b.sampler","a.sampler == b.sampler"),("Bits(a.second_reference, b.second_reference) && a.sampler == b.sampler","Bits(a.second_reference, b.second_reference)"),
 ("a.ok && s.looked && s.content == a.content","a.ok && s.looked"),("a.ok && s.looked && s.content == a.content","a.ok"),("if (s.proving) s.shunned = frame_ + o_.shun;",""),("it->second.proving = true","it->second.proving = false"),
 ("u64{o_.retry} << std::min(s.refusals, 16u)","u64{o_.retry}"),("frame_ - made_at_ >= o_.late && ",""),("frame_ - made_at_ >= o_.late && waiting * 100 >= n_.indices","false"),("worth = waiting >= o_.worth","worth = true"),(" && indices >= o_.worth;",";")]]
M+=[('still.h',a,b) for a,b in [("if (serial <= serial_) return Use::Draw;",""),("holds_ == layer && layer != 0 && unchanged(label_)","layer != 0 && unchanged(label_)"),("holds_ == layer && layer != 0 && unchanged(label_)","holds_ == layer && layer != 0"),
 ("holds_ = 0;\n            return Use::Draw;","return Use::Draw;"),("holds_ = layer, label_ = label;","holds_ = layer;")]]
M+=[('content.h',a,b) for a,b in [("open_.empty() ? now_ : open_.front() - 1","now_"),("open_.front() - 1","open_.front()"),("std::erase(open_, stamp);","open_.clear();"),("open_.push_back(++now_);","open_.push_back(now_);")]]
# the shared framework (render_core): its graph, its recorder, its store as a second client uses them
M+=[('render_core/graph.cpp',a,b) for a,b in [("bytes > r->lease->bytes - offset","false"),("if (!target.write) continue;","if (target.write) continue;"),("base = target.hold->base + target.offset","base = target.hold->base"),
 ("&u != &target && u.resource == target.resource","false && u.resource == target.resource"),("out.uses.back().write == u.write && ",""),
 ("after.insert(w->second);\n            } else if","; \n            } else if"),("if (const auto w = writer.find(k); w != writer.end()) after.insert(w->second);",""),("if (reader != id) after.insert(reader);",";"),("writer[k] = id, readers[k].clear();","writer.try_emplace(k, id), readers[k].clear();"),
 ("out.level[a - 1] + 1","out.level[a - 1]"),("id < node && id","id <= node && id"),("++s.content, s.ready = Readiness::Pending","s.ready = Readiness::Pending"),("u.write ? !has(p.writes) : ","false ? false : "),("frame.Find(k) == nullptr","false")]]
M+=[('render_core/importer.h',"ranges_.try_emplace({address, bytes})","ranges_.try_emplace({address, 64})")]
M+=[('render_core/image_diff.cpp',a,b) for a,b in [("d.x0 = x0, d.y0 = y0;\n    return d;\n}\n}","return d;\n}\n}"),("ours.size() % row != 0","false")]]
from concurrent.futures import ThreadPoolExecutor
import glob
def place(f,a):
    # (a rule may have moved into the shared framework: the one file that has it)
    own=f if '/' in f else 'shadow_scene/'+f
    if os.path.exists(f'{root}/native/{own}') and open(f'{root}/native/{own}').read().count(a)>0: return own
    has=[x for x in glob.glob(root+'/native/render_core/*') if a in open(x).read()]
    return 'render_core/'+os.path.basename(has[0]) if len(has)==1 else own
FLAGS="-std=c++20 -ffp-contract=off -w -O0"
def sources(d):
    # (binary, its include folders, its files): the shadow scene's tests and the framework's second client
    g=lambda pat: sorted(glob.glob(d+pat))
    return [('t',[d+'/native',d+'/tests/shadow_scene'],g('/native/shadow_scene/*.cpp')+[d+'/native/shadow_live/facts.cpp']+g('/native/render_core/*.cpp')+g('/tests/shadow_scene/*.cpp')),
            ('u',[d+'/native'],g('/native/render_core/*.cpp')+[d+'/tests/render_core/client.cpp'])]
def copy(d):
    shutil.rmtree(d,ignore_errors=True)
    for x in ('native/shadow_scene','native/render_core','native/shadow_live','tests/render_core','tests/shadow_scene'): shutil.copytree(f'{root}/{x}',f'{d}/{x}')
def obj(d,b,f): return f"{d}/{b}-{os.path.relpath(f,d).replace('/','_')}.o"
def compile(d,b,inc,f):
    return subprocess.run(f"g++ {FLAGS} -DSHADOW_S2 -DSHADOW_S3 {' '.join('-I'+x for x in inc)} -c {f} -o {obj(d,b,f)}",shell=True,capture_output=True,text=True)
base=tmp+'/base'
def prepare():
    copy(base)
    with ThreadPoolExecutor(6) as ex:
        for c in ex.map(lambda x: compile(base,*x),[(b,inc,f) for b,inc,fs in sources(base) for f in fs]):
            if c.returncode: sys.exit('the unchanged sources do not compile: '+c.stderr[:400])
def run(i):
    # a changed .cpp is compiled alone and linked with the unchanged objects; a changed header means everything again
    f,a,b=M[i]; d=f'{tmp}/{i}'; copy(d)
    p=f'{d}/native/{place(f,a)}'
    if not os.path.exists(p): return i,'GONE'
    s=open(p).read()
    if s.count(a)!=1: return i,'BADMUT %d'%s.count(a)
    open(p,'w').write(s.replace(a,b))
    r=0
    for name,inc,fs in sources(d):
        if r!=0: break
        objects=[]
        for x in fs:
            if p.endswith('.cpp') and x!=p: objects.append(obj(base,name,base+x[len(d):])); continue
            c=compile(d,name,inc,x)
            if c.returncode: return i,'NOCOMPILE '+c.stderr[:200]
            objects.append(obj(d,name,x))
        if subprocess.run(['g++',*objects,'-o',f'{d}/{name}'],capture_output=True).returncode: return i,'NOLINK'
        try: r=subprocess.run([f'{d}/{name}'],capture_output=True,timeout=30).returncode
        except subprocess.TimeoutExpired: r='hang'
    shutil.rmtree(d,ignore_errors=True)
    return i,'SURVIVED' if r==0 else 'caught'
if len(sys.argv)>1: M=[m for m in M if sys.argv[1] in m[0] or sys.argv[1] in m[1]]
M.append(("record.cpp","if (last == now) return false;","if (last == now) return false;")) # (baseline: nothing changed, must pass)
prepare()
if run(len(M)-1)[1]!='SURVIVED': sys.exit('the unchanged sources do not pass: '+run(len(M)-1)[1])
M.pop()
with ThreadPoolExecutor(6) as ex: res=list(ex.map(run,range(len(M))))
print(sum(r=='caught' for _,r in res),'caught of',len(M))
for i,r in res:
    if r!='caught': print(r,M[i][0],'|',M[i][1][:80].replace('\n',' '))
shutil.rmtree(tmp,ignore_errors=True)
sys.exit(any(r!='caught' for _,r in res))
