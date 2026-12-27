#!/usr/bin/env python3
import os
import struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dsc import Cache
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_ARM

CACHE = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))) + "/work/firmware/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_armv7"
NOTES = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))) + "/work/symbols"
c = Cache(CACHE); m = c.m

symmap = {}
for fn in ('quartzcore_symbols.txt','qc_localsyms.txt'):
    for line in open(f'{NOTES}/{fn}'):
        a, n = line.split(' ',1)
        a = int(a,16)
        if a: symmap.setdefault(a, n.strip())

def nm(a):
    return symmap.get(a) or symmap.get(a & ~1)

def disas(va, length, thumb=True):
    off = c.va2off(va & ~1)
    code = m[off:off+length]
    md = Cs(CS_ARCH_ARM, CS_MODE_THUMB if thumb else CS_MODE_ARM)
    md.detail = False
    label = nm(va) or ''
    print(f'\n===== {va:#x}  {label} =====')
    for i in md.disasm(code, va & ~1):
        target = ''
        if i.mnemonic.startswith(('bl','b.','b\t','blx')) or i.mnemonic in ('b','bl','blx'):
            op = i.op_str.strip()
            if op.startswith('#'):
                try:
                    t = int(op[1:], 0)
                    r = nm(t) or nm(t|1)
                    if r: target = f'   ; {r}'
                except ValueError: pass
        print(f'  {i.address:#010x}  {i.mnemonic:<8} {i.op_str}{target}')

for va, ln in [(0x32d75acc, 0x64), (0x32d75a9c, 0x30), (0x32d75b30, 0x50)]:
    disas(va, ln)
