#!/bin/bash
# Set up the emulator on a Mac with Apple silicon, from nothing to an
# installed iPhone. See README.md for what you need first.
#
#   ./setup.sh IPSW              everything (safe to run again: finished
#                                steps are skipped)
#   ./setup.sh STEP              one step: check, qemu, angle, helpers,
#                                firmware IPSW, images, install
#
# IPSW is your copy of iPhone3,1_6.1.3_10B329_Restore.ipsw. The firmware's
# keys go in work/keys.txt (start from keys.example.txt). Everything this
# makes or downloads stays in work/.
set -e
R=$(cd "$(dirname "$0")" && pwd)
W=$R/work
QEMU_URL=https://download.qemu.org/qemu-11.0.0.tar.xz
QEMU_SHA256=c04ca36012653f32d11c674d370cf52a710e7d3f18c2d8b63e4932052a4854d6
# ANGLE comes from an Electron release; only its two libraries are kept. Newer
# is not better: by Electron 43, ANGLE's OpenGL ES 1.1 contexts refuse the calls
# without the OES suffix (glGenRenderbuffers...), and ES 1.1 games stay blank.
ELECTRON=v31.7.7
ELECTRON_URL=https://github.com/electron/electron/releases/download/$ELECTRON/electron-$ELECTRON-darwin-arm64.zip
ELECTRON_SHA256=e81b75a185376effcc7dd15aef8877ab48474633e5ac7417810a3b28e694bbfa
IPSW_SHA1=${IPSW_SHA1:-f8c53328656f2708e1d2bcb793f12ae46dd4eb23}

say() { printf '\n== %s\n' "$*"; }
die() { printf 'setup: %s\n' "$*" >&2; exit 1; }

fetch() {   # url, sha256, file
    [ -f "$3" ] && [ "$(shasum -a 256 "$3" | cut -d' ' -f1)" = "$2" ] && return
    mkdir -p "$(dirname "$3")"
    curl -fL --progress-bar -o "$3.part" "$1"
    [ "$(shasum -a 256 "$3.part" | cut -d' ' -f1)" = "$2" ] ||
        die "$1 is not the file this was written for (checksum differs)"
    mv "$3.part" "$3"
}

step_check() {
    say "Checking this Mac"
    [ "$(uname -s)-$(uname -m)" = Darwin-arm64 ] || die "this needs a Mac with Apple silicon"
    case $R in *" "*) die "move this folder to a path without spaces" ;; esac
    xcode-select -p >/dev/null 2>&1 || die "install Apple's command line tools first: xcode-select --install"
    command -v brew >/dev/null || die "install Homebrew first: https://brew.sh"
    local missing="" p
    for p in dmg2img glib libslirp meson ninja pixman pkgconf; do
        brew list --versions $p >/dev/null 2>&1 || missing="$missing $p"
    done
    [ -z "$missing" ] || die "install these first: brew install$missing"
    [ "$(df -g "$R" | awk 'NR==2 {print $4}')" -ge 12 ] || die "this needs about 12 GB of free space"
    [ -x "$W/venv/bin/python" ] || python3 -m venv "$W/venv"
    "$W/venv/bin/python" -c 'import PIL, Crypto' 2>/dev/null ||
        "$W/venv/bin/pip" install -q pillow pycryptodome
    echo "ok"
}

step_qemu() {
    say "Building QEMU 11.0.0 with the iPhone 4 machine"
    local q=$W/qemu
    if [ ! -f "$q/.patched" ]; then
        fetch $QEMU_URL $QEMU_SHA256 "$W/downloads/qemu-11.0.0.tar.xz"
        rm -rf "$q"; mkdir -p "$q"
        tar -xf "$W/downloads/qemu-11.0.0.tar.xz" -C "$q" --strip-components 1
        patch -s -p1 -d "$q" < "$R/qemu/qemu-11.0.0.patch"
        touch "$q/.patched"
    fi
    cp -Rp "$R/qemu/src/" "$q/"
    mkdir -p "$q/build"
    [ -f "$q/build/build.ninja" ] || (cd "$q/build" && ../configure \
        --target-list=arm-softmmu --enable-tcg --enable-cocoa --enable-slirp \
        --disable-docs --disable-werror --disable-gtk --disable-sdl --disable-vnc \
        --disable-curses --disable-libssh --disable-vde --disable-snappy \
        --disable-bzip2 > configure.log 2>&1) || die "configure failed: see $q/build/configure.log"
    ninja -C "$q/build" qemu-system-arm | tail -1
}

