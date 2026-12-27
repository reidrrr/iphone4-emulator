#!/usr/bin/env python3
"""Map kernelcache virtual addresses to file offsets across all segments,
including __PRELINK_TEXT where the kexts live."""
import os
import struct

KERNEL = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))) + '/work/boot/kernelcache.bin'
B = open(KERNEL, 'rb').read()

def segments():
    ncmds = struct.unpack_from('<I', B, 16)[0]
    p, segs = 28, []
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<2I', B, p)
        if cmd == 0x1:
            name = B[p+8:p+24].rstrip(b'\0').decode()
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from('<4I', B, p+24)
            if vmsize and filesize:
                segs.append((name, vmaddr, vmsize, fileoff, filesize))
        p += cmdsize
    return segs

SEGS = segments()

def off(va):
    for name, vmaddr, vmsize, fileoff, filesize in SEGS:
        if vmaddr <= va < vmaddr + min(vmsize, filesize):
            return fileoff + (va - vmaddr)
    return None

def cstr(va, maxlen=200):
    o = off(va)
    if o is None:
        return None
    e = B.find(b'\0', o, o + maxlen)
    if e < 0:
        return None
    try:
        t = B[o:e].decode('ascii')
    except Exception:
        return None
    return t if len(t) > 1 and t.isprintable() else None

if __name__ == '__main__':
    for n, va, vs, fo, fs in SEGS:
        print(f'  {n:<16} va={va:#010x}-{va+vs:#010x}  file={fo:#x}')
