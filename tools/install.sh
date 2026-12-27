#!/bin/bash
# Installer mode: boot the RAM-disk OS with emu-install=1 so helpers/installer.c
# partitions the NAND (work/state/nand.img) and lays iOS down on it.
# Usage: tools/install.sh SECONDS [extra qemu args...]
#   MODE=system tools/install.sh ...   replaces only the System partition
#                                      (rebuild it first: tools/mksystem.sh)
set -e
R=$(cd "$(dirname "$0")/.." && pwd)
# hdiutil, without its notices that newer macOS versions prefer diskutil
hdi() { hdiutil "$@" 2> >(grep -v 'is deprecated' >&2) >/dev/null; }
IMG=$R/work/boot/installer.hfs
NAND=${NAND:-$R/work/state/nand.img}  # NAND=path: install into another image (a copy)
NAND_BYTES=18485346304          # 4 CE x 4148 blocks x 128 pages x (8192 + 512)
make -s -C $R/helpers 2>&1 | grep -v incompatible-sysroot || true
[ -f $IMG ] || $R/tools/mkinstaller.sh
hdi attach -imagekey diskimage-class=CRawDiskImage -owners off -nobrowse \
    -mountpoint /tmp/emu-inst $IMG
mkdir -p /tmp/emu-inst/usr/local/bin
cp $R/helpers/keybag_bootstrap /tmp/emu-inst/usr/libexec/keybagd
cp $R/helpers/emu-install /tmp/emu-inst/usr/local/bin/
hdi detach /tmp/emu-inst
[ -f $NAND ] || truncate -s $NAND_BYTES $NAND
SYSTEM=$R/work/boot/system.img
[ -f $SYSTEM ] || $R/tools/mksystem.sh
python3 $R/tools/fixup_dt.py $R/work/boot/DeviceTree.n90ap.bin \
    $R/work/boot/DeviceTree.install.bin $IMG --installer --nand \
    --kill=compass,compass1,compass2,i2c2,accelerometer,inv-gyro,gyro,sgx >/dev/null
secs=$1; shift
# Stop as soon as the installer reports; the whole log stays on stdout.
MACHINE="iphone4,install-image=$SYSTEM" \
BOOTARGS="rd=md0 -v serial=3 amfi_get_out_of_my_way=1 cs_enforcement_disable=1 emu-install=${MODE:-1} nand-enable-reformat=1" \
DTB=$R/work/boot/DeviceTree.install.bin INITRD=$IMG \
    $R/tools/boot.sh $secs -drive if=mtd,format=raw,discard=unmap,file=$NAND "$@" |
while IFS= read -r line; do
    printf '%s\n' "$line"
    case "$line" in
    *"emu-install: complete"*|*"emu-install: FAILED"*|*"panic("*)
        sleep 5; $R/tools/stop.sh ;;
    esac
done
