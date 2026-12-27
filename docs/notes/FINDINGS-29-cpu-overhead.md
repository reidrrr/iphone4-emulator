# 29 — Emulator overhead under a busy app

Talking Tom (FINDINGS-28) was the test load: it decodes a JPEG per frame into
freshly allocated memory, so it page-faults thousands of times a second and
binds new IOSurfaces constantly. The plan was to make the guest kernel's page
faults cheaper. A host profile (`sample` on QEMU, CPU 0/TCG thread) during
four pokes showed most of the waste was on the emulator's side instead.

Measure: QEMU's CPU time over the same four pokes (the app's animations are
capped at 10 fps, so frame intervals don't move; headroom does).

| change                                   | CPU for 4 pokes | vCPU idle |
|------------------------------------------|-----------------|-----------|
| before                                   | 10.5 s          | ~8%       |
| 4 KB target pages, large-page regions    | 9.2 s           | 25%       |
| GL hypercalls: TLB lookups, batched dirty | 6.6 s           | 49%       |

Boot to the first display swap: about 18.5 s -> 15 s.

## 1. QEMU ran the machine with 1 KB pages

ARM's `TARGET_PAGE_BITS` varies; with nothing asking for more, it stays at
the ARMv5 minimum, 1 KB. The machine now sets `mc->minimum_page_bits = 12`
(ARMv7 has no 1 KB pages). With 1 KB pages:

- every ordinary 4 KB guest page counted as a "large" page, so the TLB's
  large-page region soon covered the whole address space, and every
  single-page invalidate (TLBIMVA: XNU issues one per page it maps or
  unmaps) flushed the whole TLB for that mmu index;
- the same check dropped the ASID contexts set aside (cputlb.c,
  `tlb_ctx_flush_page_locked`), so switching back to a process missed and
  cleared its 256 KB jump cache (`tcg_flush_jmp_cache`, 9% of host time);
- TLB fills covered 1 KB each.

Context switches that missed their set-aside TLB: 26% -> 0.6%.

## 2. Large pages: several regions, not one

QEMU remembers large pages (here 1 MB sections) as one region, grown to
cover each new one. The kernel's sections (0x80000000 up) and any in user
space merged into a region covering everything. `CPUTLBDesc` now keeps
`TLB_LARGE_REGIONS` (4) regions; a new large page goes into one already
holding it, a free one, or the one that grows least.

## 3. GL hypercalls

- `map_pages` (hw/arm/emugl.c) resolved each page of a surface with
  `cpu_get_phys_page_debug`, a full page-table walk, twice, on every
  `texImageIOSurface` and view update: 24% of host time. It now goes
  through the TLB (`probe_access_full`): a hit is a table lookup, and a miss
  fills the TLB (or raises the guest's fault, and the call restarts, as
  before).
- Checking a surface for guest writes cleared the VGA dirty bit page by
  page, and each dirty page walked every TLB entry, current and set aside
  (`tlb_reset_dirty`). `physical_memory_test_and_clear_dirty_pages` clears
  the bits of a list of pages, then makes one pass over the TLBs, matching
  entries against the sorted list (`tlb_reset_dirty_pages`). That pass, and
  `tlb_reset_dirty`, now skip mmu indexes that hold no entries.

## What's left for Talking Tom

The vCPU is idle half of the time during animations. Of the rest: JIT
code, JPEG HLE (5%), `map_pages` still 6% (a 640x960 surface is 600 page
lookups), and the kernel's page faults themselves (see FINDINGS-28).

## Benchmark note

`tools/bench.sh`'s flick figure (about 44 fps) undercounts. `touch.sh
swipe` holds the finger still for 50 ms before lifting, and no frames change
then; frame intervals after the lift are 16–17 ms. The vCPU is 76% idle
through the flicks.

## Fixed along the way

- **Garbage icons after a game** (`surf_remap`, hw/arm/emugl.c). A
  texture bound to an IOSurface keeps the physical pages found at bind
  time. Under memory pressure (a minute of Flappy Bird), the kernel can
  empty purgeable memory behind Core Animation's images and reuse the
  pages. Their new owner's writes then made the texture look dirty, and
  it was re-uploaded from someone else's data. Before re-uploading, the
  surface's pages are now looked up again (TLB, without faulting) when the
  binding process is running. Not seen to trigger in testing since, so
  unverified.
- **Stuttering sound on Bluetooth headphones** (audio/coreaudio.m). QEMU asks
  the output device for the voice's rate (44.1 kHz). AirPods run only at
  48 kHz, and the request fails silently, so audio played 9% fast and the
  I2S jitter buffer ran dry about every 0.5 s (`I2S_DEBUG=1`: 55
  underruns, fill falling steadily). The voice now runs at the device's
  nominal rate (QEMU resamples), and follows it when the default output
  changes. After: 0 underruns.
- **Horizontal black lines for a frame** (`s5l8930x_fb_draw`). The window
  (ui/cocoa.m `drawRect`) reads the display surface on the AppKit thread
  without the BQL, and each row was cleared to black and then composed in
  place. Rows are now composed aside and copied in whole.
