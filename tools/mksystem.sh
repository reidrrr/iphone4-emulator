#!/bin/bash
# Build work/boot/system.img, the System partition image the NAND
# installer copies to /dev/rdisk0s1s1: the untrimmed 10B329 root filesystem,
# grown to the System partition size, with the emulator's changes:
#   - backboardd: CA_ENABLE_OGL=0 (QuartzCore's software compositor; no SGX)
#     and DYLD_INSERT_LIBRARIES=/usr/lib/libemuload.dylib, which switches it
#     to the GL path forwarded to the host GPU when QEMU runs with gl=on
#     (helpers/emuload.c; with gl=off it does nothing)
#   - /etc/launchd.conf: DYLD_INSERT_LIBRARIES=/usr/lib/libemuload.dylib for
#     every job (launchctl applies it at boot), so apps' OpenGL ES reaches
#     the host GPU too
#   - syslog to the console (asl.conf, syslog.conf, syslogd -bsd_out 1)
#   - keybagd shim (helpers/keybag_bootstrap.c; the real one is keybagd.real)
#   - lockdownd: should_hactivate forced on. It is lockdownd's own short
#     circuit for devices that can't carrier-activate (no baseband here, and
#     Apple's iOS 6 activation service is gone); Setup then skips "Connect to
#     iTunes". At 0x1be9c the MobileGestalt ShouldHactivate answer is copied
#     (mov r2, r0); it becomes movs r2, #1.
#   - emu-appd (/usr/libexec, launchd job com.emu.appd): installs apps left
#     in QEMU's inbox by tools/ipa.sh (helpers/emu-appd.c)
#   - BTServer disabled (launchd "Disabled"): there is no Bluetooth chip yet,
#     and without one it crashes every few seconds, forever.
# The installer writes fstab (LwVM device nodes), as restored does.
set -e
R=$(cd "$(dirname "$0")/.." && pwd)
# hdiutil, without its notices that newer macOS versions prefer diskutil
hdi() { hdiutil "$@" 2> >(grep -v 'is deprecated' >&2) >/dev/null; }
SRC=$R/work/firmware/rootfs.img        # decrypted 048-2748-005.dmg
MODS=$R/work/boot/installer.hfs          # carries the modified files (mkinstaller.sh)
OUT=$R/work/boot/system.img
APM=$R/work/boot/system-apm.img             # hdiutil's partitioned working copy
SIZE_MB=1372                                 # 1212 MB + 160 MB padding (n90, 16 GB)

make -s -C $R/helpers keybag_bootstrap libemuload.dylib emu-appd 2>&1 | grep -v incompatible-sysroot || true
cp $SRC $APM
hdi resize -size ${SIZE_MB}m $APM
M=/tmp/emu-system; P=/tmp/emu-mods
hdi attach -owners off -nobrowse -mountpoint $M $APM
hdi attach -readonly -imagekey diskimage-class=CRawDiskImage -nobrowse -mountpoint $P $MODS
for f in private/etc/asl.conf private/etc/syslog.conf \
         System/Library/LaunchDaemons/com.apple.syslogd.plist; do
    cp $P/$f $M/$f
done
cp $P/System/Library/LaunchDaemons.unused/com.apple.backboardd.plist $M/System/Library/LaunchDaemons/
[ -f $M/usr/libexec/keybagd.real ] || mv $M/usr/libexec/keybagd $M/usr/libexec/keybagd.real
cp $R/helpers/keybag_bootstrap $M/usr/libexec/keybagd
cp $R/helpers/libemuload.dylib $M/usr/lib/libemuload.dylib
plutil -replace EnvironmentVariables.DYLD_INSERT_LIBRARIES -string /usr/lib/libemuload.dylib \
    $M/System/Library/LaunchDaemons/com.apple.backboardd.plist
plutil -replace Disabled -bool true $M/System/Library/LaunchDaemons/com.apple.BTServer.plist
echo "setenv DYLD_INSERT_LIBRARIES /usr/lib/libemuload.dylib" > $M/private/etc/launchd.conf
cp $R/helpers/emu-appd $M/usr/libexec/emu-appd
cat > $M/System/Library/LaunchDaemons/com.emu.appd.plist <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>Label</key>
	<string>com.emu.appd</string>
	<key>ProgramArguments</key>
	<array>
		<string>/usr/libexec/emu-appd</string>
	</array>
	<key>RunAtLoad</key>
	<true/>
	<key>KeepAlive</key>
	<true/>
	<key>UserName</key>
	<string>root</string>
</dict>
</plist>
PLIST
python3 - $M/usr/libexec/lockdownd <<'PY'
import sys
off, old, new = 0x1ae9c, bytes.fromhex('0246'), bytes.fromhex('0122')
f = open(sys.argv[1], 'r+b')
f.seek(off); cur = f.read(2)
if cur == old:
    f.seek(off); f.write(new)
elif cur != new:
    sys.exit('lockdownd: unexpected bytes %s at %#x' % (cur.hex(), off))
PY
hdi detach $P
hdi detach $M
# the installer wants the bare volume
python3 "$R/tools/apm.py" "$APM" "$OUT"
rm $APM
echo "  system.img: $(stat -f %z $OUT) bytes"
