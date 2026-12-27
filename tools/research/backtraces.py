#!/usr/bin/env python3
"""Backtrace every parked kernel thread.

Boot with `-d cpu,nochain -dfilter 0x80023b04+2,0x800236a0+2 -D LOG` (entries of
thread_block and assert_wait) and the monitor on tcp:4555. Once the guest is
idle, run `backtraces.py LOG`: for each kernel stack, take the registers at its
last blocking call and follow the r7 frame chain ([r7] = caller r7,
[r7+4] = return address) through the monitor's `x` command."""
import os
import sys, re, socket, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from blocked import where, NAMES

def mon():
    s = socket.create_connection(('127.0.0.1', 4555)); s.settimeout(2)
    time.sleep(0.3); s.recv(65536)
    return s
def cmd(s, c):
    s.sendall((c + '\n').encode()); buf = b''
    while True:
        try:
            d = s.recv(65536)
        except socket.timeout:
            break
        buf += d
        if buf.rstrip().endswith(b'(qemu)'):
            break
    return re.sub(r'\x1b\[[0-9;]*[A-Za-z]', '', buf.decode(errors='replace'))
def read2(s, a):
    out = cmd(s, f'x /2wx {a:#x}')
    m = re.search(r'([0-9a-f]{8}):\s+0x([0-9a-f]{8})\s+0x([0-9a-f]{8})', out)
    return (int(m.group(2), 16), int(m.group(3), 16)) if m else (None, None)

recs, cur = [], {}
for line in open(sys.argv[1], errors='replace'):
    for k, v in re.findall(r'R(\d\d)=([0-9a-f]{8})', line):
        cur[int(k)] = int(v, 16)
    if line.startswith('PSR='):
        recs.append(cur); cur = {}
last = {}
for r in recs:
    last[r[13] >> 14] = r
s = mon()
for st, r in last.items():
    print(f'--- stack {st<<14:#x}: {NAMES.get(r[15], hex(r[15]))} <- {where(r[14] & ~1)}')
    fp = r[7]
    for _ in range(14):
        if not (0x80000000 <= fp < 0xf0000000):
            break
        nfp, lr = read2(s, fp)
        if lr is None or lr < 0x80000000:
            break
        print(f'      {lr:#010x}  {where(lr & ~1)}')
        fp = nfp
