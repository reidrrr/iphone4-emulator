# Spike 15 — not stuck, slow

An important correction to how the last few spikes were framed.

## The CLCD read was not a poll

The console ends on `clcd2: R 0x018 -> 0x00000000`, which looked like the
familiar shape -- a status register returning zero that a driver spins on, the
same as PMGR's gate handshake and the IOP's stop bit.

Widening the probe to log the first 200 accesses and then every 5000th shows
the whole story in three lines:

    clcd2: R 0x060 -> 0x03c00280   [#0]
    clcd2: R 0x050 -> 0x00000001   [#1]
    clcd2: R 0x018 -> 0x00000000   [#2]

**Three accesses, each exactly once.** Nothing polls CLCD. It is simply the last
thing that happens to print.

## The kernel is still advancing

New-PCs-per-window over a 150 s trace:

       0%   new 6671    50%   new 3684
      10%   new  336    60%   new 2700
      20%   new 2281    70%   new 1264
      30%   new 5752    80%   new 9448
      40%   new 2201    90%   new 2231

Still discovering thousands of previously-unseen basic blocks in the last
window, where a genuine stall flatlines to zero (spikes 08 and 12 both showed
that signature clearly). Cumulative 36,568 distinct PCs.

Late-window hot code confirms it is doing real work:

    141,186  AppleARMPlatform
     44,707  AppleS5L8930X          <- the SoC driver, running
     22,644  com.apple.IMGSGX535    <- the PowerVR SGX535 driver, running
     31,808  thread_wakeup_prim
     27,287  processor_exit

## Why it is slow

`AppleM2ScalerCSCDriver::start took 59991 ms` -- a 60-second timeout, not a
hang. Every driver that waits on hardware the machine does not model burns its
full timeout before giving up, and there are many such drivers. Stacked on TCG's
translation overhead, boots are measured in tens of minutes.

That reframes what "stuck" has meant in several earlier spikes, and it means
long runs are a legitimate measurement, not a way of avoiding a diagnosis. The
distinguishing test is cheap and should be run first every time: **new PCs per
window.** Flat means stalled; non-zero means slow.

## Correction: it is stalled after all

The "slow, not stuck" conclusion above was drawn from a **150-second** trace, and
does not survive contact with longer runs.

- A **50-minute** run ends on exactly the same three CLCD reads, with no console
  output after them.
- A run with `sgx`, `venc`, `vxd`, `jpeg`, `isp`, `scaler`, `tv-out`,
  `displayport` and `mipi-dsim` all disabled -- removing nine drivers that each
  burn a 60-second timeout -- **ends at the same place**. The scaler messages
  vanish from the log, confirming the nodes really were disabled, and the
  endpoint does not move.

So timeouts explain why boots are slow, but they are not what stops this one.
The display pipe genuinely blocks.

The lesson is about measurement windows, not about the system: new-PCs-per-window
is the right test, but a window that covers 150 s of a 3000 s boot answers a
different question than the one being asked.

## tools/research/progress.py does not work for long runs

The streaming version throttles the thing it measures. QEMU emits `-d exec`
faster than Python can consume it, so the reader becomes the bottleneck, the
guest slows to the reader's pace, and "new PCs in the last 45 s of wall clock"
stops corresponding to any particular point in the boot. It produced one row in
several minutes.

For long runs the console is the honest signal. For bounded questions,
`-dfilter` narrowed to one kext keeps the volume manageable and is what the
CLCD fix was found with.

## Next

The display pipe. The clearest handle is

    AppleRGBOUT::verify_swap_gated failed mIsDPOut: 0 mDPDriver: 0 fTVOUTDelegate: 0

whose format string lives at 0x80a15731 in AppleRGBOUT's __cstring. Linear
disassembly of that kext's __text finds no reference to it (the sweep
desynchronises), so the route is the same correlation that worked for CLCD:
`-dfilter 0x80a118a0+0x31a8` and read which PCs precede the message.
