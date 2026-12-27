# 25 — Performance: where the frames went

> The host versions of Apple's routines described here (`hle_ca.c`) are not in
> this repository, because they follow Apple's code step by step. The emulator
> runs the originals instead.

Animations felt like 15–20 fps. They now run at a 60 Hz cadence through most
of a home-screen page flick. Three problems stacked up:

1. The window sampled the framebuffer on a 30 ms timer.
2. Core Animation's software rasteriser ran instruction by instruction in
   TCG.
3. Host timer latency stretched the 60 Hz vblank to about 51 Hz.

## Measuring

- `FPS_DEBUG=1`: per second, completed swaps (`fps:`), plus window refreshes,
  frames that changed, and time spent drawing (`fb:`).
- `FPS_TRACE=1`: one `fbchg <ms>` line per changed frame. Frame intervals are
  the useful measure: medians over repeated flicks, not single runs.
  Anything touch-driven is capped by how fast `touch.sh` can feed input
  (about 40 moves a second).
- `HLE_DEBUG=1`: calls and pixels per second for each native routine.
- `TIMER_DEBUG=1`: kernel timer expiries per second.
- `contrib/plugins/guestprof.c`: instructions executed per translation block.
  `touch DIR/reset`, do something, then `touch DIR/dump`. A thread polls the
  flags; a busy vCPU is never idle, so polling from the idle callback missed
  them. `tools/research/gprof.py PROF SLIDE` groups the result by image and function.
- iOS 6 slides the dyld shared cache by whole pages every boot, so cache
  addresses need the slide. Read guest code at a hot address and search the
  cache for the bytes to find it.
- `qom-set /machine hle false|true` switches the native routines at run
  time for same-boot A/B tests. Translated code is flushed on each switch,
  so the first run after one is slow.

## 1. Display refresh

The UI timer sampled the framebuffer every 30 ms (33 Hz). Guest frames now
reach the display as each swap completes. The timer still draws changes made
without a swap (the boot screen).

## 2. The software rasteriser

There is no SGX model, so iOS composites on the CPU. During a home-screen
drag, 98% of guest instructions were in QuartzCore's `CA::OGL::SW`. Nine
routines now run as host code (`target/arm/tcg/hle_ca.c`):

- Texture span samplers `image_sampler<ARGB8|XRGB8, …>`, nearest and bilinear.
- `Blend::Mode<Sover>::blend`.
- `tex_multiply_color`.
- Three interpolant loops inside `scan_convert_thread`, entered at the loop
  head and left at the loop exit with every register, flag and D register
  as the loop leaves it.

How it works:

- **Matching.** When the translator starts a user-mode Thumb block at an
  address whose low 12 bits match a routine, it checks the whole routine
  (FNV-1a hash of its body). It then emits a helper call and a return to LR,
  or a jump to the loop exit. Only these exact 10B329 routines are replaced.
- **Exact results.** The C repeats the original arithmetic step for step,
  including packed `uxtb16` lanes and their borrows. The NEON float loops use
  QEMU's own softfloat with the standard FPSCR status (flush to zero, default
  NaN), exactly as the emulated instructions would.
- **Guest memory.** Access goes through the TLB with one cached host page per
  data stream, in page-sized runs. A fault is raised from the hook address
  and the routine runs again after it is handled. Routines that update memory
  in place (the blend, `tex_multiply_color`, the loops) fault in every page
  first, so a rerun never applies work twice.
- **Tests.**
  - A test runs Apple's original functions from the cache under Unicorn
    against the C on random inputs, including out-of-range coordinates:
    all identical. A deliberately wrong variant fails the test.
  - Same-boot screenshots with the routines on and off are pixel-identical
    wherever the same screen was captured.

Result: for the same drag, guest instructions fell from 35.5 G to under 5 G.
The median flick went from 24 to about 36 fps. That was less than the drop
in work suggested, which led to the third problem.

## 3. Timer cadence

In steady animation, frames came every 19–20 ms, not 16.7. The vblank timer
re-armed itself as "now + 16.7 ms" from inside its own callback. Host timer
latency (macOS timer coalescing, millisecond poll timeouts) added a few ms
per frame, so 60 Hz ran at about 51 Hz. Core Animation's display link
followed it. The vblank now steps from its previous deadline. The touch
controller's 60 Hz report timer had the same drift and got the same fix.
Page flicks now run at a steady 16–17 ms per frame. In the ease-out tail,
positions snap to whole pixels, so identical frames repeat (33 ms steps).

## Also

- macOS: the vCPU thread asks for `QOS_CLASS_USER_INTERACTIVE`, and the Cocoa
  UI holds a latency-critical activity (no App Nap). Before this, runs varied
  wildly depending on whether the window was in the background.
- An experiment that completed display FIFO transactions at the kick instead
  of at the next vblank made things much worse (AppleDisplayPipe expects the
  vblank). Reverted.
- The lock screen's "slide to unlock" shimmer updates at about 14 fps with
  the vCPU mostly idle. That comes from how the animation is paced, not from
  CPU time.

## Scrolling in apps: pattern backgrounds

Scrolling in Settings ran at about 3 fps with the vCPU saturated. (A first
measurement wrongly came from Spotlight's keyboard: `touch.sh springboard`
couldn't recognise the home screen after the wallpaper changed. The
classifier now looks for the page indicator's white dot, whatever the
wallpaper.)

The grouped-table background is a pinstripe *pattern*, and
`CA::OGL::fill_pattern_rect` has no repeat-texture path in the software
renderer. So it emits one quad per 16×2-pixel tile over the whole pattern
rectangle, about 260,000 tiles per frame for a tall table. `emit_quad` →
`emit_quad_translate` then rejects all but a screenful against the render
bounds.

Two more hooks, both *conditional*: the helper decides at run time, and when
it declines, the original code runs from the hook address.

- `emit_quad`: repeats `emit_quad_translate`'s rejection test (rect plus
  translation rounded to float, empty or outside the integer bounds) and
  returns early. The dispatch conditions are checked as well (translation-only
  transform, bounds-test flag, texture-coordinate arguments). The VFP
  arithmetic uses the FPSCR status in the original order.
- `fill_pattern_rect`'s tile loop: walks a row natively, skipping every tile
  the fill-rectangle test or `emit_quad` would reject, and hands the first
  drawn tile back at the loop test, or resumes at the loop exit. The y half
  of both tests is constant per row, so off-screen rows cost only the x
  steps. Host doubles are exact here: the fast path requires round-to-nearest,
  finite and moderate operands, and the inexact flag already set (nothing else
  can be raised).

Signature hashes must not cross into a page that may not be mapped yet at
translation time. The debugger read fails, and the hook is then silently
never installed.

Settings scrolling: 3.3 → about 6 fps, pixel-identical. What remains is the
~15,500 visible tiles per frame (a full screen of 16×2 quads). Each goes
through `clip_primitives`, `draw_polygon`, `scan_convert(_thread)`,
`scanline` and `sample_texture`: about 6,000 guest instructions per 32-pixel
tile. The next step is a native fast path in the rasteriser itself
(`draw_polygon`) for the common case: axis-aligned, integer-aligned, 1:1
textured quads.

## Still open

- The first frames of a gesture (touch up → animation start) can take
  60–100 ms.
- Scrolling inside apps (Settings) was slower than the home screen before
  these fixes and hasn't been re-measured with a benchmark that doesn't
  depend on input.
- More `CA::OGL::SW` routines show up in other scenes (`scanline`,
  `sample_texture`, other blend modes and formats). Profile a scene, add its
  hot leaf functions, and extend the test.
