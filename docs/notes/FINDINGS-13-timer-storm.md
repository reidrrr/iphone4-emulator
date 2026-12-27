# Spike 13 — the timer was free-running; the kernel is no longer stuck

**A bug in my own timer model was burying the kernel in its own tick. Fixing it
took FIQs from 110,203 to 1,570 over a comparable run, and the kernel now makes
continuous forward progress instead of flatlining at 58% of the trace.**

## Following the loop down to it

The IPI spin from spike 12 decoded, in ARM (the region desyncs in Thumb):

`0x8007cfbc` is **cpu_signal(target, signal, p0, p1)** -- not
`cpu_broadcast_xcall`; the kernelcache symbol table is far too sparse to trust
(4072 symbols for 13 MB, so every name is a nearest-preceding guess):

    mrc  p15, 0, r0, c13, c0, 4   ; TPIDRPRW -> current cpu_data
    ldr  r0, [r0, #0x4d0]
    cmp  r0, r4                   ; target == self?
    cmp  r1, #4                   ; SIGPxcall takes a CAS path
    blx  PE_cpu_signal            ; -> AppleARMPE -> PL192 SOFTINT

It returns success every time, so it was never the loop. Its caller at
`0x80084f10` turned out to be the **interrupt handler's exception-return path**:

    0x80084f24  mrc p15, 0, sl, c2, c0, 0     ; save TTBR0
    0x80084f30  mrc p15, 0, fp, c13, c0, 1    ; save CONTEXTIDR
    0x80084f50  bl  cpu_signal(r8, 1, 0, 0)
    0x80084f54  mrc p15, 0, sb, c13, c0, 4    ; reload TPIDRPRW
    0x80084f78  movs pc, lr                   ; exception return

So every interrupt, on the way out, raised another signal. That is normal
behaviour -- what was abnormal was how *often* interrupts were arriving.

## The measurement that found it

Counting expiries against acknowledgements against delivered FIQs:

    timer expiries    112,001
    ack via ctrl      110,001
    ack via match       6,001     <- deadlines the guest actually programmed
    FIQs delivered    110,203

**~19 expiries per deadline.** The match register at +0x08 is a *relative*
countdown (established in spike 03 from iBoot's behaviour), and my CTRL-write
handler called `rearm()`. So acknowledging the interrupt restarted the same
interval, turning a one-shot countdown into a free-running timer. The kernel
spent essentially all its time in the tick handler.

The fix is one line removed: a CTRL write now acknowledges and can disable, but
only a match write arms the countdown.

## Effect

    FIQs over a 60 s run:   110,203  ->  1,570
    new PCs discovered:     flat after ~58%  ->  still appearing at 90%
    cumulative distinct PCs: 26,007  ->  26,070 and climbing

The kernel is not deadlocked. It is working through driver bring-up and BSD
init, slowly, under TCG.

## Lesson worth keeping

Three spikes were spent hunting a "deadlock" that was really my own device
firing 19 times too often. The tell was available much earlier and cheaply:
**count what the device does against what the guest asked for.** Expiries vs
programmed deadlines would have shown a 19:1 ratio immediately. Symbol-name
reasoning sent me to `cpu_broadcast_xcall` and an imagined phantom second CPU;
counting events found the real thing in one step.

## Current state after a 15-minute run

281 console lines (93 before the fix), and it still ends at:

    CLCD not initied by iBoot, driver will not load

Importantly `AppleCLCD::start_hardware` appears **more than once, at different
object addresses**, with `AppleRGBOUT verify_swap failed` between. So the display
driver fails `start`, gets re-matched, and fails again -- a retry loop. That is
not cosmetic: a driver that never completes start keeps IOKit busy, which is
what would stop the boot from reaching launchd.

So the display is the live blocker, not a side issue.

## Note on locating code inside a kext

Trying to find what the CLCD check tests, the obvious searches all came up
empty: no direct literal references to the message string, and no
movw/movt+add-pc or ldr-literal+add-pc pair resolving to it, in either
instruction mode.

A delta scan (for each 4-byte word in __PRELINK_TEXT, treat it as a pc-relative
offset and see whether the implied add-pc site lands within 4 KB) produced
candidates in AppleCLCD -- but disassembling them shows zeroes.

The mistake is treating a kext as text starting at `_PrelinkExecutableLoadAddr`.
Each prelinked kext is its own Mach-O with its own segments and sections, so
`base + offset` is not a valid way to reach its code. `tools/research/kexts.py` is fine
for *attributing* an address to a kext, which is all it has been used for until
now, but reading code out of one needs its Mach-O header parsed properly.

That is the next piece of tooling to write.

## Addendum — kext Mach-O parsing, and a technique that does not work

`tools/research/kextmacho.py` now parses a prelinked kext as its own Mach-O. For
AppleCLCD that gives the real layout:

    SEG __TEXT   va=0x80731000 vmsize=0x9000
      __TEXT,__text      addr=0x80731be0 size=0x6894
      __TEXT,__stub      addr=0x80738474 size=0x270
      __TEXT,__cstring   addr=0x807386e4 size=0x1877
    SEG __DATA   va=0x8073a000 ...

So code starts at **0x80731be0**, not at the load address -- the first 0xbe0
bytes are the Mach-O header and padding, which is exactly the region the
previous attempt disassembled and found full of zeroes.

The "CLCD not initied by iBoot" string sits at 0x80738ee6, inside __cstring
(0x807386e4 + 0x802), confirming the layout.

**The delta-scan technique does not work here.** Scanning every word in
__PRELINK_TEXT, treating it as a pc-relative offset, and keeping those whose
implied add-pc site lands within 4 KB produces 379 candidates; validating that
the instruction at each site really is `add rN, pc` still leaves 11, and every
one of them resolves somewhere else entirely ('AAPDriver', 'MIEDriver',
0x8073cacc). The filter is too weak to be worth anything -- a 32-bit window with
a 4 KB tolerance matches by chance far too often. Noted so it is not tried again.

Disassembling AppleCLCD's real __text linearly also finds no reference, which
means the message is reached some other way (a table, or code this linear sweep
desynchronises through).

## What the trace says about AppleCLCD

Filtering a 75 s trace to AppleCLCD's real __text range gives **16 PCs, each
executed exactly once, all within 77.1-77.3% of the trace**. That is the kext's
`__mod_init_func` constructors running -- not `start_hardware`, which the
console shows happening later than this window reaches.

So the retry loop seen in the 15-minute run is beyond where a 75 s trace gets.
Catching it needs either a much longer trace or, better, correlating console
output with execution rather than sampling blind.
