#!/usr/bin/env python3
"""Summarise a guestprof dump (contrib/plugins/guestprof.c) by image and function.
Usage: gprof.py PROF.TXT SLIDE [N]  -- SLIDE: this boot's shared cache slide."""
import os
import sys, bisect, collections
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dsc import Cache
R = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
c = Cache(R + '/work/firmware/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_armv7')
imgs = sorted(c.images); starts = [a for a, p in imgs]
syms = []
for f in ['qc_localsyms.txt', 'quartzcore_symbols.txt']:
    for l in open(f'{R}/work/symbols/{f}'):
        p = l.split(None, 1)
        try:
            a = int(p[0], 16)
            if a: syms.append((a, p[1].strip()))
        except (ValueError, IndexError):
            pass
ksyms = []
for l in open(f'{R}/work/symbols/kernel_syms.txt'):
    p = l.split()
    try: ksyms.append((int(p[0], 16), p[1]))
    except (ValueError, IndexError): pass
syms.sort(); sa = [a for a, _ in syms]; ksyms.sort(); ka = [a for a, _ in ksyms]
slide = int(sys.argv[2], 0); top = int(sys.argv[3]) if len(sys.argv) > 3 else 25
byimg = collections.Counter(); byfn = collections.Counter(); tot = 0
for l in open(sys.argv[1]):
    pc, ins, n = l.split(); pc = int(pc, 16); n = int(n); tot += n
    if pc >= 0x80000000:
        byimg['kernel'] += n
        i = bisect.bisect_right(ka, pc) - 1
        byfn['kernel ' + (ksyms[i][1] if i >= 0 else '?')] += n
        continue
    va = pc - slide
    i = bisect.bisect_right(starts, va) - 1
    name = imgs[i][1].split('/')[-1] if i >= 0 and 0x30000000 <= va < 0x3d000000 else 'app/other'
    byimg[name] += n
    if name == 'QuartzCore':
        j = bisect.bisect_right(sa, va) - 1; byfn[syms[j][1][:110]] += n
    else:
        byfn[name] += n
print(f'total {tot/1e9:.2f}G instructions')
for k, v in byimg.most_common(10): print(f'{100*v/tot:5.1f}% {k}')
print()
for k, v in byfn.most_common(top): print(f'{100*v/tot:5.1f}% {k}')
