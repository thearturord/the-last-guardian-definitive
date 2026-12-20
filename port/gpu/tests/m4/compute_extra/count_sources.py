# SPDX-License-Identifier: GPL-2.0-or-later
"""Where the 12 unplanned compute programs take their thread count from. Offline, nothing is launched.

  count_sources.py spirv MODULES DISASM   which word is compared with the global invocation index
  count_sources.py survey STATS.json      the TLG_M4_COUNTS survey: groups against that word, and what the other words hold
  count_sources.py indirect MODULES DISASM        what the tile cull's 24-byte argument buffer holds (clear values, atomics)

MODULES: the capture's SPIR-V modules (shNNN files, named by an embedded "0x<hash>" string, as skin_lifetime.names).
DISASM: the same modules disassembled with `spirv-dis --raw-id shNNN -o DISASM/shNNN.spvasm` (tlg-dev distrobox).
The dispatch dimensions in a survey are only compared with, never used to find, a count.
"""
import json
import re
import sys
from collections import Counter
from pathlib import Path

CONSTANT = ('54b67dbe', 'c47e2cf0', 'e15f3156', '9369a7f3', 'b664417a', '13c0900c', '48ff2aab', '9a6cbac7')
INDIRECT = ('f3d1253d', 'c7bc26c4', '2c06b143', 'e9523c39')
# None means this comparison pattern was not found. It cannot prove the grid size.
EXPECT = {'54b67dbe': (0, 0), 'c47e2cf0': (0, 0), 'e15f3156': (0, 2), '9369a7f3': (0, 2), 'b664417a': (0, 2),
          '13c0900c': (0, 104), '48ff2aab': None, '9a6cbac7': None}
TILE_CLEAR, TILE_RANGE = '9c667237', 'd3bcee20'
COMPARE = {'OpUGreaterThan', 'OpULessThan', 'OpULessThanEqual', 'OpUGreaterThanEqual',
           'OpSGreaterThan', 'OpSLessThan', 'OpSLessThanEqual', 'OpSGreaterThanEqual'}


def modules_by_hash(modules):
    out = {}
    for p in Path(modules).iterdir():
        ids = {f'{int(s, 16):08x}' for s in re.findall(rb'0x([0-9a-fA-F]{1,16})\x00', p.read_bytes())}
        if len(ids) == 1:
            out.setdefault(ids.pop(), p.name)
    return out


class Module:
    def __init__(self, path):
        self.defs, self.binding, self.builtin, self.const, self.composite = {}, {}, {}, {}, {}
        self.body = []
        self.local_size = None
        inside = False
        for line in Path(path).read_text().splitlines():
            t = line.split()
            if not t:
                continue
            if t[0] == 'OpExecutionMode' and t[2] == 'LocalSize':
                self.local_size = tuple(map(int,t[3:]))
            if t[0] == 'OpDecorate' and len(t) >= 4:
                if t[2] == 'Binding':
                    self.binding[t[1]] = int(t[3])
                elif t[2] == 'BuiltIn':
                    self.builtin[t[1]] = t[3]
            if len(t) >= 3 and t[1] == '=':
                self.defs[t[0]] = (t[2], t[3:])
                if t[2] == 'OpConstant':
                    self.const[t[0]] = t[4]
                elif t[2] == 'OpConstantComposite':
                    self.composite[t[0]] = t[4:]
            if len(t) >= 3 and t[2] == 'OpFunction':
                inside = True
            if inside:
                self.body.append(t)

    def num(self, ref):
        v = self.const.get(ref)
        return int(v) if v is not None and re.fullmatch(r'-?\d+', v) else None

    def word(self, ref):
        """(binding, word) when ref loads a constant index of a binding, else None."""
        op, a = self.defs.get(ref, (None, []))
        if op != 'OpLoad':
            return None
        op, a = self.defs.get(a[1], (None, []))
        if op != 'OpAccessChain' or len(a) != 4 or a[1] not in self.binding or self.num(a[2]) != 0:
            return None
        w = self.num(a[3])
        return None if w is None else (self.binding[a[1]], w)

    def builtin_x(self, ref):
        op, a = self.defs.get(ref, (None, []))
        if op != 'OpCompositeExtract' or a[-1] != '0':
            return None
        op, b = self.defs.get(a[1], (None, []))
        return self.builtin.get(b[1]) if op == 'OpLoad' else None

    def is_gid(self, ref):
        """WorkgroupId.x * 64 + LocalInvocationId.x."""
        op, a = self.defs.get(ref, (None, []))
        if op != 'OpIAdd':
            return False
        for m, l in ((a[1], a[2]), (a[2], a[1])):
            op2, b = self.defs.get(m, (None, []))
            if op2 == 'OpIMul' and self.builtin_x(l) == 'LocalInvocationId':
                if {self.builtin_x(b[1]), self.num(b[2])} == {'WorkgroupId', 64} or \
                   {self.builtin_x(b[2]), self.num(b[1])} == {'WorkgroupId', 64}:
                    return True
        return False

    def bound(self):
        for t in self.body:
            if len(t) >= 6 and t[1] == '=' and t[2] in COMPARE:
                x, y = t[4], t[5]
                for c, g in ((x, y), (y, x)):
                    if self.word(c) and self.is_gid(g):
                        return self.word(c), t[2], 'count first' if c == x else 'gid first', t[0]
        return None

    def guards_body(self, bound):
        # Check the two actual structured branches in these captures.
        # This is not a proof of dominance for arbitrary shader programs.
        _, op, order, pred = bound
        if order != 'count first':
            return False
        for j,t in enumerate(self.body):
            if t[0] != 'OpBranchConditional' or j == 0:
                continue
            merge = self.body[j-1]
            if merge[0] != 'OpSelectionMerge' or merge[1] != t[3] or t[2] == t[3]:
                continue
            if op == 'OpUGreaterThan' and pred == t[1]:
                return True
            inv, args = self.defs.get(t[1], (None, []))
            if op == 'OpULessThanEqual' and inv == 'OpLogicalNot':
                either, sides = self.defs.get(args[1], (None, []))
                if either == 'OpLogicalOr' and pred in sides[1:]:
                    return True
        return False

    def stores(self, binding):
        out = []
        for t in self.body:
            if t[0] == 'OpStore':
                op, a = self.defs.get(t[1], (None, []))
                if op == 'OpAccessChain' and self.binding.get(a[1]) == binding:
                    out.append((self.index(a[3]), t[2]))
        return out

    def index(self, ref):
        n = self.num(ref)
        if n is not None:
            return n
        op, a = self.defs.get(ref, (None, []))
        if op == 'OpIAdd' and self.num(a[1]) is not None and self.num(a[2]) is not None:
            return self.num(a[1]) + self.num(a[2])
        return ref

    def value(self, ref):
        op, a = self.defs.get(ref, (None, []))
        if op == 'OpCompositeExtract' and a[1] in self.composite:
            return self.num(self.composite[a[1]][int(a[2])])
        return self.num(ref)

    def atomics(self, binding):
        hits = Counter()
        for t in self.body:
            if len(t) >= 4 and t[1] == '=' and t[2].startswith('OpAtomic'):
                op, a = self.defs.get(t[4], (None, []))
                if op == 'OpAccessChain' and self.binding.get(a[1]) == binding:
                    hits[(t[2], self.index(a[3]), self.num(t[-1]))] += 1
        return hits


