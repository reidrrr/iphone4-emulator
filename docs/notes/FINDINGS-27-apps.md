# 27 — Installing apps (.ipa)

Apple's servers no longer serve or sign iOS 6 apps, so apps come as .ipa
files: unsigned, self-signed, or re-signed. `tools/ipa.sh` installs them the
way iTunes did, through installd, with installd's signature check relaxed
the way AppSync did it on jailbroken phones.

    tools/ipa.sh install APP.ipa...     (the emulator running)
    tools/ipa.sh list
    tools/ipa.sh uninstall BUNDLE_ID

App Store downloads are encrypted for the buyer's Apple ID (FairPlay,
`cryptid 1`): they install but can't run.

## How

- **Inbox.** The machine property `inbox` (tools/run.sh: `work/state/inbox`)
  names a host directory. Hypercalls: `EMU_INBOX_NEXT` returns the oldest
  `*.ipa` or `*.cmd` there; `EMU_FILE_SIZE`/`EMU_FILE_READ` with `a5 = 1`
  read from it; `EMU_INBOX_DONE` writes `<job>.result` ("status message")
  and removes the job. `ipa.sh` writes jobs atomically (a dotfile, then a
  rename) and waits for the result. Jobs left while the emulator is off
  run at its next boot.
- **emu-appd** (`helpers/emu-appd.c`, `/usr/libexec/emu-appd`, launchd
  job `com.emu.appd`, root). It checks the inbox every 2 s. It copies an
  .ipa to `/var/mobile/Media/PublicStaging` (4 MB per hypercall) and calls
  `MobileInstallationInstall(path, {ApplicationType: User})`. `.cmd` jobs
  are `uninstall <id>` and `list` (`MobileInstallationLookup`).
- **installd's gatekeeping, part 1: the caller.** installd refuses
  `Install` unless the caller has the entitlement
  `com.apple.private.mobileinstall.allowedSPI` = [Install, Uninstall,
  Lookup, …]. emu-appd is ad-hoc signed with it
  (`helpers/emu-appd.entitlements`). The iOS 6 kernel reads only a SHA-1
  CodeDirectory. Current `codesign` won't sign SHA-1 only, but
  `--digest-algorithm=sha1,sha256` puts the SHA-1 one in slot 0 (the one the
  kernel reads), with the SHA-256 one as the alternate.
- **Part 2: the app's signature.** installd validates it with libmis
  (`MISValidateSignatureAndCopyInfo`). libemuload interposes that
  (weakly: only libmis users have it) and hands the decision to the
  process's injected library's `emuhook_MISValidateSignatureAndCopyInfo`
  (`helpers/appsync.c`, served as `helpers/inject-installd.dylib`).
  libmis decides first. If it refuses, the hook returns 0 with no info
  dictionary, which installd takes as validated: it returns early without
  entitlements or signer details. The kernel doesn't enforce code
  signatures here (`amfi_get_out_of_my_way=1 cs_enforcement_disable=1`).
- **launchd ownership.** launchctl skips job plists not owned by root
  ("Dubious ownership"). The Mac can't create root-owned files in the
  image without sudo; files `mksystem.sh` replaces keep Apple's owner,
  added ones don't. The installer (`helpers/installer.c`, `fix_owners`)
  chowns the added files to root after laying the System image down.
- **Test app:** `tools/mkgltest.sh` builds `work/state/GLTest.ipa`, a minimal
  UIKit app written against the Objective-C runtime in C
  (`helpers/testapp/main.c`, with stub `.tbd`s for UIKit and libobjc),
  with the OpenGL ES test view (`helpers/gltest.c`). It installs in about
  7 s, shows on the home screen, and runs full screen at 60 fps.

## First real game: Flappy Bird (and what it took)

It froze on its launch image, with Home dead. Three separate problems:

1. **"rendering error 502"** (GL_INVALID_OPERATION) in backboardd. Apple's
   dispatch table has one slot for deleting shaders and programs (the Mac's
   ARB_shader_objects `glDeleteObjectARB`); the generated table named it
   glDeleteProgram, so every glDeleteShader failed. The host now asks
   `glIsShader` (shaders and programs share one name space).
2. **Buffer starvation in the app.** With all three of Core Animation's
   buffers queued and none handed back, `begin_iosurface` sleeps up to a
   second per call (flushing the app's CATransaction first only for apps
   linked against the iOS 6 SDK). libemugl now never swaps without a
   buffer, flushes the transaction itself, and begins the next buffer on a
   queue of its own: if none is ready at present time the frame is dropped,
   so the app's main thread never waits there.
3. **The actual freeze: detached image queues.** For an opaque full-screen
   GL layer, Core Animation can hand the buffers straight to the display
   pipe ("detached"), which scales a 320x480 buffer itself. The display
   model doesn't do that; the render server stalled, SpringBoard's launch
   image (and Game Center's sign-in sheet, which is what was waiting behind
   it) never appeared, and Home had nothing to act on. libemugl sets
   `CA_DISABLE_DETACHED=1` in backboardd: the layer is composited on the
   host GPU instead. Reproduced and verified with test apps: GL Early (GL
   from launch), GL Seven (iOS 7 SDK) and GL One (scale 1: froze until the
   fix). `tools/mkgltest.sh` builds all of them.

Also: `emu-appd` retries an install when installd's start-up clears the
staging directory under a job queued before boot.

