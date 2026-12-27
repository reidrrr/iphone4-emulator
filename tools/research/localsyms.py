#!/usr/bin/env python3
"""Parse the legacy dyld cache local-symbols blob for one dylib."""
import os
import struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dsc import Cache

def main(cache_path, needle, outpath):
    c = Cache(cache_path); m = c.m
    hits = c.find(needle)
    va, path = hits[0]
    dylib_off = c.va2off(va)
    base = c.locsym_off
    nlist_off, nlist_cnt, str_off, str_size, ent_off, ent_cnt = struct.unpack_from('<6I', m, base)
    print(f'local-symbols: nlist={nlist_cnt} strings={str_size:#x} entries={ent_cnt}')
    found = None
    for i in range(ent_cnt):
        d_off, start, cnt = struct.unpack_from('<3I', m, base + ent_off + i*12)
        if d_off == dylib_off:
            found = (start, cnt); break
    if not found:
        print('no local-symbol entry for', path); return
    start, cnt = found
    print(f'{path}: {cnt} local symbols (start index {start})')
    out = []
    for i in range(start, start + cnt):
        b = base + nlist_off + i*12
        n_strx, n_type, n_sect, n_desc, n_value = struct.unpack_from('<IBBhI', m, b)
        s = base + str_off + n_strx
        e = m.find(b'\0', s)
        out.append((m[s:e].decode('utf-8','replace'), n_value))
    with open(outpath,'w') as fh:
        for n,v in out: fh.write(f'{v:#010x} {n}\n')
    print('wrote', outpath, len(out), 'symbols')

main(sys.argv[1], sys.argv[2], sys.argv[3])