def spirv(modules, disasm):
    names = modules_by_hash(modules)
    bad = 0
    for h in CONSTANT:
        m = Module(Path(disasm) / f'{names[h]}.spvasm')
        b = m.bound()
        got = b[0] if b else None
        ok = bool(m.body) and m.local_size is not None and got == EXPECT[h]
        if EXPECT[h] is not None:
            ok = ok and m.local_size == (64,1,1) and m.guards_body(b)
        bad += not ok
        print(f'{h} {names[h]:>8}: bound {got} ({b[1] + ", " + b[2] if b else "pattern absent"})'
              f' expected {EXPECT[h]} {"ok" if ok else "DIFFERS"}')
    print('FAIL' if bad else 'PASS', f'{len(CONSTANT) - bad} of {len(CONSTANT)} comparison patterns as expected')
    return bad


def indirect(modules, disasm):
    names = modules_by_hash(modules)
    clear = Module(Path(disasm) / f'{names[TILE_CLEAR]}.spvasm')
    writes = sorted((i, clear.value(v)) for i, v in clear.stores(0))
    rng = Module(Path(disasm) / f'{names[TILE_RANGE]}.spvasm')
    atom = rng.atomics(0)
    print(f'{TILE_CLEAR} clear writes binding 0 words {writes}')
    print(f'{TILE_RANGE} atomics on binding 0: {dict(atom)}')
    ok = writes == [(0, 0), (1, 1), (2, 1), (3, 0), (4, 1), (5, 1)] and atom == Counter({('OpAtomicIAdd',0,1):16, ('OpAtomicIAdd',3,1):16})
    print('PASS' if ok else 'FAIL', 'two (X,1,1) argument triplets at bytes 0 and 12; X counted by the GPU')
    return not ok


def survey(stats):
    plan = json.loads(Path(stats).read_text())['vkb']['compute']['m4_plan']['count_sources']
    bad = 0
    for h in CONSTANT[:6]:
        row = plan.get(h)
        if not row or not row.get("samples"):
            bad += 1
            print(h, "missing samples")
            continue
        w = EXPECT[h][1] - (104 if h == '13c0900c' else 0)
        n = sum(c for _, c in row['samples'])
        if (n <= 0 or any(c <= 0 for _, c in row['samples']) or
                n + row['missing'] + row['overflow'] != row['total']):
            print(h, 'invalid sample counts')
            bad += 1
        wrong = sum(c for s, c in row['samples'] if s[0] != (s[5 + w] + 63) // 64 or s[1:4] != [1, 1, 64])
        words = [Counter() for _ in range(8)]
        for s, c in row['samples']:
            for i in range(8):
                words[i][s[5 + i]] += c
        few = {i: sorted(words[i]) for i in range(8) if len(words[i]) <= 6}
        print(f'{h}: kept {n} of {row["total"]} (missing {row["missing"]}, beyond cap {row["overflow"]}),'
              f' groups != ceil(word {w}/64): {wrong}; words with few values {few}')
        bad += wrong
        if h == 'e15f3156':
            # word 1 = first index, word 2 = triangles: consecutive meshes tile one index buffer.
            pairs = sorted({(s[6], s[7]) for s, _ in row['samples']})
            starts = {a for a, _ in pairs}
            chained = [(a, t) for a, t in pairs if a + 3 * t in starts]
            print(f'   (first index, triangles) {pairs}; first + 3*triangles is another first index for {chained}')
    print('FAIL' if bad else 'PASS', 'every kept sample: groups = ceil(word / 64)')
    return bad


if __name__ == '__main__':
    cmd, *args = sys.argv[1:] or ['help']
    if cmd == 'spirv':
        sys.exit(bool(spirv(*args)))
    if cmd == 'indirect':
        sys.exit(bool(indirect(*args)))
    if cmd == 'survey':
        sys.exit(bool(survey(*args)))
    print(__doc__)