Tools used: stackshots (`EXTRA_BOOTARGS=emu-stackshot=1`,
`tools/research/stackshot.py`) showed who was frontmost (priority 47) and where the
game's main thread waited; `PROBE_LOG=clcd` the display pipe's commands;
`NIC=none tools/run.sh` boots without networking.

## Minecraft Pocket Edition 0.8.1 (landscape, OpenGL ES 1.1)

- **Landscape:** the game draws sideways into the portrait screen, as on
  the phone. The R key turns the window (`s5l8930x_rotation`: the
  composer writes rows as columns, and window touches are turned back;
  `touch.sh` keeps phone coordinates). Cocoa swaps the window's width and
  height on a turn, instead of fitting the new shape into the old frame,
  which shrank it at every press.
- **Frozen at the seed field:** `renderbufferStorage:fromDrawable:` gave
  storage only when the bound renderbuffer's name changed. Minecraft
  remakes its framebuffer when the keyboard shows, GL hands back the freed
  name, and the new renderbuffer stayed 0x0. It now always (re)specifies.
- **Untextured blocks:** the block atlas is 512x256 with levels 0-4 and
  `TEXTURE_MAX_LEVEL_APPLE` = 4. ANGLE's ES 1.1 contexts reject that
  parameter (and can't enable the extension), so the texture was
  incomplete and ES 1.1 drew untextured. `tex_level` sets BASE/MAX_LEVEL
  from an ES 3 context in the same share group, which ANGLE allows and
  which the ES 1.1 context then honours (checked with a draw readback).
- **The world drawn from the wrong place:** ES 1.1's array-valued calls
  (`glMultMatrixf`, `glLoadMatrixf`, `glFogfv`, `glLightfv`, materials, the
  texture environment, clip planes, point parameters and their getters)
  had no handlers and were dropped with a one-time "not implemented"
  warning. Minecraft's camera arrives by `glMultMatrixf`. `es1_vector`
  handles the family, with per-parameter value counts.

## Cut the Rope, Plants vs. Zombies

- **backboardd crashed once** under another game. texImageIOSurface read
  rows x height bytes from the surface's base, and a small surface
  (starting 0x20 into a page) had less memory than that: the host's read
  hit an unmapped page, a fatal fault for the caller. libemugl now sends
  the pages the surface's allocation covers (`IOSurfaceGetAllocSize`, weak)
  in the top half of the row-pitch argument, and the host reads no further.
- **Cut the Rope 2.3: black intro video, sound fine.** `intro.mp4` is
  MPEG-4 Part 2 (`mp4v`) with AAC. Video is decoded by the vxd block
  (AppleVXD375 loads; the hardware isn't modelled), so no frame ever
  reaches the video layer: no IOSurface binds while it plays. Needs a
  video decoder: a guest decoder plugin forwarding compressed samples to
  the host's VideoToolbox is the likely route.
- **PvZ 1.9.9: keyboard works here** (on-screen keys by touch, with sound
  on and off; profile created). Not reproduced; the Mac keyboard's H, P,
  M, R keys are the phone's buttons, and H is Home.

## Bad Piggies (Unity, OpenGL ES 2.0): vertex array objects

Menus and levels drew only fragments: no background, bits of objects.
There were no GL errors and no missing functions. Unity keeps its vertex
setup in vertex array objects (`glBindVertexArrayOES`, thousands of binds
a second). emugl tracks the element buffer binding and each attribute's
array (pointer, buffer, enabled) to know which draws read guest memory. It
kept that per context, but in GL it belongs to the bound VAO. After a
switch, index-buffer offsets were read as guest pointers and the other way
round. The tracked state now goes with the VAO: saved and restored on
bind, GL's initial state for a new one, dropped on delete
(`vao_switch`). The array buffer binding stays per context, as in GL.
Menus, episode select and the build screen render correctly.

Also seen: putting the phone to sleep while a game plays sound
(Bad Piggies) hangs mediaserverd, and ReportCrash kills it about 9 s later.
Sleeping from the home screen is fine. Not looked into yet.

## Sonic Dash: crash past the first obstacles (glDrawElements)

Unity 4 (Sonic Dash 1.3) died every run once the first obstacles had gone
by. The crash report went to the serial log, because the phone's
CrashReporter folder was full ("Not saving crash log because we have
reached the limit"). It showed:

- `EXC_BAD_ACCESS` at 0x024e4000, a page boundary;
- thread 0 in Mono's signal handler, called from `_sigtramp`, called from
  OpenGLES + 0x143c. With the shared cache's slide taken off, that return
  address is in `glDrawElements`.

The draw's indices were in an element buffer and some vertex arrays in app
memory. We don't see the indices in that case, so hw/arm/emugl.c copied a
fixed 65536 vertices of each array: 2.3 MB at a 36-byte stride, far past
the end of small arrays. Reading guest memory raises the guest's fault on
an unmapped page, and the app took it as its own. Now:

- each share group keeps a copy of what apps put in element buffers
  (`EmuglShare.indices`: `glBufferData` and `glBufferSubData` on
  `ELEMENT_ARRAY_BUFFER`, dropped on `glDeleteBuffers`). The draw copies up
  to the highest index, as it does for indices in app memory;
- without a copy (or indices past its end), it still copies up to 65536
  vertices, but each array stops at the first page the app can't read
  (`readable`, a non-faulting TLB probe);
- the scan only happens when some enabled array is in app memory.
