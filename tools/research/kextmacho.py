#!/usr/bin/env python3
"""
Parse a prelinked kext as its own Mach-O.

A kext inside __PRELINK_TEXT is a complete Mach-O image, not a flat blob of
text: `_PrelinkExecutableLoadAddr` points at its mach_header, and its code and
strings live in its own segments and sections. Treating it as
`load_addr + offset` lands in padding, which is how an earlier attempt to find
AppleCLCD's code kept disassembling zeroes.
"""
import os
import sys, struct
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from kva import off, B
from kexts import KEXTS

def parse(va):
    o = off(va)
    magic, cputype, cpusub, filetype, ncmds, sizeofcmds, flags = \
        struct.unpack_from('<7I', B, o)
    if magic != 0xfeedface:
        return None
    out = {'va': va, 'ncmds': ncmds, 'segs': [], 'sects': [], 'symtab': None}
    p = o + 28
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<2I', B, p)
        if cmd == 0x1:                                   # LC_SEGMENT
            name = B[p+8:p+24].rstrip(b'\0').decode()
            vmaddr, vmsize, fileoff, filesize, maxp, initp, nsects, fl = \
                struct.unpack_from('<8I', B, p+24)
            out['segs'].append((name, vmaddr, vmsize, fileoff, filesize))
            q = p + 56
            for _ in range(nsects):
                sname = B[q:q+16].rstrip(b'\0').decode()
                segname = B[q+16:q+32].rstrip(b'\0').decode()
                addr, size, offset = struct.unpack_from('<3I', B, q+32)
                out['sects'].append((segname, sname, addr, size, offset))
                q += 68
        elif cmd == 0x2:                                 # LC_SYMTAB
            symoff, nsyms, stroff, strsize = struct.unpack_from('<4I', B, p+8)
            out['symtab'] = (symoff, nsyms, stroff, strsize)
        p += cmdsize
    return out

def find(name_part):
    for a, sz, n in KEXTS:
        if name_part.lower() in n.lower():
            return a, sz, n
    return None

if __name__ == '__main__':
    hit = find(sys.argv[1])
    if not hit:
        sys.exit('no such kext')
    a, sz, name = hit
    print(f'{name}  load {a:#x} size {sz:#x}')
    m = parse(a)
    if not m:
        print('  no Mach-O header at the load address'); sys.exit(1)
    print(f'  ncmds={m["ncmds"]}')
    for n, va, vs, fo, fs in m['segs']:
        print(f'  SEG {n:<14} va={va:#010x} vmsize={vs:#08x} fileoff={fo:#010x}')
    for sg, sn, addr, size, offset in m['sects']:
        print(f'    {sg},{sn:<16} addr={addr:#010x} size={size:#08x} off={offset:#010x}')
    if m['symtab']:
        symoff, nsyms, stroff, strsize = m['symtab']
        print(f'  symtab: {nsyms} syms at {symoff:#x}, strings {strsize:#x} at {stroff:#x}')
