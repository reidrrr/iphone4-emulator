#!/bin/bash
R=$(cd "$(dirname "$0")/../.." && pwd)
# Attach lldb to QEMU's gdbstub (-gdb tcp::1234) and log at breakpoints.
# Usage: lldb-trace.sh SECONDS 'ADDR|lldb command; another' ...
# Each breakpoint runs its commands and continues. Detaches after SECONDS.
secs=$1; shift
cmds=( -o "settings set plugin.process.gdb-remote.packet-timeout 10" -o "target create --arch armv7 $R/work/boot/kernelcache.bin" -o "gdb-remote 1234" )
for spec in "$@"; do
    addr=${spec%%|*}; body=${spec#*|}
    c="breakpoint set -a $addr -G true"
    IFS=';' read -ra parts <<< "$body"
    for p in "${parts[@]}"; do c+=" -C \"$p\""; done
    cmds+=( -o "$c" )
done
cmds+=( -o "continue" )
( sleep "$secs"; kill -TERM $$ 2>/dev/null ) &
exec lldb "${cmds[@]}" 2>&1
