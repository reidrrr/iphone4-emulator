#!/usr/bin/env python3
"""Decode an iOS 6 (xnu-2107, 32-bit) stack_snapshot() buffer.

Layout, established against a ReportCrash stackshot of the same boot:
  mem stats   magic 0xbfcabcde, 0x2d bytes
  task        magic 0xdecafbad, 0x42 bytes: +4 pid, +8 nloadinfos,
              +0x20 task_size (pages), +0x31 p_comm[17];
              then nloadinfos x {u32 load address, uuid[16]}
  thread      magic 0xfeedface, 0x41 bytes: +4 nkern, +8 nuser frames,
              +0xc wait_event, +0x14 continuation, +0x1c thread id,
              +0x34 state, +0x38 sched_pri; then frames (u32 pc, u32 fp).
Usage: stackshot.py FILE [process-name-filter]"""
import os
import sys, struct, bisect
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dsc import Cache, macho_cmds
import kexts

CACHE = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))) + '/work/firmware/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_armv7'
c = Cache(CACHE)
imgs = sorted((va, p) for va, p in c.images)
KM = kexts.kext_map()

_syms = {}
def image_syms(va):
    """Sorted (addr, name) exports of the cache image loaded at va."""
    if va not in _syms:
        m, off, out = c.m, c.va2off(va), []
        for cmd, _, p in macho_cmds(m, off):
            if cmd == 0x2:
                symoff, nsyms, stroff, _ = struct.unpack_from('<4I', m, p + 8)
                for k in range(nsyms):
                    strx, typ, sect, desc, val = struct.unpack_from('<IBBhI', m, symoff + 12 * k)
                    if strx and val and (typ & 0x0e) == 0x0e:
                        e = m.find(b'\0', stroff + strx)
                        out.append((val & ~1, m[stroff + strx:e].decode(errors='replace')))
        _syms[va] = sorted(out)
    return _syms[va]

SLIDE = 0
def usym(a):
    a0 = a - SLIDE
    i = bisect.bisect_right(imgs, (a0, '\xff')) - 1
    if i < 0 or a0 - imgs[i][0] >= 0x2000000:
        return f'{a:#x}'
    s = image_syms(imgs[i][0])
    j = bisect.bisect_right(s, (a0, '\xff')) - 1
    name = imgs[i][1].split('/')[-1]
    if j >= 0 and a0 - s[j][0] < 0x4000:
        return f'{name}: {s[j][1]}+{a0 - s[j][0]:#x}'
    return f'{name}+{a0 - imgs[i][0]:#x}'
def ksym(a):
    for base, sz, n in KM:
        if base <= a < base + sz:
            return f'{n.split(".")[-1]}+{a-base:#x}'
    return f'{a:#x}'

d = open(sys.argv[1], 'rb').read()
if b'STACKSHOT-BEGIN' in d:
    # A serial log: take the last complete hex-encoded snapshot.
    import re as _re
    blocks = _re.findall(rb'STACKSHOT-BEGIN \d+ (\d+)(.*?)STACKSHOT-END', d, _re.S)
    # other console output interleaves: keep only whole hex lines, and take
    # the newest block whose length checks out
    for want, body in reversed(blocks):
        hexs = b''.join(l.strip() for l in body.split(b'\n')
                        if _re.fullmatch(rb'[0-9a-f]+', l.strip() or b'x'))
        if len(hexs) == 2 * int(want):
            d = bytes.fromhex(hexs.decode())
            break
# The shared cache is slid at boot. Nearly every parked thread's top user
# frame is mach_msg_trap+0x14 (0x392bcea0 unslid), so take the slide from
# the most common first user frame.
from collections import Counter
_firsts = Counter()
_q = d.find(struct.pack('<I', 0xfeedface))
while _q != -1:
    _nk, _nu = struct.unpack_from('<II', d, _q + 4)
    if _nu:
        _firsts[struct.unpack_from('<I', d, _q + 0x41 + 8 * _nk)[0]] += 1
    _q = d.find(struct.pack('<I', 0xfeedface), _q + 1)
if _firsts:
    SLIDE = _firsts.most_common(1)[0][0] - (0x392bcea0 + 0x14)
    print(f'shared cache slide {SLIDE:#x}')
filt = sys.argv[2] if len(sys.argv) > 2 else None
p = d.find(struct.pack('<I', 0xdecafbad))
STATES = {1: 'WAIT', 2: 'SUSP', 4: 'RUN', 8: 'UNINT', 0x80: 'IDLE'}
show = True
while p + 4 <= len(d):
    magic = struct.unpack_from('<I', d, p)[0]
    if magic == 0xdecafbad:
        pid = struct.unpack_from('<i', d, p + 4)[0]
        nload = struct.unpack_from('<I', d, p + 8)[0]
        size = struct.unpack_from('<I', d, p + 0x20)[0]
        comm = d[p + 0x31:p + 0x42].split(b'\0')[0].decode(errors='replace')
        show = not filt or filt in comm
        if show:
            print(f'\n=== pid {pid} {comm}  ({size} pages)')
        p += 0x42 + nload * 20
    elif magic == 0xfeedface:
        nk, nu = struct.unpack_from('<II', d, p + 4)
        wev, cont, tid = struct.unpack_from('<QQQ', d, p + 0xc)
        state, pri = struct.unpack_from('<ii', d, p + 0x34)
        p += 0x41
        frames = [struct.unpack_from('<II', d, p + 8 * k) for k in range(nk + nu)]
        p += 8 * (nk + nu)
        if show:
            st = '|'.join(v for k, v in STATES.items() if state & k)
            print(f'  thread {tid:#x} {st} pri {pri} wait {wev:#x} cont {cont:#x}')
            for k, (pc, fp) in enumerate(frames):
                print('     ', ksym(pc) if k < nk else usym(pc))
    else:
        print(f'?? magic {magic:#x} at {p:#x}'); break
