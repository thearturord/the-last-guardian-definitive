"""Audit the four display draws. Commands alone cannot pass a picture check."""
import argparse
import json
from pathlib import Path

def judge(post, mode):
    proof = {}
    why = []
    replace = mode != 'verify'
    if post.get("mode") != (1 if replace else 2) or post.get("display_mode") != (3 if replace else 2):
        why.append('wrong mode')
    t = post.get("triangles", {})
    results = post.get("display", {})
    if not results.get("matched_with_game_overlays"):
        why.append('no nonempty overlay')
    for k, n in results.items():
        if n and k not in ('matched','matched_with_game_overlays') and not k.startswith('skip_'):
            why.append(k)
    commands = post.get("commands", [])
    if len(commands) != 16 or any(c.get('different') or not c.get('issued' if replace else 'equal') for c in commands):
        why.append('missing or mismatched post')
    views = post.get('pictures', {}).get('by_view', {})
    for i, label in enumerate(('edges','weights','blend','hdr')):
        def count(k):
            return t.get(k, [0]*4)[i]
        p = views.get(str((372 if replace else 368)+i), {})
        proof[label] = dict(picture=p, actions={k: count(k) for k in t})
        if not count('offered') or bool(count('issued')) != replace:
            why.append(label+' ownership')
        if mode == 'own':
            if not 0 < count('gpu') <= count('issued') or not count('gpu_ns'):
                why.append(label+' GPU execution unproved')
            if count('discarded') or count('issued') != count('offered'):
                why.append(label+' incomplete')
            continue
        if not p or p.get('different', 1) or p.get('control_missed_original_changed', 1):
            why.append(label+' mismatch or missing comparison')
        if not p.get('equal_changed'):
            why.append(label+' no changed reference')
        if replace:
            if not count('discarded') or count('recovery_check') != count('discarded'):
                why.append(label+' discard evidence')
        elif not (count('compared') and count('omitted') and p.get('control_caught')):
            why.append(label+' control')
    return dict(mode=mode, problems=why, results=results, draws=proof)

if __name__ == '__main__':
    a = argparse.ArgumentParser(description=__doc__)
    a.add_argument('stats', type=Path)
    a.add_argument('mode', choices=['verify','recovery','own'])
    args = a.parse_args()
    verdict = judge(json.loads(args.stats.read_text())['vkb']['compute']['m4_post'], args.mode)
    print(json.dumps(verdict, indent=2))
    raise SystemExit(int(bool(verdict['problems'])))
