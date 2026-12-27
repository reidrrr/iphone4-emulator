# 21 — Home screen, clean power-off, settings that persist

With touch working (#20), Setup Assistant was completed by hand: slide to
set up, English, United States, Location Services off, new iPhone, Apple ID
skipped, Terms accepted, Diagnostics off, "Start Using iPhone". SpringBoard's
home screen follows, and apps launch (Settings, below).

## Activation

lockdownd forces `should_hactivate` (see #20 and `tools/mksystem.sh`). Log:

    __get_device_type_internal_block_invoke_0: has_telephony: true, should_hactivate: true
    dealwith_activation: Short circuiting activation state to Activated.

Setup then skips "Connect to iTunes", and the status bar clock appears.

## Clean power-off

Hold Sleep/Wake 4 s, slide to power off: launchd stops userspace and calls
`reboot(RB_HALT)`, XNU unmounts, and AppleD1815PMU's halt path sets bit 0 of
PMU (I2C 0x74) register 0x12, then spins. The machine now treats that write
as power-off (`qemu_system_shutdown_request`), so QEMU exits. Before this,
PEHaltRestart's 30 s timer panicked the halted kernel.

`tools/shutdown.sh` does this from the host (≈30 s). The next boot has no
YAFTL "CXT is not valid" restore, so the FTL context was written.

## Persistence check

1. Setup completed → clean power-off → boot: straight to the lock screen.
2. Do Not Disturb on in Settings → clean power-off → boot: the moon is still
   in the status bar (top image).

## Operating notes

- The display auto-locks ~8 s after a wake on the lock screen and ~1 min in
  use. `touch.sh home` wakes it. Touches are ignored while it is off (the
  driver resets the controller on each wake).
- Unlock: `touch.sh swipe 105 862 590 862`. Power-off slider row: y = 137.
- Killing QEMU (or boot.sh's SECONDS timer running out) is a power cut. Use
  `tools/shutdown.sh`. It waits for the power-off slider to be fully drawn
  and for the Sleep/Wake button to be released: the slider appears while
  the button is still held, and iOS ignores the slide until release. It then
  drags slowly, and retries. It has been tested after clean and unclean
  boots (13–20 s).
