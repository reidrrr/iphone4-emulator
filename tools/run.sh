#!/bin/bash
# Boot the iOS installed on the emulated NAND (work/state/nand.img; see
# tools/install.sh): root on /dev/disk0s1s1, /private/var on disk0s1s2.
# Usage: tools/run.sh [SECONDS [extra qemu args...]]    (default: a day)
R=$(cd "$(dirname "$0")/.." && pwd)
python3 $R/tools/fixup_dt.py $R/work/boot/DeviceTree.n90ap.bin \
    $R/work/boot/DeviceTree.nand.bin --nand \
    --kill=compass,compass1,compass2,i2c2,accelerometer,inv-gyro,gyro,sgx,bluetooth --hide=baseband,amc,gps,jpeg >/dev/null
secs=${1:-86400}; [ $# -gt 0 ] && shift
# Sound plays on the Mac (CoreAudio); AUDIO=none for silence, or e.g.
# AUDIO=wav,path=out.wav to record it.
# The phone's microphone is the Mac's default input (the built-in microphone
# instead of Bluetooth headphones', which would drop them to call quality;
# MIC_DEVICE=default to use them anyway), open only while an app records.
# MIC=0: never open it (the phone hears silence).
# The phone's cameras are the Mac's, open only while an app uses them. CAMERA=0:
# a phone without cameras. CAMERA_TEST=1: a test card instead of the Mac's.
# Sound goes out in small pieces, so it keeps up with the picture
# (FINDINGS-23: 59 ms from flash to click on the Mac's speakers, was 172):
# device periods of 5.8 ms, QEMU's buffer refilled every 4 ms, and room
# for eight periods, of which the phone keeps two filled, more after a gap
# (hw/arm/s5l8930x_i2s.c). AUDIO_LOW_LATENCY=0: QEMU's defaults (four
# periods of 11.6 ms, refilled every 10 ms, kept full).
# A window shows the screen: click and drag to touch; keys H (Home),
# P (Sleep/Wake), + and - (volume), M (ring/silent), R (turn the window
# for landscape apps: portrait, clockwise, anticlockwise). HEADLESS=1 for none.
# Quitting the window offers a clean shutdown (tools/shutdown.sh).
# NIC=none boots without networking. NAND=FILE boots another NAND image (the
# test suite boots a copy of work/state/nand.img).
nic=${NIC:-user}
# http://10.0.2.101 on the phone reaches 127.0.0.1:8263 on the Mac (MEDIA_PORT
# to change it): a local web server for test media (tools/rangeserve.py).
# Nothing else on the Mac or the network is reachable this way. MEDIA=0 leaves
# it out.
case $nic in user*) [ "${MEDIA:-1}" != 0 ] &&
    nic="$nic,guestfwd=tcp:10.0.2.101:80-cmd:/usr/bin/nc 127.0.0.1 ${MEDIA_PORT:-8263}" ;;
esac
[ -n "$HEADLESS" ] || export QEMU_DISPLAY=${QEMU_DISPLAY:-cocoa,zoom-to-fit=on,show-cursor=on}
# The window is an iPhone 4 (ui/cocoa-iphone4.h): click Home, Sleep/Wake,
# volume and the ring/silent switch on it; drag it by the bezel; quit with
# Cmd-Q. SKIN=none for a plain window.
export QEMU_SKIN=${SKIN:-iphone4}
export QEMU_SHUTDOWN_CMD=$R/tools/shutdown.sh
# The guest's OpenGL ES runs on the host GPU (ANGLE on Metal), so Core
# Animation composites there, as on the real phone. GL=0 falls back to the
# software compositor. Guest-side GL libraries are served from helpers/.
[ "${GL:-1}" = 0 ] && gl=off || gl=on
# Apps to install (tools/ipa.sh) wait here for the guest's emu-appd.
mkdir -p $R/work/state/inbox
# The Apple logo shows while booting, as on the phone (iBoot draws it; the
# emulator does, from work/boot/applelogo.raw). VERBOSE=1 boots with -v
# instead: the kernel's log on screen. It always goes to the serial log.
[ -n "$VERBOSE" ] && verbose=-v || verbose=
lowlat=
case ${AUDIO:-coreaudio} in
coreaudio*) [ "${AUDIO_LOW_LATENCY:-1}" = 0 ] ||
    lowlat=,out.buffer-count=8,out.buffer-length=5805,timer-period=4000 ;;
esac
# Restarts (a kernel panic, or the reboot that ends Erase All Content and
# Settings) go through the watchdog: QEMU creates $EMU_RESTART_FILE and exits,
# and the phone boots again from here, as from cold. Power-off just exits.
export EMU_RESTART_FILE=$(mktemp -t emu-restart) && rm -f "$EMU_RESTART_FILE"
trap 'rm -f "$EMU_RESTART_FILE"' EXIT
while :; do
    BOOTARGS="rd=disk0s1s1 $verbose serial=3 amfi_get_out_of_my_way=1 cs_enforcement_disable=1 $EXTRA_BOOTARGS" \
    MACHINE=${MACHINE:-iphone4,audiodev=snd0,hostfs=$R/helpers,inbox=$R/work/state/inbox,gl=$gl,bootlogo=$R/work/boot/applelogo.raw} \
    DTB=$R/work/boot/DeviceTree.nand.bin INITRD=none \
        $R/tools/boot.sh $secs -drive if=mtd,format=raw,discard=unmap,file=${NAND:-$R/work/state/nand.img} \
        -nic "$nic" -audiodev ${AUDIO:-coreaudio},id=snd0$lowlat "$@"
    [ -f "$EMU_RESTART_FILE" ] || break
    rm -f "$EMU_RESTART_FILE"
    echo "run.sh: the phone restarted; booting it again" >&2
done
