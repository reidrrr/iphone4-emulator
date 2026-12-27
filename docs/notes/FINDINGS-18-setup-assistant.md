# 18 — Setup Assistant on screen; buttons; persistence; the memory wall

The real iOS 6 **Setup Assistant** ("slide to set up", cycling languages) is
drawn by SpringBoard/Setup through QuartzCore's software compositor and the
emulated display pipe.

## What changed

- **Display pipe layers**: layer 1 (+0x5040) composited over layer 0 with
  premultiplied alpha; `0x1038` bits 8/9 enable them.
- **GPIO** (`hw/arm/s5l8930x_gpio.c`): per-pin config/level registers and the
  GPIO interrupt block (+0x800 disable, +0x840 enable, +0x880 W1C status,
  +0xc00 summary), IRQ 116. Buttons are **active low** on pins 0–4 (home, hold,
  vol+, vol−, ring switch); the old stub read 0, i.e. every button held.
  Keyboard via QEMU input: `h`/Home = Home, `p`/End = Sleep/Wake, `+`/`-`
  volume, `m` ring switch. Only pins with an attached device interrupt (the
  PMU's line on pin 13 would otherwise sit asserted).
- **CDMA pause**: CSR bit 2 requests a halt, acked by bit 21; AppleCDMA spins
  on it with interrupts off (froze the whole system).
- **MIPI-DSI status** now derived from Samsung DSIM registers (lane stop/ULPS
  states from escape-mode +0x14, HS-clock-ready from +0x08) — display power
  off/on cycles without panics, and Home wakes the screen.
- **No-idle-sleep assertion** held by the helper (sleep/resume through iBoot
  isn't modelled; a real device with a debugger attached behaves the same).
- **Persistence**: the root filesystem image is mapped into guest DRAM *from
  its file* (`memory_region_init_ram_from_file`, shared), so every write lands
  in `work/state/disk.hfs`. Verified: the second boot skipped first-boot data
  migration, and the system keybag carried over.

## The memory wall

XNU's md driver reaches its disk through the kernel physmap, and this kernel
uses at most 1 GB of physmap (a 1.5 GB DRAM window left jetsam with 34 MB;
placing the disk outside DRAM makes md's physmap address wrap). With the
760 MB root filesystem in RAM, iOS keeps ~250 MB: SpringBoard, Setup and
Phone get memory warnings and jetsam kills SpringBoard every minute or so.

Real flash is therefore on the critical path. Plan: high-level emulation of
the IOP's NAND service (AppleIOPFMI ↔ IOP firmware), so the kernel's own
FTL/LwVM/HFS stack stores the OS on an emulated NAND image.

## IOP facts so far

- Kernel starts it: `iop+0x100 <- 0x10` (stop, ack bit 1), `+0x118 <- 0x86300000`,
  `+0x110 <- 0x40a63000` (firmware image = kernelcache bytes at 0x80a63000),
  `+0x114 <- 0x40000`, `+0x100 <- 1` (run).
- Firmware: "EmbeddedIOP for s5l8930x", iBoot-1537.9.55, classic ARM, linked
  at 0; data at 0x17000 starting with the `ncfg` configuration block
  (heap base/size at +0x98/+0x9c), bss to 0x28068. Message channel size 8.
- `IOPEndpoint`: ring of 64-byte slots; word 0 = message address | owner bit
  (flips per lap); sender rings a doorbell through EmbeddedIOP.
