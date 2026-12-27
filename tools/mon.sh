#!/bin/bash
# Send QEMU monitor commands (one per argument, 0.3 s apart) to tcp:4555.
for c in "$@"; do echo "$c"; sleep 0.3; done | nc -w2 127.0.0.1 4555 >/dev/null
