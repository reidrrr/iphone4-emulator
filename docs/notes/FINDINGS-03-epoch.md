# Spike 03 — the panic, and what it unblocked

**iBoot now completes hardware init, configures its 115200 8N1 console, and
reaches its task scheduler. It deadlocks there waiting for interrupts.**

## Root cause of the reboot loop

Spike 02 left iBoot calling platform_reset(). Tracing the path into it
(`-d exec`, 2617 trace entries) gave the caller chain:

    ... -> 0x5ff1e6f0 -> 0x5ff1e2e4 (reset) -> 0x5ff09b30 (arm watchdog) -> b .

The caller at 0x5ff1e6c0 is a panic printer: it loads three string literals and
calls 0x5ff344cc (puts) between them. Resolving the literals:

    0x5ff1e70c -> 0x5ff3c490 -> "panic: "
    0x5ff1e710 -> 0x5ff3c498 -> ": "
    0x5ff1e708 -> 0x5ff37f0a -> "\n"

and the registers live at the spin point gave the payload:

    R04 -> 0x5ff3c45d -> "miu_init"
    R05 -> 0x5ff3c466 -> "miu_init: Epoch Mismatch\n"

## The check, decoded

The only literal-pool references to those two strings are at 0x5ff1ddf0 /
0x5ff1ddf4, which sit right after the checking code:

    0x5ff1ddb6  movw r0, #0x6000
    0x5ff1ddbc  movt r0, #0xbf10        ; r0 = 0xbf106000
    0x5ff1ddc0  ldr  r4, [r0]
    0x5ff1ddc2  bl   #0x5ff25ee0        ; expected epoch
    0x5ff1ddc6  cmp.w r0, r4, lsr #24   ; vs bits [31:24]
    0x5ff1ddca  itttt eq                ; on match: poke arm-io at 0xbfc00000
    ...
    0x5ff1ddec  b.w  #0x5ff1e640        ; else panic

with the expected value being:

    0x5ff25ee0:  bl 0x5ff1dbec ; cmp r0, #2 ; movlo r0, #2   -> max(raw, 2)
    0x5ff1dbec:  ldr r0, [0xbf500000] ; ubfx r0, r0, #9, #7  -> chipid[15:9]

So: **0xbf106000[31:24] must equal max(chipid[15:9], 2)**. Both registers were
unimplemented stubs returning 0, so it compared 0 against 2 and panicked.

## Fix

Two small devices in the machine model:

- **chipid at 0xbf500000** — read-only fuse block, bits [15:9] = epoch = 2.
- **security at 0xbf106000** — bits [31:24] return the fused epoch; writes only
  store the low 24 bits. This matters: iBoot writes 1 to the low bits *before*
  the check, and a naively RAM-backed register would clobber the epoch byte and
  panic anyway.

## What that unblocked

    before: 84 device accesses, then panic + reset spin
    after:  ~440 device accesses, no panic

iBoot now proceeds to:

- program the interrupt controller, including **32 vector-address registers at
  VIC+0x100..0x17c and VIC+0x24** — PL190 rejects the ones above 0x13c
  ("pl190_write: Bad offset 140".."17c", and 24). This confirms the device
  tree's "vic,pl192": it is a PL192, not a PL190.
- initialise **all seven UARTs** (uart1-6 stubs, 15-16 accesses each)
- initialise **i2c0** (PMU, Dialog D1815) and **i2c2** (accelerometer)
- 137 further GPIO accesses and 116 PMGR accesses
- **configure the console**: ULCON=0x3, UBRDIV=0xc -> 115200 baud, 8N1, then
  UFCON FIFO reset + enable, then UCON=0x5c85 which enables UART interrupts
- enter its **task scheduler** — sampled PC 0x5ff1ed98 with R02 pointing at a
  structure whose magic is 'ksat' ("task"), and R12 = 0xbf102000 (the timer)

## Current blocker: interrupts

No UTXH write ever happens, so nothing is printed. A 45 s run produces exactly
the same access counts as a 15 s run — it is genuinely idle, not slow.

iBoot set the UART to interrupt-driven mode and handed control to the
scheduler; with no working interrupt controller and no timer interrupt source,
nothing wakes it. That is the whole remaining gap to console output.

Next, in order:

1. **PL192 VIC.** Either extend hw/intc/pl190.c or write a proper PL192 —
    32 vectored interrupts, VICSWPRIORITYMASK at 0x24, VICVECTADDR0..31 at
    0x100..0x17c. The device tree gives the window: 0xbf200000, size 0x40000.
2. **Wire the timer's interrupt** to the VIC so the scheduler gets a tick. The
    counter at 0xbf102000 is already modelled; it currently has no IRQ output.
3. Re-run. Console output is the expected next visible milestone.
