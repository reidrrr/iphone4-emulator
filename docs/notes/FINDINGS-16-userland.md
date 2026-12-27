# 16 — Userland: launchd, restored, and the first frame

The boot now reaches launchd on the restore ramdisk, runs `restored_external`,
and the emulated display pipe scans out its UI (the restore spinner). Each
blocker below was found by *instrumenting*, not inferring — see "Tools".

## Chain of blockers, in the order they fell

| # | Symptom | Cause | Fix |
|---|---------|-------|-----|
| 1 | CPU idle in WFI after CLCD enables IRQ 42 | CLCD waits for a vblank | 60 Hz tick sets status +0x102c bit0; enable +0x1028; W1C |
| 2 | IRQ storm in AppleARMPL192VIC | Apple's VIC driver reads only VIC0's VECTADDR and relies on the **PL192 daisy chain** to report VIC1–3 sources | `daisy` link property: VIC(n) ADDRESS falls through to VIC(n+1) |
| 3 | AppleCLCD blocks in `function-lcd_enable` lookup | provided by ApplePinotLCD, which blocks in `function-lcd_ldo` (PMU) | ↓ |
| 4 | PMU's first I2C read never completes | XNU's `AppleS5L8920XI2CController::_interruptFilter` needs status bit **0x10**; iBoot was happy with 0x01 | complete with 0x10 |
| 5 | Pinot `start` fails | `lcd-panel-id` 0 (iBoot fills it from a DSI read) | DT fixup; kernel uses only bits 0x38 (panel class) |
| 6 | `IOFindBSDRoot` parked; no launchd | `IOSecureBSDRoot` waits for IOCryptoAcceleratorFamily's "SecureRoot", which waits for its first AES op (inside AppleCDMA start) | **CDMA + AES model** (`hw/arm/s5l8930x_cdma.c`) |
| 7 | restored: `display: 0 x 0` | IOMFB reports the size of iBoot's UI layer: window end (+0x4060) − origin (+0x4050), chosen by +0x1038 bit 8 | preload iBoot's n90 display state |
| 8 | restored hangs on swap | swaps go through a **command FIFO** at +0x103c; completion = status bit 0x100 + transaction id in +0x1048 | FIFO + completion on next vblank |
| 9 | frame black | layer address is a **DART** device address | DART model; scan-out translates through dart2 SID 0 |

## Hardware facts established

- **CDMA** (0x87000000, channel n at n<<12; AES contexts at 0x87800000):
  descriptor chains `{next, flags, addr, len, iv[4]}`; M2M pairs (source
  channel carries the AES context in CSR[15:8]). Kernel's first use:
  AES-256-CBC encrypt with the UID key. The UID key is ours to choose —
  it must stay fixed once a NAND image exists.
- **DART**: 4 SIDs × 64 STEs of 4 MB; `sid<<8 | seg<<22 | 5` at +0 installs +8.
- **Display pipe** (0x89000000): FIFO header `0x8000_0000 | n<<16 | id`, then
  `(0x0001RRRR, value)` pairs; next id = read(+0x1034)+9; kick = write +0x1034.
  Layer 0 at +0x4040..+0x4060. CLCD proper at 0x89200000 (openiBoot layout:
  +0x60 = (w-1)<<16 | (h-1), porches at +0x58/+0x5c).
- openiBoot (iDroid-Project/openiBoot, plat-a4) is an excellent reference for
  A4 register layouts: cdma.c, clcd.c, h2fmi.c, mipi_dsim.c.

## Tools

- `tools/boot.sh SECS [qemu args]` — bounded boot, monitor on tcp:4555.
- `tools/research/backtraces.py` — **every parked kernel thread's backtrace**: log CPU
  state at `thread_block`/`assert_wait` entry (`-d cpu -dfilter`), then walk
  each stack's r7 frame chain through the monitor once the guest is idle.
  This is what found blockers 6 onward in minutes.
- `tools/research/kdis.py ADDR LEN` — annotated Thumb disassembly (PIC string refs, stubs).
- `tools/research/strref.py` — find code that references a string.
- `PROBE_LOG=name` — log every access to a probe region; `PL192_DEBUG`,
  `I2C_DEBUG` likewise.
- Monitor `screendump file.png -f png` for the screen.

## What restored does next

`restored_external` wants USB (`enable_usb_connections failed`) to talk to a
host, then reboots. We do not need the restore flow to see SpringBoard — the
next step is booting the real root filesystem.
