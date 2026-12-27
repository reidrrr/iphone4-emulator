#!/usr/bin/env python3
"""Disassemble the IOP firmware (classic ARM, linked at 0), annotating
PC-relative literals and the strings they point at. Usage: iopdis.py [START LEN]"""
import os
import sys, struct
from capstone import Cs, CS_ARCH_ARM, CS_MODE_ARM
d = open(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))) + '/work/boot/iop_fw.bin', 'rb').read()
md = Cs(CS_ARCH_ARM, CS_MODE_ARM); md.skipdata = True
def rd(a): return struct.unpack_from('<I', d, a)[0] if 0 <= a < len(d) - 3 else None
def cstr(a):
    if not (0 <= a < len(d)): return None
    e = d.find(b'\0', a, a + 120)
    s = d[a:e]
    return s.decode() if e > a + 2 and all(32 <= c < 127 or c in (9, 10) for c in s) else None
a = int(sys.argv[1], 0) if len(sys.argv) > 1 else 0
n = int(sys.argv[2], 0) if len(sys.argv) > 2 else len(d)
for i in md.disasm(d[a:a + n], a):
    x = ''
    ops = i.op_str.replace(' ', '')
    if i.mnemonic.startswith('ldr') and '[pc,#' in ops:
        la = i.address + 8 + int(ops.split('#')[1].rstrip(']!'), 0)
        v = rd(la)
        if v is not None:
            s = cstr(v)
            x = f'lit={v:#x}' + (f' "{s[:70]}"' if s else '')
    elif i.mnemonic == 'add' and ',pc,#' in ops:
        v = i.address + 8 + int(ops.split('#')[1], 0)
        s = cstr(v)
        x = f'= {v:#x}' + (f' "{s[:70]}"' if s else '')
    print(f'{i.address:#07x}  {i.mnemonic:<8} {i.op_str:<30} {x}')
