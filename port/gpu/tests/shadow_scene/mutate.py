#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Are the shadow scene's tests able to fail? Breaks one rule at a time in a temporary copy and runs the tests: every change must be caught.
# Usage: mutate.py   (host g++; the sources themselves are never changed)
import os,shutil,subprocess,sys,tempfile
root=os.path.abspath(os.path.join(os.path.dirname(__file__),'../..')); tmp=tempfile.mkdtemp()
M=[('visibility.cpp',a,b) for a,b in [
 ("return s > -p.d;","return s >= -p.d;"),("(o.flags & policy::ObjectMask) != 0","false"),("(o.flags & policy::PassOneExclude) != 0","false"),
 ("!o.component_active","false"),("o.state_low == 0","false"),("bool test = !o.component_bypass;","bool test = true;"),
 ("if (s > -r) return false;","if (s > r) return false;"),("if (all) return false; // seen","if (false) return false; // seen"),
 ("a.first < b.first : a.second < b.second","a.first > b.first : a.second < b.second"),("a.first < b.first : a.second < b.second","a.first < b.first : b.second < a.second"),
 ("p.d /= len;",";"),("out.force_once_consumed.push_back(k);",";"),("return (dx * dx + dz * dz) + dy * dy;","return dx * dx + dy * dy;"),
 ("(q.n[2] * cz + w * q.d);\n        const float r = (std::fabs(q.n[0])","(q.n[2] * cz + q.d);\n        const float r = (std::fabs(q.n[0])")]]
M+=[('depth_planner.cpp',a,b) for a,b in [
 ("c[4 + row] * w[4 + col]","c[4 + row] * w[4 + row]"),("if (col == 3) v += c[12 + row];",""),("(mat->flags & 0x200) != 0","false"),("(mat->flags & 0x800) != 0","false"),
 ("(o->flags & 0x20) != 0","false"),("split && policy::SurfaceKind","policy::SurfaceKind"),("(mat->flags & 0x2e) != 0 ? 1 : 0","0"),("det < 0.f &&","false &&"),
 ("p.base_vertex = sec.base_vertex","p.base_vertex = 0"),("t.light != sel.light","false"),("if (t.cached)","if (false)")]]
M+=[('pass_graph.cpp',a,b) for a,b in [
 ("r->lease->storage != r->storage","false"),("bytes > r->lease->bytes - offset","false"),("waits.insert(r->writer);",";"),("mark->second == Mark::Open","false"),
 ("std::max(merged.back().bytes, u.offset + u.bytes - merged.back().offset)","merged.back().bytes"),("std::min(opt.packets_per_span, n - at)","opt.packets_per_span"),
 ("if (Overlap(","if (false && Overlap("),("u64{p.first_index} * p.index_bytes","0")]]
M+=[('scene_store.h',a,b) for a,b in [("if (p.use_count() > 1)","if (false)"),("++s->generation;","s->generation = 1;"),("s->generation == k.generation ? &*s->value : nullptr;\n    }\n    template <typename R>\n    u64","true ? &*s->value : nullptr;\n    }\n    template <typename R>\n    u64")]]
M+=[('record.cpp',a,b) for a,b in [("if (last == now) return;","if (last) return;"),("c.of != schedule_","false"),("if (chunks_[c.span]) return","if (false) return"),("if (!c) return Refusal","if (false) return Refusal"),
("live.load != p.stamp.load || !(live.atlas == p.target.atlas)","live.load != p.stamp.load"),("live.load != p.stamp.load || !(live.atlas == p.target.atlas)","!(live.atlas == p.target.atlas)"),
("state_ = taken ? State::Committed : State::Failed;","state_ = taken ? State::Committed : State::Open;"),("if (state_ == State::Committed) schedule_.reset();",""),
("all.emplace_back(cmd::Clear{p.clear_depth});",""),("s->spans[span].first + i","i"),("for (const u32 w : schedule_->waits) all.emplace_back(cmd::Wait{w});","")]]
from concurrent.futures import ThreadPoolExecutor
def run(i):
    f,a,b=M[i]; d=f'{tmp}/{i}'; shutil.rmtree(d,ignore_errors=True)
    shutil.copytree(root+'/native/shadow_scene',d+'/native/shadow_scene'); shutil.copytree(root+'/tests/shadow_scene',d+'/tests/shadow_scene')
    p=f'{d}/native/shadow_scene/{f}'; s=open(p).read()
    if s.count(a)!=1: return i,'BADMUT %d'%s.count(a)
    open(p,'w').write(s.replace(a,b))
    defs=['-DSHADOW_S2','-DSHADOW_S3']
    c=subprocess.run(f"g++ -std=c++20 -ffp-contract=off -w -O0 {' '.join(defs)} -I{d}/native -I{d}/tests/shadow_scene {d}/native/shadow_scene/*.cpp {d}/tests/shadow_scene/*.cpp -o {d}/t",shell=True,capture_output=True,text=True)
    if c.returncode: return i,'NOCOMPILE '+c.stderr[:200]
    try: r=subprocess.run([d+'/t'],capture_output=True,timeout=20).returncode
    except subprocess.TimeoutExpired: r='hang'
    shutil.rmtree(d,ignore_errors=True)
    return i,'SURVIVED' if r==0 else 'caught'
with ThreadPoolExecutor(6) as ex: res=list(ex.map(run,range(len(M))))
print(sum(r=='caught' for _,r in res),'caught of',len(M))
for i,r in res:
    if r!='caught': print(r,M[i][0],'|',M[i][1][:80].replace('\n',' '))
shutil.rmtree(tmp,ignore_errors=True)
sys.exit(any(r!='caught' for _,r in res))
