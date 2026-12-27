#!/usr/bin/env python3
"""Dump segments + symbol table for one image inside a legacy dyld shared cache."""
import os
import struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dsc import Cache, macho_cmds

LC_SEGMENT, LC_SYMTAB, LC_LOAD_DYLIB, LC_ID_DYLIB = 0x1, 0x2, 0xc, 0xd

def main(cache_path, image_needle, out=os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))) + '/work/symbols/quartzcore_symbols.txt'):
    c = Cache(cache_path)
    hits = c.find(image_needle)
    if not hits:
        print('no image matching', image_needle); return
    va, path = hits[0]
    off = c.va2off(va)
    print(f'image  {path}\n  va={va:#x} fileoff={off:#x}\n')
    m = c.m
    segs, symtab, dylibs = [], None, []
    for cmd, cmdsize, p in macho_cmds(m, off):
        if cmd == LC_SEGMENT:
            name = m[p+8:p+24].rstrip(b'\0').decode()
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from('<4I', m, p+24)
            segs.append((name, vmaddr, vmsize, fileoff, filesize))
        elif cmd == LC_SYMTAB:
            symoff, nsyms, stroff, strsize = struct.unpack_from('<4I', m, p+8)
            symtab = (symoff, nsyms, stroff, strsize)
        elif cmd in (LC_LOAD_DYLIB, 0x20, 0x1f):
            nameoff = struct.unpack_from('<I', m, p+8)[0]
            s = m[p+nameoff:m.find(b'\0', p+nameoff)].decode('utf-8','replace')
            dylibs.append(s)

    print('segments:')
    for n, va_, vs, fo, fs in segs:
        print(f'  {n:<12} va={va_:#010x} vmsize={vs:#09x} fileoff={fo:#010x}')
    print(f'\nlinked against {len(dylibs)} dylibs; graphics-relevant:')
    for d in dylibs:
        if any(k in d for k in ('OpenGL','GL','Graphics','Surface','Mobile','Image','Render')):
            print('  ', d)

    if symtab:
        symoff, nsyms, stroff, strsize = symtab
        print(f'\nsymtab: symoff={symoff:#x} nsyms={nsyms} stroff={stroff:#x} strsize={strsize:#x}')
        names = []
        for i in range(nsyms):
            b = symoff + i*12
            if b + 12 > len(m): break
            n_strx, n_type, n_sect, n_desc, n_value = struct.unpack_from('<IBBhI', m, b)
            if n_strx == 0 or stroff + n_strx >= len(m): continue
            e = m.find(b'\0', stroff + n_strx)
            names.append((m[stroff+n_strx:e].decode('utf-8','replace'), n_value))
        print(f'recovered {len(names)} symbol names')
        with open(out,'w') as fh:
            for n, v in names:
                fh.write(f'{v:#010x} {n}\n')
        print('written to', out)

main(*sys.argv[1:4])
