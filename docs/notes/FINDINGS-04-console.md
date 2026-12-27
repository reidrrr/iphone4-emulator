# Spike 04 — interrupts, and iBoot's console

**iBoot now boots far enough to print.** It dies in NAND init, on a divide by zero.

## What was added

- **`hw/intc/pl192.c`** — a real PL192 (32 vectored interrupts, VICSWPRIORITYMASK
  at 0x24, VECTADDR0..31 at 0x100..0x17c, VECTPRIORITY at 0x200..0x27c,
  VICADDRESS read/EOI at 0xf00). Four banks at 0x10000 strides
  (0xbf200000/210000/220000/230000) ORed into the CPU's IRQ input = 128 lines.
  PL190 rejected everything above VECTADDR15, which is why iBoot's programming
  was failing.
- **S5L8930X I2C controller** + an attached Dialog D1815 PMU register file.
- **Timer match interrupt** on the counter at 0xbf102000.

## iBoot writes interrupt *numbers* into VECTADDR

Not handler addresses: VECTADDR[n] = n (globally, so bank 1 holds 32..63). It
reads VICADDRESS to learn which line fired and dispatches in software. A VIC
model that returns the stored vector verbatim is therefore correct.

## The interrupt map, read out of iBoot rather than guessed

`0x5ff13b54` is install_interrupt_handler(irq, fn) and `0x5ff13acc` is
enable_interrupt(irq); found via the I2C init at 0x5ff09c22. Fourteen call
sites exist. Two tables give the numbers directly:

    i2c driver struct  0x5ff43164 +0x24 = 0x13  -> irq 19
    timer table        0x5ff41320, 12-byte entries {match_reg, ctrl_reg, irq}:
        entry0: 0xbf102008 / 0xbf102010 / irq 6     (scheduler tick)
        entry1: 0xbf10200c / 0xbf102014 / irq 5

The VIC enable order corroborates it: iBoot enables 0x40 (line 6) first, then
0x00400040 — line 22, which is uart0's device-tree irq.

## I2C: register map and completion protocol

From the driver struct at 0x5ff43164, whose +0x28..+0x44 are register pointers:

    0x000 slave address   0x010 command    0x018 length
    0x008 clock           0x014 (zeroed)   0x020 data FIFO
    0x00c status          0x024 control, bit2 = start

The handler at 0x5ff09d60 reads status, optionally drains the FIFO, then
`strb r0,[r1]` writes the status back (write-1-to-clear) and `strb r0,[r4,#0x10]`
stores it as the completion flag. So the status must be **non-zero with bit 0x20
clear**: zero hangs the waiter at 0x5ff09d00, and 0x20 is the error bit that the
waiter extracts via `lsls#2 / sxtb / asrs#7`.

A subtle one: the data FIFO must return real bytes. Returning stale register
contents made iBoot read garbage from the PMU and take its power-off path at
0x5ff09da0 (write 5 then 0x85 to PMU register 0x2b). A zeroed PMU register file
fixes it.

## Timer: the acknowledge is a CTRL write

The handler at 0x5ff09a18 is three instructions of substance:

    ldr r1, [r1, #4]   ; ctrl_reg = 0xbf102010
    str r2, [r1]       ; r2 = 2   <-- this is the acknowledge

So bit 1 of CTRL clears the interrupt; bit 0 is the run enable. Modelling CTRL
as a plain store left the line asserted and the CPU spun in the dispatch loop
~4.7 M times in 20 s.

The match register at +0x08 is a **relative countdown**, not an absolute
deadline: iBoot re-arms with values near 0x92000 (~25 ms at 24 MHz) while the
free-running counter is already far past that, and the values shrink as its
target nears. Treating it as absolute made every deadline look long past.

## Console output was gated, not missing

iBoot was printing all along — into its internal console buffer. `putc` at
0x5ff1e60c ends with:

    ldr   r0, [pc, #0x24]   ; &serial_enabled (0x5ff47330)
    ldrb  r0, [r0]
    tst.w r0, #1
    it    eq
    popeq {r4, r7, pc}      ; flag clear -> return before the UART
    ...
    b.w   #0x5ff152a8       ; serial_putc

The flag comes from the `debug-uarts` NVRAM variable (string at 0x5ff35368, in
the env table at 0x5ff40fa8 next to auto-boot/boot-args). With the H2FMI
controller still a stub there is no NVRAM, so it reads 0.

`tools/patch_iboot.py` NOPs the it/popeq pair to force serial on. **This is a
bring-up aid, not a fix** — the real answer is NVRAM with debug-uarts set.

## uart0's interrupt is disconnected, deliberately

QEMU's exynos4210 UART is close enough for the data path but its UINTP/UINTM
registers at 0x30/0x38 are not the ones the S5L variant exposes, so the line
latched high and iBoot never cleared it — another dispatch storm. Transmission
is polled, so leaving the interrupt unconnected costs nothing today. A proper
S5L UART model is owed.

## How far it gets

    uart_set_baud_rate: port 0..6   (all seven UARTs, 115200 8N1; port 5 at 57600)
    battery voltage 0 mV
    power supply type batt
    dialog_read_adc timeout, MUX_SEL=2 / MUX_SEL=f
    cdma_init()
    spi_init()
    [NAND] h2fmi_wait_done:83        [FIL:ERR] FAIL -> @83
    [NAND] h2fmi_nand_reset:221      [FIL:ERR] FAIL -> @221
    [NAND] h2fmi_nand_reset_all:317  [FIL:ERR] FAIL -> @317
    [NAND] h2fmi_reset_and_read_chipids:295 [FIL:ERR] FAIL -> @295
    panic: __udivdi3: Divide by zero

## Next

1. **H2FMI NAND controller + a NAND chip model.** Everything above is now
   legible from the console, and this is the wall: no chip IDs means zeroed
   geometry, and the first division by a page/block count panics. Device tree
   has it at 0x81200000/0x81240000/0x81280000, irq 34,35, "fmi,s5l8920x".
2. **A fuller PMU** — the ADC reads time out and battery voltage is 0. Feeding
   plausible values removes the timeouts and the charger-path guesswork.
3. **NVRAM**, which falls out of (1), and then the serial patch can be dropped.
4. A proper S5L UART model, to reconnect uart0's interrupt.
