# Spike 11 — the NVRAM spin, and drivers finally attaching

**17 registrations -> 112. The kernel now brings up real hardware: serial, I2C,
USB PHY, scaler, DisplayPort.**

## The bug: /chosen/nvram-proxy-data

Instead of reasoning about IOKit further, I extracted the exact repeating cycle
from the trace. It is **328 translation blocks long**, and symbolises to code in
the `IODTNVRAM` region doing, over and over:

    4x strncmp  ->  snprintf  ->  strncpy  ->  2x OSNumber::withNumber
    ->  OSSymbol::withCString  ->  OSDictionary::setObject  ->  free everything

That is NVRAM variable parsing. `/chosen/nvram-proxy-data` ships as **8192 bytes
of zeros**; iBoot fills it with the NVRAM read off flash. IODTNVRAM walks it as
CHRP partitions, advancing the cursor by the length field in each 16-byte
header -- and a zero length advances by nothing, so the walk never terminates.

`processTopLevel` publishes `/options` as IODTNVRAM **before** it creates any
device nubs. That single spin is why nothing hardware-backed ever matched, why
`excludeList()` was never called, why `AppleS5L8930XIO` and `AppleARMPL192VIC`
never ran, and why `registerInterruptController` never happened. Every symptom
in spikes 07-10 traces back here.

`tools/fixup_dt.py` now writes one valid CHRP partition into that property:
signature 0x5a, length = 8192/16 blocks, name "common", XNU's folding checksum.

## What "instrument, don't infer" actually bought

Spikes 07-10 were four rounds of static reasoning that produced three wrong
theories. What cracked it was two pieces of measurement:

- **New-PC-over-time.** Counting PCs never previously seen, per million blocks:
  new code stops appearing at ~47% of the trace and is exactly zero for the
  remaining 13M blocks. That proved "stuck" rigorously, where the earlier
  "idle loop" reading had been wrong -- idle is only ~24% in some windows and
  ~0% in others; the kernel was busy, just cycling.
- **Cycle extraction.** Finding the smallest k where trace[i] == trace[i+k] for
  nearly all i gave a clean period of 328, and symbolising one period named the
  culprit directly.

## Two more fixes on top

**PMGR could not be a stub or plain RAM.** Reads-as-zero made clock and power
gates inconsistent and `AppleS5L8930XPerformanceController` panicked with
"Power gate 0x69 enabled before clock was enabled". Plain RAM was worse -- the
serial driver spun forever on `pmgr+0x1024`. Logging the block showed the shape:
gate registers carry the requested state in bits [3:0] and the actual state in
bits [7:4], and the driver waits for them to agree. Mirroring the request nibble
into the status nibble on write completes the handshake.

**Also filled** `/chosen/firmware-version` (the console had been printing
"iBoot version: " with nothing after it) and fixed `set_val` in fixup_dt.py,
which was slicing by `len(data)` instead of the property length and silently
growing the tree whenever a string was shorter than its field.

## How far it gets now

    AppleARMBacklight::start: Backlight calibration data 0
    AppleARMPerformanceController: Dynamic Performance State Management Enabled
    AppleARMPerformanceController: Dynamic Voltage Control / Dithering Enabled
    IOSDIOController::init(): IOSDIOFamily-34
    AppleIOPSDIO::start(): AppleIOPSDIO-12
    AppleSamsungSerial: Identified Serial Port on ARM Device=uart0 at 0x82500000
    AppleSamsungSerial: uart4 at 0x82900000, uart5 at 0x82a00000
    AppleS5L8920XI2CController::start: i2c0 / i2c2
    AppleS5L8930XUSBPhy::start: hsic disabled
    AppleM2ScalerCSCDriver::start
    AppleSamsungDPTXControllerS5L8930X::handleStart: registers at 0x84900000 physical
    panic(cpu 0 caller 0x805f57ed): "ARM7M not stopped for some reason"

Those are real drivers binding to the addresses derived back in spike 02 --
uart0 at 0x82500000 is exactly the device-tree-plus-aperture address, and the
machine's I2C and PMGR models are being driven by their real iOS drivers.

## Next

`AppleARM7M` cannot stop the ARM7M core -- the IOP, at device-tree `iop`
(0x86300000 / 0xbf300000), still an unimplemented stub. The same instrumentation
recipe applies: back the region with logging storage, watch which register the
driver polls, and give that bit the value the handshake expects.
