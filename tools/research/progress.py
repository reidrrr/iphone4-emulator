#!/usr/bin/env python3
"""
Stream a -d exec trace and report newly-seen PCs per time window.

Storing a long trace is impractical (tens of millions of blocks), so this reads
QEMU's output as it is produced and only keeps the set of PCs seen. Flat means
stalled; a non-zero tail means slow but advancing.
"""
import os
import subprocess, sys, re, time

QEMU = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))) + "/work/qemu/build/qemu-system-arm-unsigned"
R = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))) + "/research/boot"
DURATION = float(sys.argv[1]) if len(sys.argv) > 1 else 600
WINDOW = float(sys.argv[2]) if len(sys.argv) > 2 else 30

pat = re.compile(r'/00000000([0-9a-f]{8})/')
cmd = [QEMU, "-M", "iphone4", "-kernel", f"{R}/kernelcache.bin",
       "-dtb", f"{R}/DeviceTree.fixed.bin", "-initrd", f"{R}/ramdisk.dmg",
       "-append", "rd=md0 -v serial=3", "-nographic", "-no-reboot",
       "-accel", "tcg,tb-size=512", "-d", "exec"]
p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                     stdin=subprocess.DEVNULL, text=True, errors='replace',
                     bufsize=1 << 20)
seen = set()
start = time.time()
mark = start
fresh = 0
console = []
print(f"{'elapsed':>8} {'new PCs':>9} {'cumulative':>11}  console", flush=True)
try:
    for line in p.stdout:
        m = pat.search(line)
        if m:
            a = m.group(1)
            if a not in seen:
                seen.add(a); fresh += 1
        elif line.strip() and not line.startswith(('Trace', 'Linking', 'cpu_io')):
            console.append(line.strip()[:60])
        now = time.time()
        if now - mark >= WINDOW:
            tail = console[-1] if console else ''
            print(f"{now-start:8.0f} {fresh:9} {len(seen):11}  {tail}", flush=True)
            fresh = 0; mark = now; console = []
        if now - start > DURATION:
            break
finally:
    p.kill()
print(f"\nfinal: {len(seen)} distinct PCs after {time.time()-start:.0f}s")
