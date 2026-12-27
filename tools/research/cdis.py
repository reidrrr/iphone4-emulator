#!/usr/bin/env python3
"""Disassemble Thumb code inside the dyld shared cache, annotating PC-relative
literals and PIC string references. Usage: cdis.py ADDR LEN (unslid cache VAs)"""
import os
import sys, struct
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dsc import Cache
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB
c = Cache(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))) + '/work/firmware/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_armv7')
m = c.m
md = Cs(CS_ARCH_ARM, CS_MODE_THUMB); md.skipdata = True
def rd(a):
    o = c.va2off(a)
    return struct.unpack_from('<I', m, o)[0] if o is not None else None
def cs(a):
    o = c.va2off(a)
    if o is None: return None
    e = m.find(b'\0', o, o + 100)
    try: s = m[o:e].decode()
    except Exception: return None
    return s if len(s) > 2 and s.isprintable() else None
a, n = int(sys.argv[1], 0), int(sys.argv[2], 0)
lit = {}
for i in md.disasm(m[c.va2off(a):c.va2off(a) + n], a):
    ops = i.op_str.replace(' ', ''); x = ''
    if i.mnemonic in ('ldr', 'ldr.w') and ',[pc,#' in ops:
        la = ((i.address + 4) & ~3) + int(ops.split('#')[1].rstrip(']'), 16)
        v = rd(la); lit[ops.split(',')[0]] = v; x = f'lit={v:#x}' if v is not None else ''
    elif i.mnemonic in ('movw', 'movw.w') and '#' in ops:
        lit[ops.split(',')[0]] = int(ops.split('#')[1], 16)
    elif i.mnemonic in ('movt', 'movt.w') and '#' in ops and ops.split(',')[0] in lit:
        r = ops.split(',')[0]; lit[r] = (lit[r] & 0xffff) | (int(ops.split('#')[1], 16) << 16)
    elif i.mnemonic == 'add' and ops.endswith(',pc') and ops.split(',')[0] in lit:
        v = (lit.pop(ops.split(',')[0]) + i.address + 4) & 0xffffffff
        s = cs(v); x = f'= {v:#x}' + (f' "{s[:60]}"' if s else '')
    print(f'{i.address:#010x}  {i.mnemonic:<8} {i.op_str:<30} {x}')
