# 20 — Touch: Zephyr2 multitouch over SPI, end to end

The touchscreen works: swipe-to-unlock, taps and momentum scrolling in Setup
Assistant, driven by Apple's own stack (AppleMultitouchN1SPI → MultitouchHID
plugin in backboardd → MultitouchSupport → UIKit). The emulated controller
(`hw/arm/s5l8930x_mt.c`) speaks the N1/Z2 wire protocol. The real touch
firmware (`/usr/share/firmware/multitouch/N90.mtprops`) is downloaded to it
but not run.

`tools/touch.sh` drives it from the host through the QEMU monitor:
`tap X Y`, `swipe X1 Y1 X2 Y2 [ms]`, `hold …`/`up`, `shot FILE.png`, `home`.
Coordinates are screen pixels (640 × 960).

## Hardware path

- SPI1 (`spi-1,samsung`, v1) at IO+0x02100000, IRQ 30: `hw/arm/s5l8930x_spi.c`.
  Status [10:6] TX level, [15:11] RX level; each TX byte is clocked out at
  once and its reply lands in the RX FIFO.
- CDMA peripheral transfers (`s5l8930x_cdma.c`). TX bytes go to the device and
  any running RX channel on the same device pulls one byte per TX byte. The
  current-descriptor register (+0x14) has to advance past finished
  descriptors, or the driver waits forever.
- GPIO: chip select = out 49 (`function-enable_cs` 0x0601); touch
  interrupt = in 21 (falling edge, cfg 0x20a); reset = out 20
  (`function-reset` 0x0204: port 2 pin 4). The reset is active low: the
  driver drives the pin low (cfg 0x202) and releases it by making it an input
  again (0x200). The GPIO model now treats an undriven pin (bit 1 clear) as
  pulled high.
- Correction: the model was first wired to GPIO 34, which is not the touch
  reset (0x0204 read the wrong way round). Edges on that unrelated line reset
  the controller at random: a display wake could leave it in its boot ROM
  ("fw 0"), and touches were then ignored. That was the cause of the flaky
  shutdowns.

## Protocol

- **Boot ROM (HBPP).** Status words 0x4bc1 idle / 0x4ad1 ok.
  `1c 73` read, `1e 33` write, `1d 53` execute (jumps to firmware), `19 c1`
  reset, `1a a1` ack. The driver checks 0x10008ffc = 0x434d11a0.
- **Firmware.** 16-byte commands, answered during the next transfer, byte-sum
  checksums. `e2` interface info, `e3` report info, `e6`/`e7` short/long
  report read, `ea`/`eb` frame length then frame. `ee` (sent before each
  sleep) is ignored.
- **Reports.** d1 family 0x51, d3 sensor 15 rows × 10 columns, d9 surface
  5000 × 7500 (1/100 mm), d7 buttons, d0 regions, a1 region parameters.
- **Frames.** Header 0x18 bytes (0x44, frame number, header length, version 2,
  ms timestamp, path count at +0x10, record size 0x1c at +0x11), then one
  0x1c-byte record per path.

## Path records, as MultitouchSupport reads them (0x3557d898)

| off | field | MTContact |
|---|---|---|
| 0 | path id (1–11) | +0x0c |
| 1 | state: 3 make, 4 touching, 5 break, 7 out of range | +0x10 |
| 2 | finger identity: 1–5 fingers, 6+ palm/other | +0x14 |
| 3 | hand | +0x18 |
| 4, 6 | x, y (1/100 mm from the first electrode, signed) | +0x1c/+0x20 normalised, +0x40/+0x44 mm |
| 8, 0xa | velocity | +0x48/+0x4c |
| 0xc, 0xe | major/minor axis (1/100 mm) | +0x38/+0x3c |
| 0x10 | angle | +0x34 |
| 0x12 | total signal (/256) | +0x2c |
| 0x14, 0x18, 0x1a | density etc. (/256) | +0x58, +0x54, +0x30 |

Three things kept touches from reaching the UI, each found by breaking on
MultitouchSupport's contact-frame dispatch (0x3557dc70, `blx r5`) with lldb:

1. **Identity 0.** MultitouchHID only treats identity 1–5 as a finger
   (`MTParserPath::isFingerContact`). The model sends 2 (index), hand 1.
2. **Region layout.** d0 entries are `{type, first row, rows, 1, first column,
   columns, 0}`, the layout MultitouchSupport synthesises itself when a device
   has none (0x35580af2). With the column count one byte early, the x range
   collapsed to one value and every contact landed on the right edge.
3. **Coordinates.** For family 0x51, `alg_InitRowColXYConvert` (0x3557fe20)
   builds the bounds from the Z2 electrode pitch (rows 36/7 mm, columns
   56/11 mm) plus a 42/256-pitch margin: x −83…4664, y −84…7284. Normalised y
   counts up from the bottom of the screen. The model maps screen pixels onto
   those ranges and flips y.

## Other fixes on the way

- **IOP completion interrupts could be lost.** The IOP signalled with a 50 µs
  pulse. If the guest had IRQs masked for longer, EmbeddedIOP's
  `_sendControlMessageGated` saw the reply without the interrupt and panicked
  after 5 s ("IOP: timed out waiting for workloop to process completed
  command"), a few minutes into some boots. The PL192 now has an `edge-mask`
  property: a pulse on such a line is latched until the interrupt is
  acknowledged (VICADDRESS read). The IOP line (VIC0 3) uses it.
- **Touch soft reset.** On each display wake the driver sends `19 c1` and
  reloads the firmware. A frame left undelivered from before sleep held the
  falling-edge interrupt line low, so no frame was ever signalled again. Reset
  now drops it and releases the line.
- `tools/stop.sh` stops QEMU by executable name. `pkill -f` also matched any
  shell whose command line mentioned the binary, including the caller's own.

## Activation

Setup reaches "Connect to iTunes": carrier activation, impossible here (no
baseband, and the iOS 6 activation service is gone). lockdownd has its own
short circuit for devices that can't activate ("Short circuiting activation
state to Activated"), taken when `should_hactivate` is set: MobileGestalt's
`ShouldHactivate`, or an `hw.model` ending in "DEV". `tools/mksystem.sh`
forces it on with a 2-byte patch (lockdownd 0x1be9c: `mov r2, r0` →
`movs r2, #1`).