step_angle() {
    say "Getting ANGLE (OpenGL ES on Metal)"
    [ -f "$W/angle/libGLESv2.dylib" ] && { echo "already there"; return; }
    local zip=$W/downloads/electron.zip
    local lib="Electron.app/Contents/Frameworks/Electron Framework.framework/Versions/A/Libraries"
    fetch $ELECTRON_URL $ELECTRON_SHA256 "$zip"
    mkdir -p "$W/angle"
    unzip -qoj "$zip" "$lib/libEGL.dylib" "$lib/libGLESv2.dylib" LICENSES.chromium.html -d "$W/angle"
    rm -f "$zip"
    echo "ok"
}

step_helpers() {
    say "Building the helpers that run inside iOS"
    make -s -C "$R/helpers" 2>&1 | grep -v 'incompatible-sysroot\|signing with SHA1' || true
    [ -f "$R/helpers/emu-install" ] && [ -f "$R/helpers/libemuload.dylib" ] ||
        die "the helpers did not build: run make -C helpers"
    echo "ok"
}

step_firmware() {
    say "Unpacking the firmware"
    if [ -f "$W/firmware/rootfs.img" ] && [ -f "$W/boot/kernelcache.bin" ] &&
       [ -f "$W/boot/DeviceTree.n90ap.bin" ] && [ -f "$W/boot/ramdisk.dmg" ]; then
        echo "already there"; return
    fi
    [ -f "$1" ] || die "give the path of iPhone3,1_6.1.3_10B329_Restore.ipsw (see README.md)"
    [ -f "$W/keys.txt" ] || die "work/keys.txt is missing: copy keys.example.txt there and fill it in"
    [ "$(shasum "$1" | cut -d' ' -f1)" = "$IPSW_SHA1" ] ||
        die "$1 is not Apple's iOS 6.1.3 (10B329) for iPhone3,1 (checksum differs)"
    "$W/venv/bin/python" "$R/tools/firmware.py" "$1" "$W/keys.txt" "$W/firmware" "$W/boot"
}

step_images() {
    say "Building the installer and the System partition"
    [ -f "$W/boot/installer.hfs" ] || "$R/tools/mkinstaller.sh"
    [ -f "$W/boot/system.img" ] || "$R/tools/mksystem.sh"
}

step_install() {
    say "Installing iOS on the emulated phone (a few minutes)"
    [ -f "$W/state/nand.img" ] && { echo "already installed: delete work/state/nand.img to start over"; return; }
    mkdir -p "$W/state"
    # a half-finished install must not look like a phone next time
    NAND=$W/state/nand.img.part; rm -f "$NAND"; export NAND
    "$R/tools/install.sh" 3000 > "$W/state/install.log" 2>&1 || true
    grep -aq "emu-install: complete" "$W/state/install.log" ||
        die "the install did not finish: see work/state/install.log"
    mv "$NAND" "$W/state/nand.img"
    echo "ok"
}

mkdir -p "$W"
case ${1:-} in
check|qemu|angle|helpers|images|install) "step_$1" ;;
firmware) step_firmware "${2:-}" ;;
""|-h|--help) sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//'; exit 2 ;;
*)
    ipsw=$1
    step_check; step_qemu; step_angle; step_helpers
    step_firmware "$ipsw"; step_images; step_install
    printf '\nDone. Start the phone with tools/run.sh\n' ;;
esac
