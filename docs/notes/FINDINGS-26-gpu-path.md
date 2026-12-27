# 26 — Toward the GPU: forwarding OpenGL ES to the host

Plan (see the discussion in FINDINGS-25): stop compositing on the emulated
CPU. Let QuartzCore take its OpenGL ES path, as on the real iPhone 4, and run
the GL on the host GPU through ANGLE (OpenGL ES on Metal), which works on
macOS and on iOS for the iPhone 16 Pro port. Games' GL comes along for free.
LightTouchMac (iOS 3 on an iPod touch 2G, QEMU based) does the same for
GLES 1.1: `contrib/it-gles/mbxshim.c` replaces the MBX driver bundle and
forwards through a trapped `mcr p15, 3, …, c15, c15, 0`.

## Measuring: tools/bench.sh

Boots headless with `FPS_TRACE` (one `fbchg <wall ms>` per changed frame;
frames are drawn for measurement even without a window). Scenes:

- page flicks: median fps and share of frames on time;
- dragging the Settings list;
- launching and closing Settings: time to settle.

Before each scene it checks with `tools/screen.py` (which now also
recognises Settings) that it is where it should be.

| | flick | on time | Settings | launch | close |
|---|---|---|---|---|---|
| native span loops off | 28.6 fps | 49% | 2.3 fps | 615 ms | 1356 ms |
| on (FINDINGS-25) | 40.8 fps | 71% | 5.8 fps | 609 ms | 1160 ms |

## The channel: hypercall + host files

- `target/arm/tcg/hypercall.c`: user-mode `mcr p15, 3, Rt, c15, c15, 0` (no
  core defines it) calls the machine's handler with Rt, a pointer to a
  36-byte request block `{op | 0x80000000, a[6], ret, fault}`.
  `arm_guest_read`/`arm_guest_write` copy through the TLB a page at a time.
  A missing mapping on a read raises the guest's fault and the MCR restarts.
  Write faults can't be raised that way: XNU decodes the faulting
  instruction to tell reads from writes, sees an MCR, treats it as a read and
  loops forever. So handlers check outputs first (`arm_guest_writable`), and
  on a miss return the address in `fault`; the guest touches it
  (`ldrexb`/`strexb`, a real write) and repeats the call (`helpers/emu.h`).
- `hw/arm/s5l8930x_emu.c`: LOG, QUERY (version, GL on), FILE_SIZE, FILE_READ
  from one host directory (machine property `hostfs`, plain file names
  only). Machine property `gl` turns GL forwarding on; `GL=1 tools/run.sh`.
- Guest side: `helpers/emu.h`.

## Getting into the guest: libemuload

