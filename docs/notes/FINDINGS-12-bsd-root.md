# Spike 12 — BSD root mounts; the ramdisk boots

**`BSD root: md0, major 3, minor 0`.** XNU mounted the restore ramdisk as its
root filesystem. Distinct code reached went from 14,610 PCs to **26,007**.

## Two fixes, both found by instrumenting rather than reasoning

Added a reusable bring-up device (`S5L8930XProbe`): storage plus capped logging.
Point it at an unmodelled peripheral, run, and read which register the guest
polls instead of guessing the layout.

**PMGR gate handshake.** Reads-as-zero made clock and power gates inconsistent
(`"Power gate 0x69 enabled before clock was enabled"`); plain RAM was worse, the
serial driver span forever on `pmgr+0x1024`. The log showed the shape: gate
registers carry the requested state in bits [3:0] and the actual state in
bits [7:4] and the driver waits for them to agree. Mirroring the request nibble
into the status nibble on write completes it.

**IOP / ARM7M stop.** `AppleARM7M` panicked "ARM7M not stopped for some reason".
Probing `iop` showed exactly two accesses -- write 0x10 to +0x100, read it back
-- and the driver's own code gives the contract:

    0x805f57d4  str.w r1, [r0, #0x100]   ; r1 = 0x10, stop request
    0x805f57da  ldr.w r0, [r0, #0x100]
    0x805f57de  tst.w r0, #2             ; bit 1 must say "stopped"
    0x805f57e2  bne   ...                ; else panic

There is no ARM7M to run, so the write now sets bit 1 to acknowledge the stop.

## How far it gets

    AppleSamsungSerial: uart0 at 0x82500000, uart4, uart5
    AppleS5L8920XI2CController::start: i2c0 / i2c2
    AppleS5L8930XUSBPhy::start: hsic disabled
    AppleSamsungDPTXControllerS5L8930X::handleStart: 0x84900000 physical
    AppleIOPFMI::newDeviceWithRegistryEntry: Chip ID 00 00 ... on FMI0:CE0..CE15, FMI1:CE0..CE15
    AppleARMPE::getGMTTimeOfDay can not provide time of day RTC did not show up
    BSD root: md0, major 3, minor 0
    com.apple.AppleFSCompressionTypeZlib kmod start
    AppleMobileFileIntegrity::start: built Mar  9 2013
    L2TP domain init / PPTP domain init
    AppleCLCD::start_hardware   Registers->virtual = 0xd2025000
    AppleRGBOUT, DisplayPipe fRegisters
    AppleM2ScalerCSCHal::mapRegisterMemory: Scaler 0 physical 0x89300000
    CLCD not initied by iBoot, driver will not load

`AppleIOPFMI` scanning all 32 chip-enables and getting all-zero IDs is the NAND
controller behaving exactly as expected against a stub -- harmless here because
root came from the ramdisk instead.

## The framebuffer

`boot_args.Video` was left zeroed, so it now carries the vram base, 640x960x32
and rowBytes matching `/vram/reg`. That alone does not satisfy AppleCLCD, which
still reports "not initied by iBoot" -- it is checking something beyond the
boot_args geometry, most likely CLCD registers iBoot would have programmed.

## Current blocker: an unacknowledged IPI

Progress stops at ~58% of the trace (new PCs: 26,007 then flat). Aggregating the
late region by function:

    626528  AppleARMPlatform          556851  OSMetaClassBase::safeMetaCast
    626459  AppleARMPL192VIC          355023  ml_set_interrupts_enabled
    562261  lck_rw_done               278427  cpu_broadcast_xcall
                                      208818  PE_cpu_signal

AppleARMPL192VIC is running hard -- note it never ran at all before this spike.
Logging the VIC's software-interrupt registers shows the mechanism:

    pl192: SOFTINT |= 0x1 (enable 0x280049 sel 0x40)    <- repeatedly
    pl192: SOFTINTCLEAR 0x1                             <- exactly once, at the start

So the kernel raises software interrupt line 0 as an IPI via `PE_cpu_signal`,
and it is never cleared again. `sel = 0x40` means only line 6 (the timer) is
routed to FIQ, so line 0 is an IRQ -- and 1099 IRQs are delivered against
138,336 FIQs, so IRQs work but this one is not being completed.

## The IPI loop, traced properly

The VIC is not at fault. Logging dispatch and EOI shows the full handshake
working:

    pl192: SOFTINT |= 0x1        (xN)
    pl192: dispatch line 0 vec 0x80000000 (raw 0x1 en 0x280049)
    pl192: SOFTINTCLEAR 0x1
    pl192: EOI (was serving 0)

Delivery, handling, clear and end-of-interrupt all happen. (Incidentally XNU
writes `0x80000000 | line` into VECTADDR, where iBoot wrote the bare line
number -- both work, since the VIC just hands back what was stored.)

Sampling every VIC access shows the traffic is almost entirely **writes to
SOFTINT (+0x018)** -- 20,000+ of them against a single-digit number of reads.
So the kernel is signalling far more often than anything needs handling.

Walking back from the hot PCs gives the call chain, and it is unambiguous:

    _cpu_broadcast_xcall+0x244
      _PE_cpu_signal
        safeMetaCast  ->  AppleARMPlatform+0x1f2c  (x3)
          AppleARMPlatform+0x23e4 -> +0x2400 -> +0x19fec -> +0x2404 -> +0x28ac
            AppleARMPL192VIC+0x9c4   -> SOFTINT write

`cpu_broadcast_xcall` itself is the loop: four PCs (+0x1d0, +0x23c, +0x244,
+0x268) each execute ~34,810 times in the last 5% of the trace, with
`ml_set_interrupts_enabled` called twice per pass.

That function signals every CPU **other than the one it is running on** and then
waits. On a single-core A4 it should signal nobody. So either XNU has a second
cpu_data entry registered, or its "is this me?" check is failing -- which on ARM
compares against `getCpuDatap()`, read from CP15 c13/c0/4 (TPIDRPRW). A wrong
value there would make the current CPU fail to recognise itself and signal
itself forever, which matches the observed behaviour exactly.

Worth noting the kernelcache symbol table is sparse (4072 symbols for 13 MB), so
names like `_lck_rw_done+0x3368` are nearest-preceding-symbol guesses and mean
little. `_cpu_broadcast_xcall` and `_PE_cpu_signal` are trustworthy here only
because the call chain between them is self-consistent.

## The loop, decoded

Disassembling in ARM (the region desyncs in Thumb) identifies both halves.

`0x8007cfbc` is **cpu_signal(target, signal, p0, p1)**, not cpu_broadcast_xcall
-- the symbol table is too sparse to trust:

    mrc  p15, 0, r0, c13, c0, 4   ; TPIDRPRW -> current cpu_data
    ldr  r0, [r0, #0x4d0]
    cmp  r0, r4                   ; target == self?
    ...
    cmp  r1, #4                   ; SIGPxcall takes the CAS path
    ...
    ldr  r1, [r4, #0x2c]          ; target->cpu_id
    blx  PE_cpu_signal            ; -> AppleARMPE -> PL192 SOFTINT

It returns success every time; it is not the loop.

Its caller at `0x80084f10` is the **interrupt handler's exception-return path**:

    0x80084f24  mrc p15, 0, sl, c2, c0, 0     ; save TTBR0
    0x80084f2c  mcr p15, 0, r3, c2, c0, 0     ; install kernel TTBR0
    0x80084f30  mrc p15, 0, fp, c13, c0, 1    ; save CONTEXTIDR
    0x80084f50  bl  cpu_signal(r8, 1, 0, 0)   ; signal 1 -- decrementer/AST
    0x80084f54  mrc p15, 0, sb, c13, c0, 4    ; reload TPIDRPRW
    0x80084f78  movs pc, lr                   ; exception return

So **every FIQ, on its way out, raises a signal**, which becomes an IRQ, which
is handled, which returns... and nothing advances. 55,691 cpu_signal calls in
the last 8% of the trace, with `0xffff001c` (the FIQ vector) inside the cycle.

Two things worth measuring next, in order:

- **The FIQ rate looks wrong.** 138,336 FIQs in a ~120 s run against a ~10 ms
  tick (match values around 0x39678 = 9.8 ms at 24 MHz) should be roughly
  12,000. Eleven times too many suggests the timer line is not being cleared on
  every path -- the machine only treats a CTRL write with bit 1, or a match
  write, as an acknowledge, and XNU also writes CTRL=1 with bit 1 clear.
- **Then** whether the AST is ever serviced, i.e. whether the kernel has a
  runnable thread to switch to at all.

## Next

1. Check TPIDRPRW handling: dump what `getCpuDatap()` returns versus
   `CpuDataEntries[0]`. If the self-check is failing, that is a CPU-model issue,
   not a device one.
2. Otherwise find where a second cpu_data entry is registered -- the device tree
   has exactly one `cpu0`, so something else is telling XNU there are more.
3. AppleCLCD's "not initied by iBoot" check, once the IPI is resolved.
   boot_args.Video is now populated (vram base, 640x960x32, matching
   /vram/reg) and it is still not satisfied, so the check reads something else.
