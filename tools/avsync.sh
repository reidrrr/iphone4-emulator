#!/bin/bash
# Measure audio/video sync on the running emulator with the AV Sync app
# (tools/mkavsync.sh; install with tools/ipa.sh install work/state/AVSync.ipa).
#
#   tools/avsync.sh [seconds]       (default 15)
#
# Open AV Sync on the phone first: it flashes white and clicks at the same
# moment once a second. The emulator logs when each flash reaches the Mac's
# window and when each click leaves the phone, the emulator's buffer and
# the Mac's sound output (util/avsync.c); this prints the offsets. The log
# is kept in work/state/avsync.log.
R=$(cd "$(dirname "$0")/.." && pwd)
SECS=${1:-15}
LOG=$R/work/state/avsync.log

if ! pgrep -f iOS6Emulator.app >/dev/null; then
    echo "The emulator isn't running." >&2
    exit 1
fi
mon() { (echo "$1"; sleep 0.5) | nc -w2 127.0.0.1 ${EMU_MON_PORT:-4555} | tr -d '\r'; }
if mon "qom-get /machine avsync-log" | grep -q "not found"; then
    echo "This emulator was started before AV sync logging existed: restart it" >&2
    echo "(tools/shutdown.sh, then start it as usual) and run this again." >&2
    exit 1
fi
rm -f "$LOG"
mon "qom-set /machine avsync-log $LOG" >/dev/null
echo "Measuring for $SECS s: keep AV Sync open on the phone..."
sleep "$SECS"
mon "qom-set /machine avsync-log off" >/dev/null
if [ ! -s "$LOG" ]; then
    echo "Nothing logged: was AV Sync open (a black screen flashing white)?" >&2
    exit 1
fi

python3 - "$LOG" <<'PY'
import statistics, sys

ev = {}
for line in open(sys.argv[1]):
    what, t = line.split()
    ev.setdefault(what, []).append(int(t) / 1e6)       # ms
pics = ev.get("picture", [])
dev = ev.get("device-latency", [0])[-1]

def near(p, what):
    """the event of this kind nearest the flash, within half a second"""
    c = [t for t in ev.get(what, []) if abs(t - p) < 500]
    return min(c, key=lambda t: abs(t - p)) if c else None

rows = []
for p in pics:
    ph, em, mac = near(p, "phone"), near(p, "emulator"), near(p, "mac")
    if ph is not None and em is not None:
        rows.append((ph - p, em - ph, None if mac is None else mac - em,
                     None if mac is None else mac + dev - p))

print(f"{len(pics)} flashes, {len(ev.get('phone', []))} clicks; {len(rows)} paired")
if not rows:
    print("No flash had its click: is the phone muted (the volume all the way down)?")
    sys.exit(1)
print()
print("  ms after the flash reached the Mac's window (+: sound later)")
print(f"  {'in the phone':>13} {'emu buffer':>11} {'Mac output':>11} {'heard':>8}")
for a, b, c, d in rows:
    f = lambda x: f"{x:+.0f}" if x is not None else "-"
    print(f"  {f(a):>13} {b:>11.0f} {f(c):>11} {f(d):>8}")

def med(i):
    v = [r[i] for r in rows if r[i] is not None]
    return statistics.median(v) if v else None

a, b, c, d = med(0), med(1), med(2), med(3)
print()
print("Median:")
print(f"  {a:+6.0f} ms  in the phone: its sound (RemoteIO, mixer, DMA) against its picture")
print(f"  {b:+6.0f} ms  the emulator's jitter buffer")
if c is not None:
    print(f"  {c:+6.0f} ms  QEMU's and macOS's output buffers")
    print(f"  {dev:+6.0f} ms  the output device's reported latency")
    print(f"  {d:+6.0f} ms  total: sound heard after the picture")
    print()
    print("The picture reaches the screen about one or two frames (17-33 ms) after it")
    print("reaches the window, so what you see and hear is about that much closer.")
    print("Bluetooth headphones' real latency (often 150-250 ms) is more than macOS")
    print("reports; compare with the Mac's speakers.")
    print("For reference, people notice sound 45 ms or more after the picture.")
else:
    print("  (no Mac output times: is the emulator's sound off, AUDIO=none?)")
PY
