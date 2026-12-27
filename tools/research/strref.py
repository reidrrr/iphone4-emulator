#!/usr/bin/env python3
"""Find Thumb code in a kext that materialises a given address via
`ldr rX, [pc, #lit]` + `add rX, pc` (the usual PIC string reference).
Usage: strref.py TEXT_START TEXT_LEN TARGET [TARGET...]"""
import os
import sys, struct
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kva
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB
d = open(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))) + '/work/boot/kernelcache.bin', 'rb').read()
start, ln = int(sys.argv[1], 0), int(sys.argv[2], 0)
targets = {int(t, 0) for t in sys.argv[3:]}
md = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
md.skipdata = True
o = kva.off(start)
ins = list(md.disasm(d[o:o + ln], start))
lit = {}
for i in ins:
    ops = i.op_str.replace(' ', '')
    if i.mnemonic in ('ldr', 'ldr.w') and ',[pc,#' in ops:
        r = ops.split(',')[0]
        imm = int(ops.split('#')[1].rstrip(']'), 16)
        la = ((i.address + 4) & ~3) + imm
        lit[r] = struct.unpack('<I', d[kva.off(la):kva.off(la) + 4])[0]
    elif i.mnemonic == 'add' and ops.endswith(',pc'):
        r = ops.split(',')[0]
        if r in lit:
            v = (lit.pop(r) + i.address + 4) & 0xffffffff
            if v in targets:
                print(f'{i.address:#x}  -> {v:#x}')
