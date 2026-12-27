#!/usr/bin/env python3
"""
Minimal reader for the legacy (v1) dyld shared cache used by armv7 iOS.
Enough to locate an image, map cache VAs to file offsets, and walk its
Mach-O load commands / symbol table in place.
"""
import struct, sys, mmap

class Cache:
    def __init__(self, path):
        self.f = open(path, 'rb')
        self.m = mmap.mmap(self.f.fileno(), 0, access=mmap.ACCESS_READ)
        m = self.m
        self.magic = m[:16].rstrip(b'\0').decode()
        (self.mapping_off, self.mapping_cnt,
         self.images_off, self.images_cnt) = struct.unpack_from('<4I', m, 0x10)
        (self.dyld_base, self.cs_off, self.cs_size,
         self.slide_off, self.slide_size,
         self.locsym_off, self.locsym_size) = struct.unpack_from('<7Q', m, 0x20)

        self.mappings = []
        for i in range(self.mapping_cnt):
            addr, size, foff, maxp, initp = struct.unpack_from('<QQQII', m, self.mapping_off + i*32)
            self.mappings.append((addr, size, foff, maxp, initp))

        self.images = []
        for i in range(self.images_cnt):
            addr, mtime, inode, pathoff, pad = struct.unpack_from('<QQQII', m, self.images_off + i*32)
            end = m.find(b'\0', pathoff)
            self.images.append((addr, m[pathoff:end].decode('utf-8', 'replace')))

    def va2off(self, va):
        for addr, size, foff, _, _ in self.mappings:
            if addr <= va < addr + size:
                return foff + (va - addr)
        return None

    def find(self, needle):
        return [(a, p) for a, p in self.images if needle.lower() in p.lower()]

def macho_cmds(m, off):
    magic, cputype, cpusub, filetype, ncmds, sizeofcmds, flags = struct.unpack_from('<7I', m, off)
    assert magic == 0xfeedface, f'not a 32-bit Mach-O at {off:#x} (magic {magic:#x})'
    cmds, p = [], off + 28
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<2I', m, p)
        cmds.append((cmd, cmdsize, p))
        p += cmdsize
    return cmds

LC_SEGMENT, LC_SYMTAB, LC_DYSYMTAB, LC_ID_DYLIB, LC_LOAD_DYLIB = 0x1, 0x2, 0xb, 0xd, 0xc

if __name__ == '__main__':
    c = Cache(sys.argv[1])
    print(f'magic={c.magic!r} images={c.images_cnt} mappings={c.mapping_cnt}')
    print(f'localSymbols off={c.locsym_off:#x} size={c.locsym_size:#x}')
    for addr, size, foff, maxp, initp in c.mappings:
        print(f'  map va={addr:#010x} size={size:#010x} off={foff:#010x} prot={initp}/{maxp}')
    if len(sys.argv) > 2:
        for a, p in c.find(sys.argv[2]):
            print(f'  {a:#010x}  {p}')
