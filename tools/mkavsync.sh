#!/bin/bash
# Build work/state/AVSync.ipa, "AV Sync": the app tools/avsync.sh measures
# audio/video sync with (helpers/avsync.c in helpers/testapp/main.c's app).
# Install with
#   tools/ipa.sh install work/state/AVSync.ipa
# Testing: AVSYNC_CFLAGS=-DAVSYNC_CATEGORY=0x706c6172 AVSYNC_IPA=path builds
# one that plays and records ('plar'), so the phone's DMA runs full duplex.
set -e
R=$(cd "$(dirname "$0")/.." && pwd)
H=$R/helpers
SDK=$(xcrun --sdk macosx --show-sdk-path)
W=$(mktemp -d)
APP=$W/Payload/AVSync.app
mkdir -p $APP
xcrun clang -target armv7-apple-ios6.0 -mios-version-min=6.0 -marm \
    -fno-stack-protector -Os -isysroot $SDK -Wno-incompatible-sysroot \
    -nostdlib -DAVSYNC $AVSYNC_CFLAGS -I$H $H/testapp/main.c $H/avsync.c \
    $H/libSystem.tbd $H/CoreFoundation.tbd $H/testapp/UIKit.tbd \
    $H/testapp/libobjc.tbd -Wl,-e,_main -Wl,-pie \
    -Wl,-undefined,dynamic_lookup -Wl,-w -o $APP/AVSync 2>&1 |
    grep -v incompatible-sysroot || true
cat > $APP/Info.plist <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleIdentifier</key><string>com.emu.avsync</string>
	<key>CFBundleExecutable</key><string>AVSync</string>
	<key>CFBundleName</key><string>AVSync</string>
	<key>CFBundleDisplayName</key><string>AV Sync</string>
	<key>CFBundleVersion</key><string>1.0</string>
	<key>CFBundleShortVersionString</key><string>1.0</string>
	<key>CFBundlePackageType</key><string>APPL</string>
	<key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
	<key>CFBundleSupportedPlatforms</key><array><string>iPhoneOS</string></array>
	<key>MinimumOSVersion</key><string>6.0</string>
	<key>UIDeviceFamily</key><array><integer>1</integer></array>
	<key>UIStatusBarHidden</key><true/>
</dict>
</plist>
PLIST
printf 'APPL????' > $APP/PkgInfo
test -s $APP/AVSync
OUT=${AVSYNC_IPA:-$R/work/state/AVSync.ipa}
rm -f "$OUT"
(cd $W && zip -qr "$OUT" Payload)
rm -r "$W"
echo "$OUT"
