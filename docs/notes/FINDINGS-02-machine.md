# Spike 02 — S5L8930X machine model, first execution

**Status: iBoot executes. Reaches its own reset path. Not yet printing.**

## What was built

    qemu/src/hw/arm/s5l8930x.c          the machine ("-M iphone4")
    qemu/src/include/hw/arm/s5l8930x.h  memory map, generated from Apple's device tree
    tools/firmware.py                   IMG3 container parse + AES-256-CBC decrypt
    tools/research/devicetree.py        Apple 'dtre' device tree parser
    tools/research/gen_memmap.py        device tree -> C header

QEMU 11.0.0 built from source; machine registers as `iphone4`.

## Boot chain decrypted

All from the published limera1n-era keys (IMG3 DATA tag, AES-256-CBC):

    iBoot.bin          278528 B   iBoot-1537.9.55, platform/s5l8930x/init.c
    LLB.bin            131072 B
    kernelcache.lzss  7413724 B   'complzss' header, not yet decompressed
    DeviceTree.n90ap.bin 71932 B  17 root properties, 15 children

## Load addresses, derived not guessed

Both iBoot and LLB open with a self-relocating stub that reads its target base
from a literal at file offset 0x310:

    iBoot   reloc_base=0x5ff00000  reloc_end=0x5ff43d80  (top of DRAM)
    LLB     reloc_base=0x84000000  reloc_end=0x8401fc40  (SRAM)

## KEY FINDING — the device tree reg values need a 0x80000000 aperture

Children of `arm-io` carry reg values relative to a 0x80000000 SoC aperture, not
absolute physical addresses. iBoot proves it: for a device-tree pmgr reg of
0x3f100000 it touches **0xbf101218**, and for gpio 0x3fa00000 it touches
**0xbfa000a8**. The `arm-io` node's own reg (0xbfc00000) is already offset,
which is the tell.

    physical = 0x80000000 + devicetree_reg

This was invisible until iBoot ran; it is the single most important thing the
first execution taught us. Everything was silently data-aborting before.

## KEY FINDING — the timer at pmgr+0x2000 gates all of platform init

iBoot busy-waits on a free-running 64-bit counter at **0xbf102000** (low word)
/ 0xbf102004 (high) for every delay. With it unimplemented it spun there
**14,369,722 times** in 12 s and never progressed.

Implementing it as a 24 MHz counter off QEMU_CLOCK_VIRTUAL took the trace from
14,369,722 log lines to **84**, and unblocked the whole init sequence.

The watchdog sits immediately above at 0xbf102020 (device tree 0x3f102020).

## How far iBoot gets now

1. Sets up all five exception-mode stacks (svc/irq/fiq/abt/und) at 0x5ff000b0-f0
2. Reads chipid at 0xbf500000 x4, writes 0x80000000 to 0xbf500004
3. Programs PMGR PLLs: writes 0x00ef0000 / 0xfc020408 / 0x027c0011 / 0x01830006
   / 0x012f0006 / 0x00020404 / 0x00020409 to 0xbf101218-0xbf101234, then
   0xbf101200=0 and 0xbf101000=0x3f
4. PMGR power handshake at 0xbf106000 (read, write 1, read)
5. Full GPIO pin muxing — 49 accesses over 0xbfa00048..0xbfa000b0, several
   passes with values 0x210 / 0x080 / 0x230 / 0x390 / 0x01e
6. Watchdog config at 0xbf102020: +0xc=0, +0x4=1, +0x0=0x80000000, +0xc=4, +0x0=0
7. A large memset (64 B/iteration STM loop at 0x5ff34b6c) — BSS/heap clear
8. **Calls platform_reset() at 0x5ff1e2e4**, which arms the watchdog via
   0x5ff09b30 and spins at `b .` (0x5ff1e2f6) waiting for a reset that never
   comes, because the watchdog is still a logging stub.

## Next

iBoot is deliberately rebooting, so something in init failed a check. Ranked
suspects:

1. **chipid at 0xbf500000 returns 0.** iBoot reads it four times before anything
   else. Wrong/zero chip identity is the most likely reason it gives up. Find
   the expected value by disassembling the reader and its comparisons.
2. **AMC / DRAM controller** (0x84100000) is a stub — iBoot may be failing a
   memory sizing or training check.
3. No boot device: the H2FMI NAND controller (0x81200000) is a stub.

The productive loop is now established: run, read the trace, implement the next
register. Reaching UART output is the next visible milestone — the console is
uart0 at **0x82500000**, modelled with QEMU's Samsung-derived exynos4210 UART,
which iBoot has not touched yet.

## Caveat carried forward

SRAM at 0x84000000 collides with the amc-ctl aperture (device tree 0x04000000 +
0x80000000). Irrelevant while we enter directly at iBoot; must be resolved
before booting the real bootrom -> LLB -> iBoot chain.
