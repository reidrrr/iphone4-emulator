#!/usr/bin/env python3
"""Disassemble kernelcache Thumb code, annotating PC-literals, PIC adds and
stub calls. Usage: dis.py ADDR LEN"""
import os
import sys, struct
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kva
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB
d = open(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))) + '/work/boot/kernelcache.bin', 'rb').read()
md = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
md.skipdata = True
def rd(a): return struct.unpack('<I', d[kva.off(a):kva.off(a) + 4])[0]
def stub(t):
    o = kva.off(t); ins = list(md.disasm(d[o:o + 16], t))
    try:
        if ins[0].mnemonic == 'movw' and ins[2].mnemonic == 'add':
            lo = int(ins[0].op_str.split('#')[1], 16)
            hi = int(ins[1].op_str.split('#')[1], 16)
            return rd(ins[2].address + 4 + (hi << 16 | lo))
    except Exception: pass
a, ln = int(sys.argv[1], 0), int(sys.argv[2], 0)
lit = {}
for i in md.disasm(d[kva.off(a):kva.off(a) + ln], a):
    ops = i.op_str.replace(' ', ''); x = ''
    if i.mnemonic in ('ldr', 'ldr.w') and ',[pc,#' in ops:
        la = ((i.address + 4) & ~3) + int(ops.split('#')[1].rstrip(']'), 16)
        lit[ops.split(',')[0]] = rd(la); x = f'lit={rd(la):#x}'
    elif i.mnemonic == 'add' and ops.endswith(',pc') and ops.split(',')[0] in lit:
        v = (lit.pop(ops.split(',')[0]) + i.address + 4) & 0xffffffff
        s = kva.cstr(v) if 0x80000000 <= v < 0x81000000 else None
        x = f'= {v:#x}' + (f' "{s[:60]}"' if s and s.isprintable() and len(s) > 2 else '')
    elif i.mnemonic in ('bl', 'blx') and ops.startswith('#'):
        t = int(ops[1:], 16); s = stub(t)
        if s: x = f'-> {s:#x}'
    print(f'{i.address:#x}  {i.mnemonic:<8} {i.op_str:<28} {x}')
