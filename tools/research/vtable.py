#!/usr/bin/env python3
"""Resolve the CARender backend callback tables to named functions."""
import os
import struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dsc import Cache

CACHE = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))) + "/work/firmware/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_armv7"
NOTES = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))) + "/work/symbols"

c = Cache(CACHE); m = c.m

# build address -> name map from both symbol dumps
symmap = {}
for fn in ('quartzcore_symbols.txt', 'qc_localsyms.txt'):
    for line in open(f'{NOTES}/{fn}'):
        addr, name = line.split(' ', 1)
        a = int(addr, 16)
        if a: symmap.setdefault(a, name.strip())

def name_for(a):
    if a in symmap: return symmap[a]
    # thumb pointers have low bit set
    if a & 1 and (a & ~1) in symmap: return symmap[a & ~1] + '  [thumb]'
    for delta in range(1, 5):
        if a - delta in symmap: return symmap[a-delta] + f'+{delta}'
    return None

def dump_table(label, va, count=24):
    off = c.va2off(va)
    print(f'\n=== {label}  va={va:#x} fileoff={off:#x} ===')
    for i in range(count):
        word = struct.unpack_from('<I', m, off + i*4)[0]
        nm = name_for(word)
        tag = f'  -> {nm}' if nm else ''
        print(f'  [{i:2}] {word:#010x}{tag}')
        if nm is None and word == 0 and i > 2: break

dump_table('kCARenderSoftwareCallbacks', 0x3970a968, 3)
dump_table('kCARenderGLESCallbacks',     0x3970a96c, 3)
