# Spike 01 — Does iOS 6 CoreAnimation have a usable software compositor?

**Verdict: YES. Go.**

Target: iPhone 4 (iPhone3,1 / n90ap / S5L8930X), iOS 6.1.3 build 10B329, codename BrightonMaps.

## Why this mattered

The eShard/Inferno approach to booting iOS under QEMU does not emulate the GPU.
It exposes a dumb framebuffer and patches the guest's QuartzCore to use a software
render path. On iOS 14 that required surgery: QuartzCore's software renderer was
gated behind a hardcoded Metal context that crashed on a null device.

Open question was whether iOS 6-era QuartzCore (OpenGL ES 1.1/2.0 via
IMGSGX535GLDriver, no Metal) retains an equivalent path, or whether it is GL-only.
If GL-only, the project requires emulating PowerVR SGX535 — a multi-year research
problem that would sink the whole effort.

## Method

1. Pulled `iPhone3,1_6.1.3_10B329_Restore.ipsw` from Apple's CDN (still hosted).
2. Root FS is `encrcdsa` / vfdecrypt v2: AES-128-CBC, per-block HMAC-SHA1 IVs.
   The published 36-byte RootFSKey splits 16-byte AES key + 20-byte HMAC key.
   Decrypted with `vfdecrypt` (ships with `dmg2img`), then `dmg2img` -> APM -> HFSX.
   Keys are public because limera1n is an unpatchable bootrom exploit on this SoC.
3. QuartzCore has no on-disk binary (Info.plist only) — real code lives in
   `dyld_shared_cache_armv7` (233 MB, legacy `dyld_v1` format, 569 images).
   Wrote `tools/research/dsc.py`, `tools/research/dscsyms.py`, `tools/research/localsyms.py` to parse it.
4. Recovered 1477 exported + 6857 local symbols for QuartzCore, then disassembled
   with capstone (Thumb-2).

## Findings

iOS 6's QuartzCore ships a **complete, first-class software compositor**.

### Two peer window-server implementations

    CA::WindowServer::Server              base — software path
      ::sw_renderer()            0x32daf078
      ::render_update(...)       0x32daf138 -> CA::OGL::render_display
      ::render_display, ::render_context_list, ::render_context_layer

    CA::WindowServer::EAGLServer : Server GPU path
      ::renderer()               0x32da6964 -> constructs CA::OGL::GLESContext
      ::render_update(...)       0x32da6a78 -> CA::OGL::render_display

`EAGLServer` derives from `Server` (note the `__ZThn216_` non-virtual thunks).
The base class implements a full compositor on top of `sw_renderer()`.

### CA::OGL::SWContext — a real rasterizer, not a stub

`Server::sw_renderer()` at 0x32daf078 allocates 0x1a0 bytes, runs
`CA::OGL::Context::Context()`, then installs a vtable loaded from GOT slot
**0x396fc1e4 -> 0x3970b110 = `__ZTVN2CA3OGL9SWContextE` (+8)**, and wraps it in
`CA::OGL::Renderer`. The standalone factory `sw_new_context` (0x32d75acc) uses the
*same* GOT slot — both produce an `SWContext`.

28 `SWContext` methods present, including:

    ::draw_elements(PrimitiveMode, ...)        0x32d75b7c, 0x32d901b0 (w/ ClipPlane)
    ::set_destination(void*, int, size_t, ...) 0x32d90d6c   <-- renders to raw memory
    ::create_surface / set_surface / finalize_surface / create_null_surface
    ::blur_surface(Surface*, double, ...)      0x32d90a18   software gaussian
    ::bind_square / bind_circle / bind_gaussian
    ::retain_image / bind_image_impl / delete_image / image_surface
    ::clear_region / make_buffer_current(WindowServer::Surface*, bool)
    CA::OGL::SW::prepare_texture(...)          0x32d8d160

`_CARenderSoftwareSetDestination` (0x32d75a9c) is the public C entry point; it
dispatches through context vtable slot +0xb8 into `SWContext::set_destination`.
That signature — raw pointer, rowbytes, format, width/height — is exactly a
"composite into this framebuffer" call.

### Backend selection is caller-side and trivially patchable

`_CARenderOGLNew_(callbacks, a, b, flags)` at 0x32d75948 takes the callbacks table
as its **first argument**, dereferences word 0 to get a factory, and calls it:

    ldr r3, [r0]  /  blx r3  ->  CA::OGL::Renderer(Context&)

The two tables are adjacent single-pointer slots in `__DATA`:

    0x3970a968  kCARenderSoftwareCallbacks -> sw_new_context   (0x32d75acd, thumb)
    0x3970a96c  kCARenderGLESCallbacks     -> gles_new_context (0x32d75b31, thumb)

Nothing in the cache takes the address of either table (the only byte matches are
their own nlist entries in `__LINKEDIT`), and neither backboardd nor SpringBoard
imports them — backboardd goes through `CARenderServerRenderDisplay` and
`CAWindowServer`, so selection happens inside QuartzCore via the Server/EAGLServer
class choice.

**Two independent patch options, both small:**

- *Data patch:* store `0x32d75acd` into `0x3970a96c` (cache file offset
  **0x0970a96c**). One 32-bit write. Every `CARenderOGLNew` consumer asking for
  GLES silently gets `SWContext`.
- *Class patch:* force the window server to instantiate `Server` instead of
  `EAGLServer`, or make `EAGLServer::renderer()` tail-call `Server::sw_renderer()`.

## Consequence for the project

This is a **better** starting position than iOS 14. eShard had to defeat a
hardcoded Metal context; iOS 6 already has two parallel, fully-implemented
compositor classes with a documented switch point. PowerVR SGX535 emulation is
**not** on the critical path.

The GPU risk that dominated the original estimate is retired.

## Still unverified

- Whether `SWContext` is fast enough for an interactive SpringBoard under TCG.
  It is a CPU rasterizer; 640x960 @ 2x is 1.4 MB/frame of compositing.
- Whether backboardd/SpringBoard hit other hardware assumptions (idle sleep,
  backlight) as they did on iOS 14. Expect equivalent small patches.
- iOS 6's IOMobileFramebuffer expectations for the emulated display device.

## Artifacts

    tools/research/      dsc.py, dscsyms.py, localsyms.py, vtable.py, disas.py
