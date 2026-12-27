# Guest helpers, armv7 iOS 6. No iOS SDK: installer.c uses the macOS SDK's
# headers and resolves libSystem symbols at load time; keybag_bootstrap.c
# declares what it needs by hand.
SDK := $(shell xcrun --sdk macosx --show-sdk-path)
CC := xcrun clang -target armv7-apple-ios6.0 -mios-version-min=6.0 -marm -fno-stack-protector -Os
LIBS := libSystem.tbd IOKit.tbd CoreFoundation.tbd

all: keybag_bootstrap emu-install libemuload.dylib libemugl.dylib libemuvxd.dylib libemucam.dylib libemuscale.dylib libemuvenc.dylib gltest.dylib exclog.dylib inject-installd.dylib emu-appd

keybag_bootstrap: keybag_bootstrap.c $(LIBS)
	$(CC) -isysroot $(SDK) -Wno-incompatible-sysroot -nostdlib $< $(LIBS) -Wl,-undefined,dynamic_lookup -Wl,-w -o $@

emu-install: installer.c $(LIBS)
	$(CC) -isysroot $(SDK) -Wno-incompatible-sysroot -Wno-unused-command-line-argument -nostdlib $< $(LIBS) -Wl,-undefined,dynamic_lookup -Wl,-w -o $@

# Paravirtual GL (see emuload.c): the loader goes into the system image,
# libemugl is served to the guest from the host at boot (hostfs).
libemuload.dylib: emuload.c emu.h $(LIBS) AppleVXD375Framework.tbd IOSurface.tbd
	$(CC) -isysroot $(SDK) -Wno-incompatible-sysroot -nostdlib -dynamiclib \
	    -install_name /usr/lib/libemuload.dylib $< $(LIBS) \
	    -Wl,-weak_library,AppleVXD375Framework.tbd -Wl,-weak_library,IOSurface.tbd \
	    -Wl,-undefined,dynamic_lookup -Wl,-w -o $@

# the M2 scaler's work on the host (emuscale.c), served like libemugl
libemuscale.dylib: emuscale.c emu.h $(LIBS)
	$(CC) -isysroot $(SDK) -Wno-incompatible-sysroot -nostdlib -dynamiclib \
	    $< $(LIBS) -Wl,-undefined,dynamic_lookup -Wl,-w -o $@

# the H.264 encoder on the host (emuvenc.c), served like libemugl
libemuvenc.dylib: emuvenc.c emu.h $(LIBS)
	$(CC) -isysroot $(SDK) -Wno-incompatible-sysroot -nostdlib -dynamiclib \
	    $< $(LIBS) -Wl,-undefined,dynamic_lookup -Wl,-w -o $@

# the cameras (emucam.c), served from the host like libemugl
libemucam.dylib: emucam.c emu.h $(LIBS)
	$(CC) -isysroot $(SDK) -Wno-incompatible-sysroot -nostdlib -dynamiclib \
	    $< $(LIBS) -Wl,-undefined,dynamic_lookup -Wl,-w -o $@

# the video decoder (emuvxd.c), served from the host like libemugl
libemuvxd.dylib: emuvxd.c emu.h $(LIBS)
	$(CC) -isysroot $(SDK) -Wno-incompatible-sysroot -nostdlib -dynamiclib \
	    $< $(LIBS) -Wl,-undefined,dynamic_lookup -Wl,-w -o $@

# test app view (gltest.c): cp gltest.dylib inject-MobileNotes.dylib to
# have libemuload load it into Notes; remove that copy to stop
gltest.dylib: gltest.c emu.h $(LIBS)
	$(CC) -isysroot $(SDK) -Wno-incompatible-sysroot -nostdlib -dynamiclib \
	    $< $(LIBS) -Wl,-undefined,dynamic_lookup -Wl,-w -o $@

# records raw audio through iOS's input path to the host log (recprobe.c):
# cp recprobe.dylib to inject-<process>.dylib
recprobe.dylib: recprobe.c emu.h $(LIBS)
	$(CC) -isysroot $(SDK) -Wno-incompatible-sysroot -nostdlib -dynamiclib \
	    $< $(LIBS) -Wl,-undefined,dynamic_lookup -Wl,-w -o $@

# logs each CADisplayLink callback (linkprobe.c): cp linkprobe.dylib to
# inject-<process>.dylib to have libemuload load it into <process>
linkprobe.dylib: linkprobe.c emu.h $(LIBS)
	$(CC) -isysroot $(SDK) -Wno-incompatible-sysroot -nostdlib -dynamiclib \
	    $< $(LIBS) testapp/libobjc.tbd -Wl,-undefined,dynamic_lookup -Wl,-w -o $@

# logs every Objective-C exception (exclog.c): cp exclog.dylib to
# inject-<process>.dylib to have libemuload load it into <process>
exclog.dylib: exclog.c emu.h $(LIBS)
	$(CC) -isysroot $(SDK) -Wno-incompatible-sysroot -nostdlib -dynamiclib \
	    $< $(LIBS) testapp/libobjc.tbd -Wl,-undefined,dynamic_lookup -Wl,-w -o $@

# logs an app's audio session hardware settings (audioprobe.c): cp
# audioprobe.dylib to inject-<process>.dylib
audioprobe.dylib: audioprobe.c emu.h $(LIBS)
	$(CC) -isysroot $(SDK) -Wno-incompatible-sysroot -Wno-multichar -nostdlib \
	    -dynamiclib $< $(LIBS) -Wl,-undefined,dynamic_lookup -Wl,-w -o $@

# installing apps not signed by Apple: loaded into installd (see appsync.c)
inject-installd.dylib: appsync.c emu.h $(LIBS)
	$(CC) -isysroot $(SDK) -Wno-incompatible-sysroot -nostdlib -dynamiclib \
	    $< $(LIBS) -Wl,-undefined,dynamic_lookup -Wl,-w -o $@

# the installer daemon (tools/ipa.sh, tools/mksystem.sh)
# ad-hoc signed with the entitlement installd asks its callers for (SHA-1
# page hashes: all the iOS 6 kernel reads)
emu-appd: emu-appd.c emu.h emu-appd.entitlements $(LIBS)
	$(CC) -isysroot $(SDK) -Wno-incompatible-sysroot -nostdlib $< $(LIBS) \
	    -Wl,-undefined,dynamic_lookup -Wl,-w -o $@
	codesign -f -s - --digest-algorithm=sha1,sha256 \
	    --entitlements emu-appd.entitlements $@

libemugl.dylib: emugl.c emu.h $(LIBS)
	$(CC) -isysroot $(SDK) -Wno-incompatible-sysroot -nostdlib -dynamiclib \
	    -install_name /private/var/tmp/libemugl.dylib $< $(LIBS) \
	    -Wl,-undefined,dynamic_lookup -Wl,-w -o $@

clean:
	rm -f keybag_bootstrap emu-install libemuload.dylib libemugl.dylib libemuvxd.dylib libemucam.dylib libemuscale.dylib libemuvenc.dylib gltest.dylib exclog.dylib emu-appd inject-MobileNotes.dylib inject-installd.dylib
