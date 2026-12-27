# 24 — Sleep and resume

The phone sleeps the way the real one does. With the display off and no
assertions held, powerd puts the system to sleep (about 25 s after locking;
up to 2 min while locationd's baseband retry timer is pending). The kernel
runs its full sleep path, the PMU enters standby, and QEMU suspends the
machine: 0% host CPU, `info status` → "paused (suspended)". Home or
Sleep/Wake resumes it into XNU's own resume path. Drivers power back up and
Wi-Fi rejoins. The lock screen comes up and touch, apps and sound carry on.
The boot-time `NoIdleSleepAssertion` held by the keybagd shim is now
opt-in (`emu-nosleep=1`).

Verified on the installed system with default boot arguments:

- Auto-Lock 1 minute: the display goes off and the system sleeps about
  25 s later.
- Six wake/sleep cycles in a row, alternating Home and Sleep/Wake: each
  woke to the lock screen and slept again 20 s after locking.
- A 3-minute Clock timer started before locking woke the sleeping phone on
  time ("pmu wake events: rtc"), showed "Timer Done" and played Marimba.
- Clean power-off (`tools/shutdown.sh`) from sleep.

Auto-Lock had been left at Never from earlier testing. With Never, iOS
doesn't idle-sleep at all, even after the lock screen blanks.

## Standby

The end of the kernel's sleep path, as seen from the PMU (D1815, I²C 0x74):

- Wake masks 0x0c–0x11, then the RTC alarm (0x46–0x49 seconds, 0x4a
  bit 6 = armed), 0x8f ← 0x80.
- Reg 0x12 ← 0x02 (standby). Bit 0 of the same register is power-off.
- `ml_arm_sleep` (0x8007d8a8) then spins at `b .` (0x8007d98c) until the
  power goes. On hardware the SoC loses power here, and on wake iBoot
  re-enters the kernel.

The model starts a 20 ms timer on the standby write, so the kernel reaches
the spin, then:

1. Reads this CPU's `cpu_data` (virtual, at TPIDRPRW + 0x4d0) and keeps its
   physical address. XNU runs in the Cortex-A8's Secure world, so
   TPIDRPRW is QEMU's `cp15.tpidrprw_s`.
2. Clears the standby bit and calls `qemu_system_suspend_request()`.
3. If the RTC alarm is armed, starts a host-clock timer for it.

## Resume

`mc->wakeup` resets the CPU (MMU off, SVC, IRQs masked) and starts it at the
physical address of 0x80086010, the resume entry 0x74 bytes below `_start`,
with r0 = boot_args and r1 = `cpu_data` (both physical), the way iBoot does.
That entry's path (lr 0x8007e238) clears the sleep flag and restores the
wake timebase. Nothing else is needed: devices keep their state, and the
kernel reprograms what it powered down. The resume worked on the first try.
`S5L_RESUME_OFF` overrides the 0x74 for experiments.

## Wake reasons

AppleD1815PMU reads the event registers 0x01–0x06 on wake and prints them
("pmu wake events: …"). The bits, from its decoder (0x804a9fe0):

| reg | bits |
|---|---|
| 0x01 | 0 menu, 1 hold, 2 ringer A/B, 3 usb, 4 firewire, 5 acc |
| 0x02 | 3 chg_end, 4 tbat |
| 0x03 | GPIO1–8 |
| 0x05 | 0 rtc |
| 0x06 | 0 GPIO9, 1 GPIO10 |

They clear when read. A wake with no event set is a dark wake: iOS runs its
maintenance work and goes back to sleep. A Home or Sleep/Wake press
while suspended now sets menu or hold and requests the wake.

- **Hold** wakes to the lock screen on its own.
- **Home**: SpringBoard lights the display only for the button event. The
  kernel's button driver is not back yet when a 300 ms press ends, so the
  GPIO model swallows that press and replays it (150 ms) one second after
  the wake. On hardware the resume takes milliseconds and the finger is
  still down.

## RTC alarm, and "mikey"

`setAlarm(t)` (0x804aa660) writes t to 0x46–0x49 and 0x41 to 0x4a, or 0x01
(disarmed) for t = 0. The alarm fires when the RTC (0x4c, host time) reaches
it; the model raises the rtc event (0x05 bit 0) and wakes. This covers wakes
iOS schedules itself, such as Clock alarms and timers.

The last thing the driver does before standby (0x804aa2ce) is check its
PMU-GPIO wake sources. If one is already in its wake state, it would be
missed as an edge, so the driver sets alarm = 0 (armed), which means "wake at
once". The PMU's GPIO level register 0x09 read 0, so GPIO8, "mikey" (the
headset remote, wake on low; `event_name-gpio8` in the device tree), always
looked pressed. Every sleep carried an immediate RTC wake, which is why wakes
were reported as `mikey_rtc_wake`. The model now idles 0x09 bit 7 high, as
it is with no headset.

## Also needed

- **IOP stop acknowledge.** Sleep stops the IOP (ARM7M). Its control
  register (+0x100) now acknowledges a stop request (bit 1), or the
  kernel panicked with "ARM7M failed to stop".
- **USB PHY clock.** The PMU's power state was blocked from boot on
  IOFunctionParent4B (otgphyctrl): AppleS5L8930XUSBPhy logged "usbphyclk is
  invalid". The device tree now carries `usbphy-frequency` = 24 MHz. As a
  side effect the battery reads 75%.
- **locationd.** Its CLATCSDispatchWrapper keeps retrying the baseband
  channel (`/dev/dlci.spi-baseband.cl1`) on a PCPersistentTimer, which holds
  a NoIdleSleep assertion while pending. It delays sleep; it doesn't prevent it.

## Tools

- `emu-sleepnow=1` (keybagd shim) calls `IOPMSleepSystem` a minute after
  boot.
- `emu-assertions=1` prints the IOPM assertions every minute.
- `emu-nosleep=1` holds a NoIdleSleep assertion (the old default).
- `PMU_DEBUG=1` logs PMU register traffic, standby and wake.
