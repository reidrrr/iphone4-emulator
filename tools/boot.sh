#!/bin/bash
# Boot the XNU kernel directly. Usage: tools/boot.sh SECONDS [extra qemu args...]
# Output (serial + stderr) goes to stdout. Monitor on tcp:127.0.0.1:4555.
R=$(cd "$(dirname "$0")/.." && pwd)
secs=$1; shift
$R/tools/stop.sh
# QEMU runs as the "iOS 6 Emulator" app (work/qemu/build/iOS6Emulator.app, a
# copy of the build, remade when it changes) and responsible for itself
# (tools/emuapp/disclaim.c), so macOS asks for the camera and microphone in
# that name.
B=$R/work/qemu/build
APP=$B/iOS6Emulator.app
EXE=$APP/Contents/MacOS/qemu-system-arm
if [ ! -x $B/disclaim ] || [ $R/tools/emuapp/disclaim.c -nt $B/disclaim ]; then
    clang -O2 -o $B/disclaim $R/tools/emuapp/disclaim.c || exit 1
fi
if [ ! -x $EXE ] || [ $B/qemu-system-arm-unsigned -nt $EXE ] ||
   [ $R/tools/emuapp/Info.plist -nt $EXE ]; then
    mkdir -p $APP/Contents/MacOS
    cp $R/tools/emuapp/Info.plist $APP/Contents/Info.plist
    rm -f $EXE
    cp -c $B/qemu-system-arm-unsigned $EXE
    codesign -s - -f $APP >/dev/null 2>&1 || exit 1
fi
# ANGLE is found next to the build otherwise (emugl.c)
export EMUGL_ANGLE=${EMUGL_ANGLE:-$R/work/angle}
# INITRD=none boots without a RAM disk (root on NAND, tools/run.sh)
$B/disclaim $EXE -M ${MACHINE:-iphone4} \
  -kernel $R/work/boot/kernelcache.bin \
  -dtb ${DTB:-$R/work/boot/DeviceTree.fixed.bin} \
  $([ "$INITRD" = none ] || echo -initrd ${INITRD:-$R/work/boot/ramdisk.dmg}) \
  -append "${BOOTARGS:-rd=md0 -v serial=3}" \
  -display ${QEMU_DISPLAY:-none} -serial stdio -monitor tcp:127.0.0.1:4555,server,nowait \
  -no-reboot -accel tcg,tb-size=512 "$@" </dev/null &
pid=$!
# keep the host awake while the guest runs (idle sleep freezes QEMU)
caffeinate -i -s -w $pid &
( sleep "$secs"; kill $pid 2>/dev/null ) >/dev/null 2>&1 &
wait $pid 2>/dev/null
