#!/usr/bin/env python3
"""Copy the Apple_HFSX partition out of an Apple-partitioned disk image (the
kernel and the installer want the bare volume). Usage: apm.py IMAGE OUT"""
import struct
import sys

src, dst = sys.argv[1:]
with open(src, 'rb') as f:
    head = f.read(0x10000)
    bs = struct.unpack('>H', head[2:4])[0]
    for i in range(1, 16):
        e = head[i * bs:i * bs + 512]
        if e[:2] != b'PM':
            sys.exit(f'{src}: no Apple_HFSX partition')
        start, count = struct.unpack('>II', e[8:16])
        if e[48:80].split(b'\0')[0] == b'Apple_HFSX':
            break
    f.seek(start * bs)
    with open(dst, 'wb') as o:
        left = count * bs
        while left:
            chunk = f.read(min(left, 64 << 20))
            if not chunk:
                sys.exit(f'{src}: truncated')
            o.write(chunk)
            left -= len(chunk)
