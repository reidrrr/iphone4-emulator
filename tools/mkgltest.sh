#!/bin/bash
# Build work/state/GLTest.ipa: a minimal app (helpers/testapp/main.c) with the
# OpenGL ES test view (helpers/gltest.c) built in, starting 3 s after
# launch; and work/state/GLEarly.ipa, which starts it during launch, before its
# window is visible (as games do). Install with
#   tools/ipa.sh install work/state/GLTest.ipa work/state/GLEarly.ipa
set -e
R=$(cd "$(dirname "$0")/.." && pwd)
H=$R/helpers
SDK=$(xcrun --sdk macosx --show-sdk-path)

build() {   # name, bundle id, display name, extra compiler flags
    local W APP
    W=$(mktemp -d)
    APP=$W/Payload/$1.app
    mkdir -p $APP
    xcrun clang -target armv7-apple-ios6.0 -mios-version-min=6.0 -marm \
        -fno-stack-protector -Os -isysroot $SDK -Wno-incompatible-sysroot \
        -nostdlib $4 -I$H $H/testapp/main.c $H/gltest.c \
        $H/libSystem.tbd $H/CoreFoundation.tbd $H/testapp/UIKit.tbd \
        $H/testapp/libobjc.tbd -Wl,-e,_main -Wl,-pie \
        -Wl,-undefined,dynamic_lookup -Wl,-w -o $APP/$1 2>&1 |
        grep -v incompatible-sysroot || true
    cat > $APP/Info.plist <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleIdentifier</key><string>$2</string>
	<key>CFBundleExecutable</key><string>$1</string>
	<key>CFBundleName</key><string>$1</string>
	<key>CFBundleDisplayName</key><string>$3</string>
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
    rm -f $R/work/state/$1.ipa
    (cd $W && zip -qr $R/work/state/$1.ipa Payload)
    rm -rf $W
    echo "$R/work/state/$1.ipa"
}

build GLTest com.emu.gltest 'GL Test' ''
build GLEarly com.emu.glearly 'GL Early' -DGLTEST_EARLY
# as GL Early, but claiming the iOS 7 SDK (as Flappy Bird does): Core
# Animation and UIKit take their iOS 7 paths for it
build GLSeven com.emu.glseven 'GL Seven' \
    '-DGLTEST_EARLY -Wl,-platform_version,ios,6.0,7.0'
# as GL Seven, at scale 1 (a 320x480 buffer, as Flappy Bird's)
build GLOne com.emu.glone 'GL One' \
    '-DGLTEST_EARLY -DGLTEST_SCALE1 -Wl,-platform_version,ios,6.0,7.0'
