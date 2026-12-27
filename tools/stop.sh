#!/bin/bash
# Stop this copy of the emulator (and no other QEMU on the Mac).
R=$(cd "$(dirname "$0")/.." && pwd)
EXE=$R/work/qemu/build/iOS6Emulator.app/Contents/MacOS/qemu-system-arm
running() { ps ax -o pid=,comm= | EXE=$EXE awk '{p = $1; sub(/^ *[0-9]+ /, "")} $0 == ENVIRON["EXE"] {print p}'; }
pids=$(running)
[ -n "$pids" ] && kill $pids
for _ in 1 2 3 4 5 6 7 8 9 10; do
    [ -n "$(running)" ] || exit 0
    sleep 0.5
done
# still there (e.g. stuck tearing down the GPU): force it
pids=$(running)
[ -n "$pids" ] && kill -9 $pids
exit 0
