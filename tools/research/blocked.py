#!/usr/bin/env python3
"""From a `-d cpu -dfilter <thread_block>,<assert_wait>` log, print each kernel
stack's final blocking call: where every thread is parked when the system
goes idle. Usage: blocked.py LOG"""
import os
import sys, re
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kexts
KM = kexts.kext_map()
SYMS = sorted((int(l.split()[0], 16), l.split()[1]) for l in
              open(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))) + '/work/symbols/kernel_syms.txt'))
import bisect
def where(a):
    for base, sz, n in KM:
        if base <= a < base + sz:
            return f'{n}+{a-base:#x}'
    i = bisect.bisect_right(SYMS, (a, '~')) - 1
    return f'{SYMS[i][1]}+{a-SYMS[i][0]:#x}' if i >= 0 else '?'
NAMES = {0x80023b04: 'thread_block', 0x800236a0: 'assert_wait'}
recs, cur = [], {}
for line in open(sys.argv[1], errors='replace'):
    for k, v in re.findall(r'R(\d\d)=([0-9a-f]{8})', line):
        cur[int(k)] = int(v, 16)
    if line.startswith('PSR='):
        recs.append(cur); cur = {}
last, count = {}, {}
for i, r in enumerate(recs):
    st = r[13] >> 14
    last.setdefault(st, []).append((i, r))
print(f'{len(recs)} records, {len(last)} stacks\n')
for st, lst in sorted(last.items(), key=lambda x: x[1][-1][0]):
    tail = lst[-2:]
    desc = '  |  '.join(f'{NAMES.get(r[15], hex(r[15]))} from {where(r[14] & ~1)} r0={r[0]:#x}' for _, r in tail)
    print(f'stack {st<<14:#010x} n={len(lst):5d} last#{lst[-1][0]:6d}: {desc}')