`/usr/lib/libemuload.dylib` is injected into backboardd
(`DYLD_INSERT_LIBRARIES` in its launchd plist, `tools/mksystem.sh`). Its
constructor asks the host whether GL is on. If it is, it sets
`CA_ENABLE_OGL=1` (overriding the plist's 0), copies `libemugl.dylib` from
the host (hostfs → `/private/var/tmp`) and loads it. It interposes `dlsym`:
the `gli*` names resolve to libemugl's. With `gl=off` nothing changes.
libemugl can be rebuilt on the Mac (`make -C helpers libemugl.dylib`) and
takes effect at the next boot, with no reinstall. First boot: all of this
works, and EAGL's 17 `gli*` lookups arrive.

## How EAGL uses its GL engine (OpenGLES.framework, 10B329)

- `eagl_init`: `dlopen(<OpenGLES bundle>/GLEngine.bundle/GLEngine, 5)`, then
  `gliInitializeLibrary(svc, &flag, 1, 0, flags)` (with an `IOAcceleratorES`
  service) or `(0, 0, 0, 0, flags)` (without). It then `dlsym`s 17 names into
  `gli_plugin[1..17]`, 32 bytes apart in `eagl_gli_names`, in this order:
  - ChoosePixelFormat, DestroyPixelFormat
  - QueryRendererInfo, DestroyRendererInfo
  - CreateContext, CreateContextWithShared, DestroyContext
  - AttachDrawable, AttachDrawableWithOptions
  - SetInteger, GetInteger, GetAttribute, SetAttribute, CopyAttributes
  - GetVersion, BindViewES, PresentViewES

  It then calls `gliGetVersion(&a, &b, &c)` (must be non-zero), then
  `gliChoosePixelFormat(&gli_pixelformat, attribs)` (0 and a non-null
  format). Without the SGX driver the real engine fails here and backboardd
  retries forever; that was the first boot's log with gl=on.
- `-[EAGLContext initWithAPI:properties:]`: `calloc(1, 0x1cf8)` context
  block, then `gliCreateContextWithShared(&blk->rend (+0x10),
  sharegroup+0xc, sharegroup->shared (+0x40), &blk->dispatch (+0x14),
  blk + 0xe5c, api)`, with api 4 for ES1 and 8 for ES2; 0 is success.
  Afterwards `gliSetInteger(rend, 0x3e3 / 0x3a1 / 0x3a0, &1)` depending on
  the SDK the app linked against.
- Every `gl*` entry point: current block = `*(TPIDRURO & ~3) + 0x78`, then
  `blk->dispatch[slot](blk->rend, args…)`. The dispatch table is the Mac's
  `GLIFunctionDispatch` (macOS SDK `OpenGL.framework/Headers/gliDispatch.h`),
  laid out from +0x14: `clear` is slot 10 (+0x3c), `draw_arrays` slot 65
  (+0x118), the same numbering LightTouch's shim uses.
- EAGL also calls `IOAccelDeviceCreate`/`IOAccelSharedCreate` (with an
  `IOAcceleratorES` service), `IOSurfaceGet*` and
  `IOMobileFramebufferSwapSignal`.
- QuartzCore: `CA::OGL::GLESContext` renders into IOSurfaces (EAGL native
  windows, `native_window_begin_iosurface`) and swaps them to the display.
  Layer contents drawn by the CPU become textures through
  `_CAEAGLContextTexImageIOSurface`. Its shaders are GLES 2 (GLSL built at run
  time).

## The GL engine: libemugl (helpers/emugl.c)

- The 17 `gli*` functions. The pixel format is a linked list of records
  (`+0` next, `+4` plugin, byte `+9` bit 0 "engine signals swaps"); ours
  clears bit 0 so EAGL calls `IOMobileFramebufferSwapSignal(fb, swap,
  layer)` itself, which libemuload interposes to write surfaces back first
  (`EMU_GL_FLUSH`).
- `gliCreateContextWithShared` fills the 914-slot dispatch table with thunks
  that pass the slot, the renderer and r1-r3 plus sp to the host (one
  hypercall per GL call). `glGetString` answers in the guest with the SGX535
  strings, so Core Animation picks the same paths as on the phone.
- `gliSetInteger`: `0x38e` binds an IOSurface to the current texture (the
  host records its physical pages); `0x399` sets row inversion; `0x2c1`
  (swap notification) is unused since EAGL signals the swap itself.
- Share groups: `gfxCreateSharedState` and friends are stand-ins; the
  token identifies the share group to the host.
- `CA_ENABLE_TILING=0` (set in libemugl's constructor). With an AppleCLCD
  present QuartzCore tiles its display surfaces (`CA::Render::
  supports_tiled_iosurfaces`) and the display pipe is programmed with a
  tiled stride (`0xa002`: 16-line tile rows, bit 1 = tiled). The host
  renders and writes back linear pixels, so the first frames came out as
  bands; linear surfaces fix that.

## Host: hw/arm/emugl.c

- ANGLE on Metal; one EGL context per guest context, sharing as the guest's
  share groups do. `tools/research/gen_emugl.py` generates the slot table and direct
  calls for the 166 all-scalar functions from OpenGLES.framework's own entry
  points and the Khronos headers; the 135 taking pointers are handled by
  hand (`call_manual`), reading and writing guest memory.
- Client-side vertex arrays are streamed into a buffer at draw time.
- Apple ES differences: `UNPACK_ROW_BYTES_APPLE` (0x8a16) gives the source
  pitch, `UNPACK_CLIENT_STORAGE_APPLE` is a hint, and BGRA data may go into
  an RGBA texture (and with type `8_8_8_8_REV`). ANGLE rejected the latter,
  leaving Settings' pinstripe pattern black; uploads now repack rows and
  use BGRA throughout.
- IOSurfaces: uploaded when the guest wrote their pages since (QEMU's VGA
  dirty log), written back to guest memory (`glReadPixels`, then a copy
  straight into guest RAM that leaves the dirty log alone) when the guest
  flushes or signals a swap. The display model scans out guest memory as
  before.
- `qom-set /machine gl-debug N`: 1 surfaces, 2 every call, 3 also GL errors.

## Results

Everything seen so far renders as on the phone: lock screen, home screen,
Notification Center, the app switcher, Spotlight, keyboards, Settings and
the built-in apps (linen, felt, paper and pinstripe patterns included).

| | flick | on time | Settings | launch | close |
|---|---|---|---|---|---|
| software compositor, native span loops (FINDINGS-25) | 40.8 fps | 71% | 5.8 fps | 609 ms | 1160 ms |
| GPU path | 44.1 fps | 88% | 33.2 fps | 633 ms | 1023 ms |
| + ASID-tagged TLB (below) | 46.6 fps | 86% | 33.0 fps | 624 ms | 1015 ms |

Settings scrolling is at the input feed's ceiling (~40 moves a second from
`touch.sh`). The flick figure is over whole gestures including their first
frames, where the finger is still crossing the scroll threshold; within the
movement frames come every 16-17 ms. Launch and close are now mostly
iOS's own animation lengths plus the 150 ms Home press.

## An ASID-tagged TLB (accel/tcg/cputlb.c)

With the compositing gone from the CPU, a host profile of the vCPU thread
during flicks showed where the rest went: 13% looking up translation blocks
after jump-cache misses, 10% refilling the TLB. iOS changes ASID
(CONTEXTIDR) 5,000-44,000 times a second, and QEMU flushed the whole TLB and
jump cache on each change, kernel mappings included.

`tlb_switch_context()` now sets the current TLB tables and jump cache aside
under the old ASID and brings back those of the new one (up to 16 address
spaces, least recently used recycled), as a TLB tagged by ASID would.
Anything that changes the current TLB changes the stashed ones: whole-index
flushes drop them, page flushes (TLBIMVA: hundreds to thousands a second)
remove the page from each, dirty-tracking resets apply to each, and tb_flush
clears their jump caches; stale jump-cache entries for invalidated blocks
are rejected by the lookup (`CF_INVALID`). 95% of switches find their
tables. The vCPU went from ~95% busy during flicks to ~40%.
`QEMU_TLB_NO_ASID=1` restores flushing.

Also measured on the way: clearing the dirty log page by page after each
write-back cost a full TLB walk per page (13% of the vCPU thread).

## Smoothness: where the remaining dropped frames came from

Settings still didn't feel like a locked 60 fps. Three measurements with
`tools/bench.sh`'s new fling scene (the list coasting after a flick, so the
input feed doesn't cap it) and a script that drags at exactly 60 Hz
(`drag60.py`: 83-97% of frames on time) pointed at, in turn:

1. **The frame readback on the vCPU thread** (~16% of its busy time: Metal
   detiles on the CPU in `glReadPixels`). Now the swap only flushes the GPU;
   the display model reads a scanned-out surface back itself when it draws
   (`emugl_display_sync`, main loop thread, its own context in the surface's
   share group). Surfaces are also dropped on `glDeleteTextures` now (their
   texture names were being reused for ordinary textures), under a lock
   shared with the display thread.
2. **MMIO.** The timer at 0xbf102000 is read 100,000-220,000 times a second:
   ARMv7 has no user-readable counter, so `mach_absolute_time` and the
   kernel's clock read it through the kernel. Every read took the BQL and,
   since QEMU 8.2, *retranslated its TB* so the access ends it
   (`cpu_io_recompile`), which only icount needs. Now `io_prepare`
   recompiles only under icount, and the timer region is lockless for reads
   (`memory_region_enable_lockless_io`; writes take the BQL).
3. **Timer lateness.** macOS has no `ppoll`, so QEMU slept in `g_poll` with
   whole milliseconds; iOS programs its next tick a fraction of a
   millisecond ahead, and ~45% of timer interrupts came 1-4 ms late.
   `qemu_poll_ns` now uses `select()` (microseconds) for sub-millisecond
   timeouts, and the main loop thread runs at user-interactive QoS. 1-4 ms
   late went from ~680 a second to ~25.

Together: the vCPU is 38% busy during 60 Hz Settings drags, from 72%.
The frame-by-frame view (`KICK_TRACE=1` prints the vCPU's busy time each
vblank as `vb <us>`) then showed that what the fling scene still counted
as drops were the input script's: its 20 ms touch steps against 16.7 ms
frames, and the 50 ms it holds the finger still before lifting. The first
frames after touch-down used to be CPU-bound (up to 19 ms of work a frame);
they are now 0-6 ms. The scene now measures the coast itself:

| | fling on time | dropped |
|---|---|---|
| first 800 ms of each fling (old measure, input artifacts included) | 89% | 75 |
| coasting only, all of the above | 97% | 5 |

The jump cache went from 4,096 to 16,384 entries (`TB_JMP_CACHE_BITS`
14): iOS's working set (kernel, UIKit, QuartzCore) missed it constantly.

## OpenGL ES in apps

- **Everywhere:** `/etc/launchd.conf` (`setenv DYLD_INSERT_LIBRARIES
  /usr/lib/libemuload.dylib`; `launchctl` applies it at boot) injects the
  loader into every job. Its GFXShared and IOMobileFramebuffer interposers
  are weak imports: most processes load neither, and a strong reference
  would stop them launching. libemugl is loaded lazily, at a process's
  first `gli*` lookup, through its own `$TMPDIR` (sandboxed apps can write
  there) and removed once loaded. Only backboardd gets `CA_ENABLE_OGL=1`.
- **Drawables:** `renderbufferStorage:fromDrawable:` calls
  `gliBindViewES(rend, layer.nativeWindow, retained, colorFormat)`, and
  `presentRenderbuffer:` calls `gliPresentViewES(rend)`. Core Animation's
  native window is `{version 3, attach, detach, begin_iosurface, swap,
  collect, begin_properties}`. Apple's engine attaches with its own
  callbacks `{cookie, create_buffer (returns 1: CA allocates), destroy_buffer,
  preflight}`. It takes `begin_iosurface()`'s IOSurface and binds it to the
  bound renderbuffer with `gliSetInteger(0x38e, {id, GL_RENDERBUFFER, ifmt,
  w, h, fmt, type, plane, flags})` plus `0x399 {GL_RENDERBUFFER, 1}`
  (inverted). Ours does the same with the host: `EMU_GL_VIEW` gives the
  renderbuffer storage of the buffer's size. `EMU_GL_PRESENT` reads it back,
  rows flipped, into the IOSurface and marks the pages written so
  backboardd uploads them; then comes `swap(nw, 1)` and the next buffer.
  Our `preflight` returns 0 (no hardware rotation, no tiling).
- **ES 1.1** (many games of the time): `glVertexPointer`, `glColorPointer`,
  `glNormalPointer`, `glTexCoordPointer` (per client unit) and
  `glPointSizePointerOES` client arrays are streamed like ES 2's attributes.
  `glProgramUniform*EXT` (Maps' VectorKit) becomes `glUniform*` with the
  program made current.
- **Testing:** libemuload loads `helpers/inject-<process>.dylib` into
  `<process>` when that file exists. `helpers/gltest.c` builds
  `gltest.dylib`. Copied to `inject-MobileNotes.dylib`, it puts an ES 1.1
  view over Notes: clears, scissored squares for orientation, a rotating
  vertex-coloured triangle and a textured quad, at 60 fps (178/180 frames
  on time). Maps' map view renders (without map data: Apple's iOS 6 servers
  are gone).

### A deadlock, and the scanout readback

Reading a scanned-out surface back on the display thread straight from its
texture deadlocked once apps drew too. ANGLE waits for every GPU use of the
texture, including commands the vCPU's context has recorded but not
submitted, while the display thread holds the BQL the vCPU needs to go on.
Now, at each swap, the vCPU flushes every context that drew. For surfaces
on the display it first queues `glReadPixels` into a pixel buffer and a
fence. The display thread waits only on that fence (submitted work) and
copies from the mapped buffer. In flings it was never not ready at vblank.

## Tools

- `KICK_TRACE=1`: when in the 16.7 ms frame each swap is kicked (µs after
  the vblank; 4-9 ms during flicks), and `vb <us>`, the vCPU's busy time in
  each frame.
- `TIMER_DEBUG=1`: kernel timer expiries a second and how late they fire.
- `contrib/plugins/guestprof.c` `watch=PC[:PC...]`: call chains reaching
  those blocks (frame-pointer walk), in `callers.txt`. The kernel's DMA
  segment walker is called ~24,000 times a second from
  IOMobileGraphicsFamily: each swap prepares the 2.4 MB display surface for
  DMA page by page (about 9% of guest instructions).
- libemugl logs the address of `IOSurfaceLookup` at start-up; subtract
  `0x34f845dd` for this boot's shared cache slide (`tools/research/gprof.py`).

## Next

1. App drawables without the copy through guest memory: backboardd could
   use the app's host renderbuffer directly (EGLImage across share groups).
2. Show GPU-rendered frames without the readback: the display surface is
   already a host texture.
3. Build ANGLE from source (release, and iOS for the iPhone port);
   `work/angle` holds a copy of Chromium's for now.
4. Installing apps (IPAs) to try real games.

## Zero-copy app frames

Presenting an app's GL frame used to read it back from the GPU into the
IOSurface in guest memory (flipped). backboardd then uploaded it again as
a texture. Now it stays on the GPU (hw/arm/emugl.c, "Zero-copy app frames"):

- The EAGL view's renderbuffer gets its storage from an EGLImage, and so
  does each IOSurface the app presents into. Present blits the
  renderbuffer into the IOSurface's image, flipped, in a private ES 3
  context. backboardd's texture for that IOSurface is bound to the same
  image (`glEGLImageTargetTexture2DOES`), matched by the RAM address of
  the IOSurface's first byte.
- This ANGLE build makes EGLImages only of Metal textures
  (`EGL_ANGLE_metal_texture_client_buffer`), not of GL textures or
  renderbuffers (`EGL_BAD_PARAMETER`: no `EGL_KHR_gl_texture_2D_image`).
  So the images are private RGBA8 Metal textures on the system device,
  made through the Objective-C runtime.
- Flappy Bird, 15 s of play: QEMU CPU 7.6 s -> 7.0 s. Frame pacing is
  unchanged (the game runs at about 30 fps). Sky Burger renders through it
  too, and leaving and relaunching a game works.
- `EMUGL_ZEROCOPY=0` goes back to copying.

## Later (Dec 27): which ANGLE

The published setup takes ANGLE from an Electron release instead of the copy
used until then. Electron 43's (ANGLE 2.1.28111) ran the system fine, but OpenGL
ES 1.1 games stayed blank: "Created framebuffer with size 0, 0". In ES 1.1
contexts it returns GL_INVALID_OPERATION for the framebuffer calls without the
OES suffix, which `emugl.c` uses for every context. ANGLE 2.1.23105 (used during
development) and 2.1.23107 (Electron 31) accept both, so `setup.sh` pins
Electron 31. Moving to a newer ANGLE means calling the `...OES` names in ES 1.1
contexts.
