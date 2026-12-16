#!/usr/bin/env python3
# exp-shadow-scene: census (TLG_SHADOW_CENSUS_DIR output) -> replay fixtures for replay.cpp. This is the adapter side: engine pointers are turned into
# dense ids here and never reach the core. One text file per full light view (view_NNNN.txt) plus device.txt (facts measured over the whole run).
# Floats are written with 9 significant digits (a float32 round-trips exactly through strtof).
# Usage: census_to_fixture.py CENSUS_DIR OUT_DIR
import json, os, struct, sys, collections

# shader object ids of the first capture (no hashes there) -> program hash
OLD_IDS = {89: 0x1368e5e0, 255: 0x26c53528, 93: 0xf2a5da62, 259: 0x268b7235, 95: 0x88d4f2fa, 123: 0xea6c07aa}

def f9(x):
    return format(float(x), '.9g')

def main(src, dst):
    os.makedirs(dst, exist_ok=True)
    # A material's facts are written once per content, to whichever file saw them first, right before the record that used them (same lock): a version
    # gets that record's time. mat_at() gives the version current at a time (a few materials change their flags during a run).
    versions, culls = collections.defaultdict(list), []
    fixed, shaders, srv, spots = {}, {}, {}, []
    for name in ('cull.jsonl', 'spot.jsonl'):
        pending = []
        for line in open(os.path.join(src, name)):
            j = json.loads(line)
            t = j['t']
            if t == 'mat':
                pending.append(j)
            elif 'ns' in j:
                for m in pending:
                    versions[m['p']].append((j['ns'], m))
                pending.clear()
            if t == 'cull':
                culls.append(j)
            elif t == 'fixed':
                fixed[j['fx']] = j
            elif t == 'shader':
                ident = struct.unpack_from('<I', bytes.fromhex(j['head']), 0x10)[0]
                shaders[j['obj']] = j.get('hash') or OLD_IDS.get(ident, ident) # (the first capture had object ids only)
            elif t == 'srv':
                srv[j['obj']] = j
            elif t == 'spot':
                spots.append(j)
    for v in versions.values():
        v.sort(key=lambda x: x[0])
    def mat_at(p, ns):
        v = versions.get(p)
        if not v:
            raise SystemExit(f'material {p:#x} without facts')
        best = v[0][1]
        for t, m in v:
            if t <= ns:
                best = m
        return best
    # What the live importer reads per primitive from the engine's variant (its program hashes): here from every described draw of the run. A pair is a
    # fact only when the run never shows another one for the same (material, mesh). Not captured: the mesh word that selects the packed fetch (mesh + 0x78).
    # Addresses are used again after a load: a draw is matched with the primitives of the last full capture before it, material included.
    def primitives(j):
        return {p['e']: (o['p'], i, o['model'], p) for o in j['objs'] for i, p in enumerate(o.get('prims', []))}
    # (the first capture's draws have no primitive address, and objects share meshes: no draw can be given to its object, so no section comparison)
    attributable = any(d['e'] for j in spots for d in j['draws'])
    programs, at_prim = collections.defaultdict(set), {}
    for j in sorted([c for c in culls if c.get('full')] + spots, key=lambda x: x['ns']):
        if j['t'] == 'cull':
            at_prim = primitives(j)
            continue
        for d in j['draws']:
            hit = at_prim.get(d['e'])
            if hit is not None and hit[3]['mat'] == d['mat']:
                programs[(d['mat'], hit[2])].add((shaders[d['vs']], shaders[d['ps']]))
    if any(len(v) > 1 for v in programs.values()):
        raise SystemExit('a (material, mesh) pair was drawn with two programs')
    by_view = collections.defaultdict(list)
    for line in open(os.path.join(src, 'batches.jsonl')):
        j = json.loads(line)
        by_view[j['view']].append(j)
    # device facts from the described spot draws (verify mode: the game's own path drew)
    draws = collections.Counter()
    for j in spots:
        for d in j['draws']:
            m = mat_at(d['mat'], j['ns'])
            draws[(d['fx'], d['ixt'], d['ixf'], (m['wd4'] & 0x2e) != 0, m['wd4'] & 1, shaders.get(d['vs']), shaders.get(d['ps']))] += 1
    with open(os.path.join(dst, 'device.txt'), 'w') as out:
        out.write('# measured over the census run (non-group spot passes, slot 0); fx = interned fixed state\n')
        for fx, f in fixed.items():
            out.write(f"fixed {fx} compare {f['depth_compare']} write {int(f['depth_write'])} test {int(f['depth_test'])} bias {int(f['depth_bias'])} "
                      f"bias_const {f9(f['bias_const'])} bias_slope {f9(f['bias_slope'])} clamp {int(f['depth_clamp'])} clip {int(f['depth_clip'])} "
                      f"cull {f['cull']} front {f['front']} prim {f['prim']} vp {' '.join(f9(x) for x in f['vp'])} no_color {int(f['no_color'])}\n")
        for (fx, ixt, ixf, two_sided, alpha, vs, ps), n in draws.most_common():
            out.write(f"draws {n} fixed {fx} index_type {ixt} index_format {ixf} mat2e {int(two_sided)} "
                      f"mat_alpha {alpha} vs {vs} ps {ps}\n")
    # category 0 is one list for the whole scene: the objects of a full view are also the inputs of the other light views of the same CullViews call
    # (consecutive records, consecutive places in the light chain). Such a sibling has no occluder planes: 'occ_unknown N' says how many it had.
    views = []
    for i, j in enumerate(culls):
        if not j.get('full'):
            continue
        views.append((f'{len(views):04d}', j))
        for k in (i - 1, i + 1):
            if 0 <= k < len(culls) and not culls[k].get('full') and culls[k]['view'] != j['view'] and culls[k]['index'] - j['index'] == k - i and culls[k]['n'] - j['n'] == k - i and culls[k]['cat0'] == j['cat0']:
                views.append((f'{views[-1][0][:4]}s', dict(culls[k], objs=j['objs'], sibling=True)))
    n_views = len(views)
    for vi, v in views:
        ids, mat_ids = {}, {}
        for o in v['objs']:
            ids.setdefault(o['p'], len(ids))
        def mid(p):
            if p not in mat_ids:
                mat_ids[p] = len(mat_ids)
            return mat_ids[p]
        # the batches line of this view that follows the cull (same view pointer, next in time)
        b = next((x for x in by_view.get(v['view'], []) if x['ns'] > v['ns']), None)
        name = os.path.join(dst, f'view_{vi}.txt')
        with open(name, 'w') as out:
            out.write(f"view {vi} index {v['index']} census_n {v['n']} cat0 {v['cat0']} light_flags {v['l238']} kind {v['kind6d0']}\n")
            if b is not None:
                out.write(f"batches owner40 {b['owner40']} a40 {b['a40']} list0 {b['lists']['l0']}\n")
            if v.get('sibling') and v['nocc']:
                out.write(f"occ_unknown {v['nocc']}\n")
            out.write('eye ' + ' '.join(f9(x) for x in v['eye']) + '\n')
            out.write('clip ' + ' '.join(f9(x) for x in v['clip']) + '\n')
            out.write('planes ' + ' '.join(f9(x) for x in v['planes']) + '\n')
            for k, occ in enumerate(v.get('occ', [])):
                out.write(f"occ {k} {len(occ['planes']) // 4} " + ' '.join(f9(x) for x in occ['planes']) + '\n')
                for op in occ['open']:
                    out.write(f"open {k} {len(op) // 4} " + ' '.join(f9(x) for x in op) + '\n')
            for o in v['objs']:
                st = o['state']
                box = o.get('box', [0.0] * 8)
                world = o.get('world', [0.0] * 16)
                grp = 1 if o.get('grp') else 0
                out.write(f"obj {ids[o['p']]} lo {st & 0xffffffff} hi {st >> 32} f {o['f']} d {1 if o.get('d') else 0} d21c {o.get('d21c', 0)} d24 {o.get('d24', 0)} "
                          f"grp {grp} go_inst {o.get('go_inst', 0)} go_views {o.get('go_views', 0)} o18c {o['o18c']} o188 {o['o188']} src {1 if o.get('src') else 0} "
                          f"matov {int(bool(o.get('matov', False)))} model_rd {1 if o.get('model_rd') else 0} o34 {o['o34']} lods {o['lods']} base {o['kind']} grp40 {o.get('grp40', 0)} grp_cull {o.get('grp_cull', -1)} o3a {o['o3a']} "
                          f"box {' '.join(f9(x) for x in box)} world {' '.join(f9(x) for x in world)}\n")
                for p in o.get('prims', []):
                    out.write(f"prim {ids[o['p']]} {mid(p['mat']) if p['mat'] else -1} {p['first']} {p['tris']} {1 if p.get('sub') else 0} {' '.join(str(x) for x in next(iter(programs.get((p['mat'], o['model']), [(0, 0)]))))}\n")
            for p, i in mat_ids.items():
                m = mat_at(p, v['ns'])
                out.write(f"mat {i} code {m['w15c']} sub {m['w158']} flags {m['wd4']} ro {int(m['ro'])} own {int('c24' in m)} c28 {m.get('c28', 0)} wd0 {m['wd0']}\n")
            # oracle for the section policy: the draws of the first described spot pass after this view's batches were made (passes without groups only)
            s = next((x for x in spots if b is not None and x['ns'] > b['ns'] and x['slot'] == v['index']), None)
            if attributable and s is not None and s['ns'] - v['ns'] < 200e6:
                at_prim = primitives(v)
                for d in s['draws']:
                    who, sec, _, p = at_prim.get(d['e'], (0, -1, 0, {}))
                    out.write(f"draw {ids.get(who, -1)} {sec} {mat_ids.get(d['mat'], -1)} {p.get('first', -1)} {d['tri']} {fixed[d['fx']]['cull']} {shaders[d['vs']]} {shaders[d['ps']]} {d['k']} {d.get('aoff', 0)} {d.get('go_inst', 0)}\n")
            for p, key in v['out']:
                out.write(f"out {ids.get(p, -1)} {f9(key)}\n")
    print(f'{n_views} views, device facts from {sum(draws.values())} draws -> {dst}')

if __name__ == '__main__':
    main(sys.argv[1], sys.argv[2])
