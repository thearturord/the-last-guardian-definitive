# SPDX-License-Identifier: GPL-2.0-or-later
"""Can an unresolved graphics set between copy and use write a table?
Only accept stores through shader-local or stage output pointers. Do not
infer which buffers were read, or apply this proof to CPU writers.
"""
from pathlib import Path
import json
import subprocess
import sys
from rows import require


def read_only(text):
    pointers={}
    types={}
    entry=logical=body=False
    for line in text.splitlines():
        words=line.split()
        if not words or words[0].startswith(';'):
            continue
        if len(words)>3 and words[1]=='=':
            result=words[0]
            words=words[2:]
            types[result]=words[1]
            if words[0]=='OpTypePointer':
                pointers[result]=words[1]
        op=words[0]
        if op=='OpEntryPoint':
            if words[1] not in ('Fragment','Vertex'):
                return False
            entry=True
        if op=='OpFunctionEnd':
            body=True
        if op=='OpMemoryModel':
            if words[1]!='Logical':
                return False
            logical=True
        if op.startswith(('OpAtomic','OpCopyMemory','OpImageWrite','OpCooperativeMatrixStore',
                          'OpCooperativeVectorStore','OpUntyped','OpMaskedScatter')):
            return False
        if op=='OpStore':
            if pointers.get(types.get(words[1])) not in {'Function','Private','Output'}:
                return False
    # A discard-only depth fragment can have no stores at all.
    return entry and logical and body


def main(root,modules,inventory=Path("table_draws.txt")):
    draws=[tuple(map(int,x.split())) for x in (root/inventory).read_text().splitlines()]
    targets={p for _,p in draws}
    require(targets and len(set(draws))==len(draws),'empty or duplicate draw list')
    seen=set()
    shaders=set()
    for line in (root/'states.jsonl').open():
        if '"name":"vkCreateGraphicsPipelines"' not in line:
            continue
        a=json.loads(line)['function']['args']
        for k,info in zip(a['pPipelines'],a['pCreateInfos'],strict=True):
            if k in targets:
                require(info['pStages'] and info['stageCount']==len(info['pStages']),'incomplete stages')
                seen.add(k)
                shaders.update(s['module'] for s in info['pStages'])
    require(seen==targets,'unknown graphics pipeline')
    failed=[]
    for shader in sorted(shaders):
        text=subprocess.check_output(['spirv-dis','--raw-id',modules/f'sh{shader}'],text=True)
        if not read_only(text):
            failed.append(shader)
        require(not read_only(text+'\n%a = OpTypePointer StorageBuffer %b\n%c = OpVariable %a StorageBuffer\nOpStore %c %d'), 'storage write escaped')
        require(not read_only(text+'\nOpAtomicStore %c %s %m %v'),'atomic escaped')
    require(not failed,('unclassified stores',len(failed),failed[:10]))
    print('PASS no buffer stores in',len(shaders),'modules for',len(targets),'pipelines across',len(draws),'draws in',inventory)


if __name__=='__main__':
    main(*map(Path,sys.argv[1:]))
