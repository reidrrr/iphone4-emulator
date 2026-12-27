#!/usr/bin/env python3
"""Find Thumb code in a dyld shared cache image that materialises an address:
movw/movt (or a pc-relative literal) followed by `add rX, pc`, the usual
PIC reference, or a plain movw/movt pair.

Usage: dscxref.py IMAGE TARGET [TARGET...]   (unslid cache addresses)
IMAGE is a path fragment, e.g. MediaToolbox.framework/MediaToolbox."""
import os, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dsc import Cache, macho_cmds, LC_SEGMENT
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB

R = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
CACHE = R + '/work/firmware/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_armv7'
c = Cache(CACHE)
m = c.m
img = [(a, p) for a, p in c.images if sys.argv[1] in p]
assert len(img) == 1, img
base = img[0][0]
targets = {int(t, 0) for t in sys.argv[2:]}

text = None
for cmd, size, p in macho_cmds(m, c.va2off(base)):
    if cmd == LC_SEGMENT and m[p + 8:p + 24].rstrip(b'\0') == b'__TEXT':
        vmaddr, vmsize = struct.unpack_from('<2I', m, p + 24)
        text = (vmaddr, vmsize)
start, size = text
md = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
md.skipdata = True
off = c.va2off(start)
regs = {}
for i in md.disasm(m[off:off + size], start):
    ops = [o.strip() for o in i.op_str.split(',')]
    mn = i.mnemonic
    try:
        if mn in ('movw', 'mov.w') and len(ops) == 2 and ops[1].startswith('#'):
            regs[ops[0]] = int(ops[1][1:], 0) & 0xffff
        elif mn == 'movt' and ops[0] in regs:
            regs[ops[0]] = (regs[ops[0]] & 0xffff) | ((int(ops[1][1:], 0) & 0xffff) << 16)
            if regs[ops[0]] in targets:
                print(f'{i.address:#x}: absolute {regs[ops[0]]:#x}')
        elif mn in ('ldr', 'ldr.w') and len(ops) == 3 and ops[1] == '[pc' :
            imm = int(ops[2].rstrip(']').lstrip('#'), 0)
            la = ((i.address + 4) & ~3) + imm
            lo = c.va2off(la)
            if lo is not None:
                regs[ops[0]] = struct.unpack_from('<I', m, lo)[0]
        elif mn == 'add' and len(ops) == 2 and ops[1] == 'pc' and ops[0] in regs:
            v = (regs[ops[0]] + i.address + 4) & 0xffffffff
            if v in targets:
                print(f'{i.address:#x}: pc-relative {v:#x}')
            regs.pop(ops[0], None)
    except ValueError:
        pass
