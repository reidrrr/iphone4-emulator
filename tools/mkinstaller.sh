#!/bin/bash
# Build work/boot/installer.hfs, the RAM-disk system that installs iOS on the
# emulated NAND (tools/install.sh). It is the 10B329 root filesystem, cut down
# to fit in RAM, with a few small changes:
#   - removed: Asian fonts, languages other than English, input methods, voice
#     and handwriting data, preinstalled assets, baseband firmware
#   - fstab: root is the RAM disk (/dev/md0), read-write
#   - backboardd: CA_ENABLE_OGL=0 (no GPU while installing)
#   - the system log goes to the console (asl.conf, syslog.conf, syslogd)
#   - keybagd is the shim that starts the installer (helpers/); Apple's stays
#     next to it as keybagd.real
#   - ioflashstoragetool, Apple's NAND formatter, from the restore RAM disk
#   - only keybagd and syslogd are started. The FTL needs a few MB of physically
#     contiguous memory once it has formatted the NAND, and with all of iOS
#     running there often is none left ("FTL_Open failed", or a panic)
set -e
R=$(cd "$(dirname "$0")/.." && pwd)
# hdiutil, without its notices that newer macOS versions prefer diskutil
hdi() { hdiutil "$@" 2> >(grep -v 'is deprecated' >&2) >/dev/null; }
SRC=$R/work/firmware/rootfs.img
APM=$R/work/boot/installer-apm.img
OUT=$R/work/boot/installer.hfs
SIZE_MB=760
M=$(mktemp -d /tmp/emu-inst.XXXXXX); D=$(mktemp -d /tmp/emu-rd.XXXXXX)
cleanup() {
    local d
    for d in $DEV $RD; do
        hdiutil detach "$d" >/dev/null 2>&1 || hdiutil detach -force "$d" >/dev/null 2>&1 || true
    done
    rmdir "$M" "$D" 2>/dev/null || true
    rm -f "$APM"
}
DEV= RD=
trap cleanup EXIT

rm -f "$APM"
cp "$SRC" "$APM"
DEV=$(hdiutil attach -owners off -nobrowse -mountpoint "$M" "$APM" 2>/dev/null |
    awk '/Apple_HFSX/ {print $1}')
# it is resized below: be certain that it is the image, never a real disk
[ -n "$DEV" ] && diskutil info "$DEV" | grep -q 'Protocol: *Disk Image' ||
    { echo "mkinstaller: could not attach $APM" >&2; exit 1; }
RD=$(hdiutil attach -readonly -imagekey diskimage-class=CRawDiskImage -nobrowse \
    -mountpoint "$D" "$R/work/boot/ramdisk.dmg" 2>/dev/null | awk 'NR == 1 {print $1}')
[ -n "$RD" ] || { echo "mkinstaller: could not attach ramdisk.dmg" >&2; exit 1; }

L=$M/System/Library
rm -rf "$L"/Fonts/Cache/{AppleGothic,AppleSDGothicNeo,Hiragino,STHeiti}* \
    "$L"/LinguisticData \
    "$L"/PrivateFrameworks/CoreHandwriting.framework/CDModel-bin \
    "$L"/PrivateFrameworks/SportsWorkout.framework/voices \
    "$L"/PrivateFrameworks/VoiceServices.framework/{RecognitionResources,TTSResources} \
    "$M"/private/var/mobile/Library/PreinstalledAssets/*.cpio \
    "$M"/usr/share/{mecabra,tokenizer} "$M"/usr/standalone
find "$L/TextInput" -maxdepth 1 -name 'TextInput_*.bundle' \
    ! -name TextInput_en.bundle ! -name TextInput_emoji.bundle -exec rm -rf {} +
find "$M" -path "$M/.Trashes" -prune -o -name '*.lproj' ! -name en.lproj ! -name English.lproj \
    ! -name en_GB.lproj ! -name en_CA.lproj ! -name en_AU.lproj -prune -exec rm -rf {} +

echo "/dev/md0 / hfs rw 0 1" > "$M/private/etc/fstab"
printf '\n# emulator: mirror to the serial console\n? [<= Level notice] file /dev/console\n' \
    >> "$M/private/etc/asl.conf"
printf '*.*\t/dev/console\n' > "$M/private/etc/syslog.conf"
plutil -insert EnvironmentVariables -json '{"CA_ENABLE_OGL": "0"}' \
    "$L/LaunchDaemons/com.apple.backboardd.plist"
plutil -insert ProgramArguments -string -bsd_out -append "$L/LaunchDaemons/com.apple.syslogd.plist"
plutil -insert ProgramArguments -string 1 -append "$L/LaunchDaemons/com.apple.syslogd.plist"
mv "$M/usr/libexec/keybagd" "$M/usr/libexec/keybagd.real"
mkdir "$L/LaunchDaemons.unused"
for f in "$L"/LaunchDaemons/*; do
    case $f in
    */com.apple.mobile.keybagd.plist|*/com.apple.syslogd.plist) ;;
    *) mv "$f" "$L/LaunchDaemons.unused/" ;;
    esac
done
mkdir -p "$M/usr/local/bin"
cp "$D/usr/local/bin/ioflashstoragetool" "$M/usr/local/bin/"

diskutil resizeVolume "$DEV" ${SIZE_MB}m >/dev/null
hdi detach "$DEV"       # by device: resizing mounts it somewhere else
DEV=
python3 "$R/tools/apm.py" "$APM" "$OUT.part"
# the emulator maps this file into the phone's memory in 16 KB pages
truncate -s %16384 "$OUT.part"
mv "$OUT.part" "$OUT"
echo "  installer.hfs: $(stat -f %z "$OUT") bytes"
