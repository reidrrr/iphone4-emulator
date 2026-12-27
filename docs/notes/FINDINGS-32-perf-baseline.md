# 32 — Where time goes now: suite baseline and profiles

The test suite (not included here; a throwaway clone of work/state/nand.img, headless, about 3
minutes) measures boot and four scenes: frames the display actually
changed, QEMU CPU time (one core = 100%), crashes. Runs agree within about
5% (flicks 10%). Baseline, 2026-09-30:

| scene  | fps  | QEMU CPU |
|--------|------|----------|
| boot   | 17 s | —        |
| flick  | 18   | 29%      |
| flappy | 38   | 51%      |
| tom    | 9    | 46%      |
| sonic  | 28.5 | 52%      |

Apps are opened by name through Spotlight, which keeps its last query:
clear it (the field's x) before typing. tools/screen.py's home screen check
now works with any number of pages.

## Flappy Bird: paced, not CPU-bound

- `sample` during its title screen: the vCPU thread spends 69% of its
  time halted (WFI, `mttcg_cpu_thread_fn` waiting for an interrupt).
- Frame intervals are multiples of the 60 Hz vblank: 16.7 ms (92 frames),
  33 ms (62), 50 ms (37). The screen changes on 2 of every 3 vblanks.
- `KICK_TRACE=1` puts the vCPU's busy time per vblank at 2-12 ms of 16.7.

So frames miss vblanks with CPU to spare. The latency is in the handoffs:
app tick, app draw and present, backboardd compose, swap FIFO kick, and
completion at the next vblank. Not yet broken down.

## Sonic Dash (Unity): CPU-bound

The vCPU runs 76% of the time; 8 ms per vblank on average, 16 at most.
Among samples outside waits:

- ~14%: indirect-branch lookups (`helper_lookup_tb_ptr` 237,
  `qht_lookup_custom` 85, `arm_get_tb_cpu_state` 74, `curr_cflags` 26).
  `qht_lookup` means the per-CPU jump cache misses: a large code
  footprint (Mono, a 12 MB binary) against a 4096-entry cache.
- ~10%: software floating point (`float32_mul`/`add`, `parts64_*`,
  `soft_f32_*`, `helper_gvec_f*`, `fp_exception_el`). In Flappy Bird it
  is ~16% of the vCPU's busy time.
- small: BQL contention (`__psynch_mutexwait` 85), softmmu slow paths
  (~50).

## Tried: a 4x jump cache (no gain, reverted)

`TB_JMP_CACHE_BITS` 14 -> 16 (65536 entries, 512 page groups), three
suite runs: flappy 38.5 fps / 51%, tom 8.3 / 44%, sonic 28.1 / 52%, the
same as the baseline within noise. Sonic is not CPU-bound at the frame
level either: about 8 ms of vCPU work per vblank, and a steady 2 vblanks
per frame. So pacing, not execution speed, sets both games' frame rates
now. Back to 14.

## Frame pacing: where Flappy Bird's frames go

`PACE_TRACE=1` logs the pipeline with host timestamps:

- each vblank: how late the timer fired, vCPU busy time, GL time per
  context (c1 backboardd, c2 the app), flush time, a pending swap;
- flushes, presents and FIFO kicks as they happen;
- how long after the tick the guest's interrupt filter read the status
  (`irq read`), and how long the swap's frame took to draw.

helpers/linkprobe.c, injected as `inject-<process>.dylib`, logs a display
link of the process's own.

What they showed, in order:

- **GL and flushes are cheap:** 0.1-0.5 ms a frame. The GPU isn't it.
- **Every vblank reaches the app.** The probe's display link fires on each
  one, and the app issues GL work (c2) on each one: it renders about 60
  frames a second.
- **Not buffers.** Completing swaps at the kick (it was "SWAP_NOW") didn't
  change the 2-of-3 pattern. FINDINGS-25 had already found it harmful.
  Removed.
- **Not timestamps.** Display link timestamps jittered by +-2 ms RMS, but
  Flappy Bird's frame function (`drawView:` at 0xb220 in `flap` 1.2, its
  update at 0xdba0) steps a fixed 0.015 s a frame and never reads them.
