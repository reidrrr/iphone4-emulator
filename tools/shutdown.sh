#!/bin/bash
# Power the phone off the way a user would (hold Sleep/Wake, slide to power
# off), so iOS unmounts its volumes and the FTL writes its context. QEMU exits
# when the PMU cuts power. Killing QEMU instead is a power cut: recent writes
# can be lost and the next boot runs YAFTL's slow full-NAND restore.
T=$(dirname "$0")
PY=$T/../work/venv/bin/python
running() { ps ax -o comm= | grep -q iOS6Emulator.app; }
state() { $T/touch.sh shot /tmp/emu-shutdown.png && $PY $T/screen.py /tmp/emu-shutdown.png; }
running || exit 0
wake() {    # Home, then a short Sleep/Wake press, until the display is on
    for key in home power home power; do
        [ "$(state)" = off ] || return 0
        $T/touch.sh $key; sleep 2
    done
}
for attempt in 1 2 3 4; do
    wake
    $T/touch.sh power 4000
    sleep 4.5       # the slider shows while the button is still held, and
                    # iOS ignores the slide until it is released
    # wait for the slider: a busy system can take a while to show it
    for _ in $(seq 1 15); do
        [ "$(state)" = poweroff ] && break
        sleep 1
    done
    # slow drag: under load (e.g. FTL recovery) a fast one arrives as a jump
    $T/touch.sh swipe 105 137 590 137 1200
    for _ in $(seq 1 40); do running || { echo "powered off"; exit 0; }; sleep 2; done
    running || { echo "powered off"; exit 0; }
done
echo "no clean power-off; stopping QEMU" >&2
$T/stop.sh; exit 1
