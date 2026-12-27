#!/usr/bin/env python3
"""
Given a PC trace from `-d exec`, find where the kernel entered _panic and
recover the format string it was called with.

XNU has no console here yet, so the panic message has to come out of the image:
find the call site, then replay the movw/movt/add-pc sequence that materialises
the string pointer.
"""
import os
import struct, bisect, sys, re
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB

KERNEL = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))) + '/work/boot/kernelcache.bin'
VBASE = 0x80001000

b = open(KERNEL, 'rb').read()

def symbols():
    ncmds = struct.unpack_from('<I', b, 16)[0]
    p, out = 28, []
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<2I', b, p)
        if cmd == 0x2:
            symoff, nsyms, stroff, _ = struct.unpack_from('<4I', b, p + 8)
            for i in range(nsyms):
                o = symoff + i * 12
                n_strx, _, _, _, n_value = struct.unpack_from('<IBBhI', b, o)
                if n_value and n_strx:
                    e = b.find(b'\0', stroff + n_strx)
                    out.append((n_value & ~1,
                                b[stroff+n_strx:e].decode('latin-1', 'replace')))
            break
        p += cmdsize
    out.sort()
    return out

SYMS = symbols()
ADDRS = [a for a, _ in SYMS]

def sym(a):
    i = bisect.bisect_right(ADDRS, a) - 1
    return f'{SYMS[i][1]}+{a-ADDRS[i]:#x}' if i >= 0 else '?'

def cstr(va):
    o = va - VBASE
    if o < 0 or o >= len(b):
        return None
    e = b.find(b'\0', o)
    try:
        t = b[o:e].decode('ascii')
    except Exception:
        return None
    return t if len(t) > 3 and t.isprintable() else None

def string_arg(call_site):
    """Replay the 0x40 bytes before a bl to recover r0 as a pc-relative string."""
    md = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
    start = call_site - 0x40
    regs = {}
    best = None
    for i in md.disasm(b[start-VBASE:call_site-VBASE+4], start):
        m = re.match(r'(r\d+), #(0x[0-9a-f]+|\d+)$', i.op_str)
        if i.mnemonic == 'movw' and m:
            regs[m.group(1)] = int(m.group(2), 0)
        elif i.mnemonic == 'movt' and m:
            r = m.group(1)
            regs[r] = (regs.get(r, 0) & 0xffff) | (int(m.group(2), 0) << 16)
        elif i.mnemonic == 'add' and i.op_str.endswith(', pc'):
            r = i.op_str.split(',')[0].strip()
            if r in regs:
                va = (regs[r] + i.address + 4) & 0xffffffff
                s = cstr(va)
                if s and r == 'r0':
                    best = (va, s)
    return best

def main(trace):
    panic = [a for a, n in SYMS if n == '_panic'][0]
    pcs = [int(x, 16) for x in open(trace).read().split()]
    for i, pc in enumerate(pcs):
        if pc == panic:
            call_site = pcs[i-1]
            print(f'_panic entered from {call_site:#010x}  {sym(call_site)}')
            got = string_arg(call_site)
            if got:
                print(f'  message @{got[0]:#010x}: {got[1]!r}')
            else:
                print('  (could not recover the format string)')
            print('\n  call path:')
            for q in pcs[max(0, i-10):i]:
                print(f'    {q:#010x}  {sym(q)}')
            return
    print('no entry to _panic in trace; last PCs:')
    for q in pcs[-10:]:
        print(f'    {q:#010x}  {sym(q)}')

main(sys.argv[1])