- **Interrupt latency: found and fixed, no gain, reverted.** The vblank
  tick draws the new frame (GPU readback plus 640x960 rows, 0.3-1.7 ms)
  under the BQL before raising the interrupt, and the guest's handler
  needs the BQL. Raising the interrupt first and drawing without the BQL
  cut the latency from 0.94 ms (median) to 0.13 ms, and the timestamp
  jitter from 1.9 to 1.1 ms. But over four suite runs Flappy stayed at
  38.5 fps, QEMU used about 7 points more CPU, and one run fell to 28.6.
  Reverted.
- **What's left: a race inside Core Animation** (that was the conclusion
  here; wrong: the frames were dropped by our own present path, see "The
  fix" below). The app presents and
  backboardd composites both about 1-2 ms after the same vblank. When the
  composite comes first, the app's frame waits a vblank; when two
  presents land between composites, one is never shown. The display
  changes on 2 of 3 vblanks although the app draws on all of them. A real
  phone runs the same order with microsecond latencies, so the app
  presents well before the next composite. Changing that means changing
  how the guest schedules backboardd against apps (or when it composites),
  not the emulator's speed.

Sonic Dash's 28.5 fps is Unity 4's default 30 fps target on iOS, not a
limit of ours.

## The fix: games at 60 fps (frame pacing)

The 2-of-3 pattern was ours, not iOS's. helpers/emugl.c's
`gliPresentViewES` hands the frame to Core Animation (CA) and begins the
next buffer on a queue of its own: waiting in `begin_iosurface` on the
app's thread stalled launches (FINDINGS-27). If the app presented again
before CA had handed a buffer back, **the frame was dropped**.

CA hands a buffer back when the render server composites a newer frame,
and both happen just after each vblank, in either order. `PACE_TRACE`
showed Flappy Bird drawing on every vblank (GL work in c2 each time) and a
third of its presents finding no buffer.

What it took, in order:

1. **Waiting for the buffer** (bounded, once the layer was live) stopped
   the drops but locked a game at 60 or 40 fps for the whole session. With
   `EMU_Q_PACING=2` statistics, two runs of four at 60, two at 40, with
   almost every present waiting. It depended on which side ran first.
2. **Keeping the frame** ("mailbox" presentation). With no buffer free,
   `EMU_GL_STASH` makes the host blit the frame into a spare texture and
   the app goes on. `next_buffer` presents the copy into the buffer when it
   comes (`EMU_GL_PRESENT` with a1 set) and begins another. A newer present
   replaces a kept copy. 60 fps in 8 runs of 9. In the ninth, a third of
   the kept frames were replaced before they could be shown:
   - CA's queue for an EAGL layer has capacity 3: `CAImageQueueCreate(0, 0, 3)`,
     QuartzCore 0x32d172e8, inside the function that makes CAEAGLLayer's
     native window (version 3, six callbacks).
   - The server keeps two of the three: the one on screen, and the one it
     has finished with until the next swap lands. The app gets one.
   - When the kept frame waits on that buffer, the server's next composite
     has nothing new (`fl 0` vblanks) and the buffer only comes back a
     vblank later.
3. **A fourth buffer.** libemugl patches that immediate to 4 when it
   loads into a process: `vm_protect` with `VM_PROT_COPY`, one byte,
   `sys_icache_invalidate`. It does so only if the 24 bytes around it are
   exactly as disassembled; otherwise it logs and leaves capacity at 3.
   With four, a buffer is free at nearly every present: 2095 presented
   directly, about 5 kept, 60 fps in five runs of five.

Both mechanisms stay: the kept frame covers the rare present that still
finds no buffer. Before the layer is first shown (launch), frames are still
dropped at once, as before. With zero-copy off there is no stash, and the
old drop applies. `EMUGL_PACING=0` on the host turns all of it off (no
patch, no stash). `PACE_TRACE=1` adds per-view statistics to the guest log.

| scene  | before | after |
|--------|--------|-------|
| flappy | 38 fps / 51% CPU | 58.4 fps / 30-47% CPU |
| Angry Birds, Minecraft, Cut the Rope, Sky Burger | 37-39 fps | 56-58 fps |
| tom, sonic, flick, boot | unchanged | unchanged |

(Bad Piggies' menu varies between about 36 and 58 fps either way;
repeated samples: 48 fps average before, 55 after.)
