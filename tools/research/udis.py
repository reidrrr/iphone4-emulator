#!/usr/bin/env python3
"""Disassemble a thin armv7 user Mach-O (file offset = vmaddr - 0x1000),
annotating PIC string refs and stub calls. Usage: udis.py BINARY ADDR LEN"""
import sys, struct
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB
d = open(sys.argv[1], 'rb').read(); base = 0x1000
md = Cs(CS_ARCH_ARM, CS_MODE_THUMB); md.skipdata = True
def rd(a): return struct.unpack('<I', d[a-base:a-base+4])[0]
def cs(a):
    o = a - base
    if not 0 <= o < len(d): return None
    e = d.find(b'\0', o, o+120)
    try: s = d[o:e].decode()
    except Exception: return None
    return s if len(s) > 2 and s.isprintable() else None
a, ln = int(sys.argv[2], 0), int(sys.argv[3], 0)
lit = {}
for i in md.disasm(d[a-base:a-base+ln], a):
    ops = i.op_str.replace(' ', ''); x = ''
    r = ops.split(',')[0]
    if i.mnemonic in ('ldr', 'ldr.w') and ',[pc,#' in ops:
        la = ((i.address+4) & ~3) + int(ops.split('#')[1].rstrip(']'), 16)
        lit[r] = rd(la); x = f'lit={rd(la):#x}'
    elif i.mnemonic == 'movw' and '#' in ops: lit[r] = int(ops.split('#')[1], 16)
    elif i.mnemonic == 'movt' and r in lit: lit[r] |= int(ops.split('#')[1], 16) << 16
    elif i.mnemonic == 'add' and ops.endswith(',pc') and r in lit:
        v = (lit.pop(r) + i.address + 4) & 0xffffffff
        s = cs(v); x = f'= {v:#x}' + (f' "{s[:60]}"' if s else '')
    print(f'{i.address:#x}  {i.mnemonic:<8} {i.op_str:<28} {x}')
