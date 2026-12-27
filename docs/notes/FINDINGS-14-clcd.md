# Spike 14 — correlating console output with execution, and the CLCD check

**AppleCLCD now passes its "initied by iBoot" check. Reached code jumped from
26,070 to 36,606 distinct PCs, 10,542 of them new in a single window.**

## The instrument: -dfilter plus interleaved output

Previous spikes sampled execution blind and guessed at which code produced which
console line. QEMU can do the correlation directly, with no code changes:

    -d exec -dfilter 0x80731be0+0x6894        (AppleCLCD's real __text range)

`-dfilter` restricts `-d` output to an address range, cutting a multi-million
line trace to ~21k. And because `-d` goes to stderr while the guest console goes
to stdout, capturing both together interleaves them in issue order:

    Trace 0x807347c8
    + AppleCLCD(0xc7f45000)::start_hardware
    Trace 0x80734800 / 0x80734832 / 0x80734846 ...

That is exactly the missing instrument: what the guest printed, next to what it
was executing. It located the failing check in one run.

A second gift from the log: `cpu_io_recompile: rewound execution of TB to
0x807349b0` marks the instruction as an **MMIO access**, which distinguishes a
hardware register read from an ordinary memory load without any analysis.

## The check itself

    0x807349aa  ldr   r0, [sp, #0x10]
    0x807349ac  ldr   r0, [r0]            ; mapped register base
    0x807349ae  cbz   r0, fail
    0x807349b0  ldr   r0, [r0, #0x60]     ; <- MMIO
    0x807349b6  tst   r0, #0x7ff          ; width  = low 11 bits, must be non-zero
    0x807349c0  ands  r0, #0x07ff0000     ; height = bits 16..26, must be non-zero
    0x807349e4  ldrne r0, [r0, #0x50]
    0x807349e6  tstne r0, #1              ; enable bit
    0x807349ea  bne   ok
    0x807349ec  ...   "CLCD not initied by iBoot, driver will not load"

"Initied by iBoot" means the display controller reports a panel that is already
configured: geometry packed into one register (11 bits each) and an enable bit.
Nothing programmed ours, because we boot the kernel directly.

The machine now presents `clcd` at 0x89000000 and 0x89200000 with

    +0x50 = 1
    +0x60 = (960 << 16) | 640

matching the geometry already advertised in boot_args.Video and /vram/reg.

## Effect

    distinct PCs reached:  26,070  ->  36,606
    new PCs in the 80-90% window:      10,542

The "not initied" message is gone and the driver continues into DisplayPipe.

## Also corrected

`tools/research/kextmacho.py` parses a prelinked kext as its own Mach-O. AppleCLCD's code
begins at **0x80731be0**, not at its load address of 0x80731000 -- the first
0xbe0 bytes are header and padding, which is why an earlier attempt to read its
code found only zeroes. Its __cstring runs from 0x807386e4, which is where the
message lives.

Recorded as a dead end: scanning __PRELINK_TEXT for words that could be
pc-relative offsets to a known string, then filtering to sites within 4 KB,
yields 379 candidates and 11 survive an "is it really add rN, pc" check --
all of them coincidences. A 32-bit window with that tolerance matches by chance
far too often to be useful.

## What it unlocked: the SoC device tree is now enumerated

Registrations went 112 -> **138**, and the character of them changed completely.
Where every earlier registration was an `IOResources` pseudo-nub, the tree is now
real hardware:

    ../arm-io@BFC00000/AppleS5L8930XIO/sgx@5100000/SGXDriver535
    ../arm-io@BFC00000/AppleS5L8930XIO/rgbout@9100000/AppleRGBOUT
    ../arm-io@BFC00000/AppleS5L8930XIO/vxd@5000000/AppleVXD375
    ../arm-io@BFC00000/AppleS5L8930XIO/jpeg@8200000/AppleJPEGDriver
    ../AppleS5L8930XIO/venc@8000000/H3H264VideoEncoderDriver
    ../AppleS5L8930XIO/scaler@9300000/AppleM2ScalerCSCDriver
    ../uart0@2500000/AppleSamsungSerial/iap/IOSerialBSDClient
    ../uart4@2900000/AppleSamsungSerial/gps/AppleEmbeddedGPSControl
    ../uart5@2A00000/AppleSamsungSerial/gas-gauge/IOSerialBSDClient
    IOService:/IOResources/IOCoreSurfaceRoot
    IOService:/IOResources/IONetworkStack

**AppleS5L8930XIO is running.** Spikes 09 and 10 spent a long time establishing
that it never did, and correctly identified it as the keystone -- 46 driver
personalities take `AppleARMIODevice` as their provider, and only this driver
creates those nubs. It is now creating them, and the device tree addresses it
prints (`sgx@5100000`, `rgbout@9100000`, `uart0@2500000`) are exactly the
ones generated from Apple's own device tree back in spike 02.

`SGXDriver535` registering is worth noting against spike 01: the PowerVR driver
does attach. That does not mean the GPU works -- the whole point of spike 01 was
that CoreAnimation has a software path so SGX need not be emulated -- but the
driver binding is a sign the device tree plumbing is right.

Only one registration repeats, so this is not a retry loop.

The machine's CLCD registers are being read back by the real driver:

    clcd2: R 0x060 -> 0x03c00280      (960 << 16 | 640, as programmed)
    clcd2: R 0x050 -> 0x00000001
    clcd2: R 0x018 -> 0x00000000

One number worth flagging: `AppleM2ScalerCSCDriver::start took 59991 ms` -- a
60-second timeout, not a hang. Drivers that wait on hardware we do not model
will each burn their timeout, which is a large part of why boots are slow.

## Current frontier

A 25-minute run ends here:

    AppleCLCD::start_hardware  Registers->virtual = 0xd20bd000
    AppleRGBOUT, fMapper
    DisplayPipe fRegisters virtual = 0xd2a8c000
    AppleRGBOUT::verify_swap_gated failed  mIsDPOut: 0 mDPDriver: 0 fTVOUTDelegate: 0
    AppleM2ScalerCSCDriver: Added framebuffer device: AppleRGBOUT
    clcd2: R 0x060 -> 0x03c00280
    clcd2: R 0x050 -> 0x00000001
    DisplayPipe fRegisters virtual = 0xd2bd7000
    clcd2: R 0x018 -> 0x00000000

Correlating with AppleDisplayPipe's real __text (0x80721f68+0x7c1c) and
AppleRGBOUT's (0x80a118a0+0x31a8) puts the +0x18 read just after
AppleDisplayPipe code at 0x807226c0, with AppleRGBOUT at 0x80a11954 running
next. The surrounding code is AppleDisplayPipe reading device-tree properties
during init -- `display-default-color`, `appleTV-601mode`,
`SCMBuildInfo_AppleDisplayPipe` -- so the register read sits inside one of the
callees rather than in this function directly.

`AppleRGBOUT::verify_swap_gated failed mIsDPOut: 0 mDPDriver: 0` is the clearer
lead: the framebuffer's swap path wants a display-pipe driver reference it does
not have yet.

Next: dfilter on both display kexts *and* widen the clcd probe logging, so the
register the pipe polls can be read off directly the way PMGR's and the IOP's
were.
