#!/bin/bash
R=$(cd "$(dirname "$0")/../.." && pwd)
# Snapshot the running guest's RAM-disk root filesystem and mount it at /tmp/live.
# Usage: tools/research/dumpfs.sh OUT.hfs [SIZE]
OUT=$1; SIZE=${2:-$(stat -f %z $R/work/boot/rootfs_ram.hfs)}
hdiutil detach /tmp/live >/dev/null 2>&1
rm -f "$OUT"
(echo "pmemsave 0x42000000 $SIZE \"$OUT\""; sleep 1) | nc -w3 127.0.0.1 4555 >/dev/null
while [ "$(stat -f %z "$OUT" 2>/dev/null)" != "$SIZE" ]; do sleep 1; done
sleep 1
hdiutil attach -imagekey diskimage-class=CRawDiskImage -owners off -nobrowse -mountpoint /tmp/live "$OUT" 2>&1 | tail -1
