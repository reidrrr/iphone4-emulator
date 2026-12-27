# The open items: Safari's rendering error, H.263, restarting

A script reproduced each open item from the notes on the running emulator.
Results, Dec 2:

| item | result |
|---|---|
| Lock during Bad Piggies (FINDINGS-23, -27) | no longer reproduces (below) |
| "CoreAnimation: rendering error 500" (FINDINGS-30) | fixed: an Apple-only texture parameter |
| H.263 (FINDINGS-30) | fixed: VideoToolbox decodes it after all |
| Erase All Content and Settings | works; the reboot at its end needed restart support (new) |
| AudioQueue silence in the AV Sync test (FINDINGS-23) | that test build is gone (helpers/avsync.c uses RemoteIO); not rechecked |

The test suite after all of it: boot 15 s, flick 17.6 fps,
flappy 58.6, tom 8.6, sonic 29.1, no crashes: unchanged.

## Lock during Bad Piggies

Three runs, Bad Piggies 1.5.2 (1.7.0 needs Rovio's asset
servers, gone) on its animated main menu, Sleep/Wake, 30 s watched: no
hang report, no SIGKILL, mediaserverd untouched. The report predates the
I2S rate fix and the audio pacing work of Oct 1-2 (FINDINGS-23).

## "CoreAnimation: rendering error 500"

QuartzCore prints `rendering error %x` with its GL context's error after a
render pass (three call sites, all `ctx->vtable[0x14](ctx, 0)` then the
log): 0x500 is GL_INVALID_ENUM. With `qom-set /machine gl-debug 3`, on
Safari's first launch after boot:

    glPixelStorei(0x8a16 UNPACK_ROW_BYTES_APPLE, 16)
    glTexParameteri(GL_TEXTURE_2D, 0x28ff, 0)  -> GL error 0x500
    glTexSubImage2D(...)

0x28FF is in no Khronos header: a texture parameter private to Apple's
driver, which Core Animation sets to 0 before an upload. ANGLE rejects it.
hw/arm/emugl.c now drops glTexParameter{i,f} with that pname (as it already
consumes the APPLE pixel-store values). After: the call still comes once,
no GL error, no message, the page draws.

## H.263

FINDINGS-30 assumed the Mac had no H.263 decoder. It has:
`VTDecompressionSessionCreate` for kCMVideoCodecType_H263 at 352x288
succeeds (no extensions needed). What failed was ours: MP4VH2 hands H.263
('h263', 's263' tracks) to the vxd as codec 1 with no esds, and
`vxd_start` waited for an MPEG-4 VOP start code (00 00 01 B6) to build an
esds from. H.263 frames open with the 22-bit picture start code
(00 00 80..83) instead, so no session was ever made. hw/arm/emuvxd.c now
takes a codec-1 stream with no configuration whose frame opens with that
code as H.263. Measured (VXD_DEBUG=1): a 352x288 testsrc clip
(`ffmpeg -c:v h263`) in Safari, `codec 1, 352x288, config 0 bytes`,
frames decoded with status 0 and no failures, the test card on screen with
its counter running.

Testing media from the Mac: tools/run.sh now forwards the phone's
10.0.2.101:80 to 127.0.0.1:8263 on the Mac (guestfwd to `nc`; MEDIA=0 to
leave it out, MEDIA_PORT to change it). 10.0.2.2 (QEMU's own address for
the host) doesn't connect here. iOS plays video only from servers that
answer Range requests, which Python's http.server doesn't:
tools/rangeserve.py does, on the loopback only.

## Restarting

Erase All Content and Settings works under emulation: mobile_obliterator
revokes the keys, reformats and rebuilds the Data partition, then launchd
shuts userspace down and the kernel restarts. That restart was never
modelled, so the screen stayed black (the same after any kernel panic).

What the kernel does to restart, from PMGR_DEBUG over a whole boot plus the
erase: the only write anywhere in pmgr+0x2020..0x202c is `0x202c <- 4`, at
the very end. That is the watchdog's control register (above the timer at
+0x2000) and bit 2 resets the chip. hw/arm/s5l8930x.c now treats it as a
restart. Booting again in place isn't practical (the kernel, device tree
and boot args are written into RAM at start, and most devices have no
reset), so QEMU exits, after creating the file named by EMU_RESTART_FILE,
and tools/run.sh, which sets it, boots again. Power-off (PMU 0x12 bit 0,
tools/shutdown.sh) exits without it, as before.

Measured on a copy of the NAND: erase, `s5l8930x: watchdog reset:
restarting`, `run.sh: the phone restarted; booting it again`, and the
setup screen ("Searching...", slide to set up), as on a phone after an
erase.
