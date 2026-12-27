# 17 — The real iOS 6 root filesystem: launchd → SpringBoard

The genuine 10B329 root filesystem now boots to a running **SpringBoard**, with
the screen drawn by the real backboardd through QuartzCore's own software
compositor (first frame: `screen-first-apple-logo.png`).

## Configuration that got it there

| Area | What | Why |
|---|---|---|
| RAM | machine DRAM 1 GB; kernel memSize = DRAM − 16 MB display carve-out at top | root filesystem lives in RAM for now |
| Root fs | `work/boot/rootfs_ram.hfs`, 760 MB HFSX, `rd=md0` | real rootfs minus bulk: CJK fonts, non-English `.lproj`, input-method and TTS/voice data, MobileAsset preinstalls, baseband firmware. **Needs ≥ ~150 MB free**: first boot writes a lot and `mobile`-owned daemons fail with ENOSPC otherwise (tccd abort → assetsd → DataMigrator hang). |
| fstab | `/dev/md0 / hfs rw` | |
| NOR | CFI NOR at 0x8c000000 (`pflash_cfi02`, `work/state/nor.bin`), DT node `nor-flash` (`nor-flash,cfi`) with child `effaceable` (`effaceable,nor`, four 64 KB `reg` ranges = four groups) | this kernel carries AppleARMCFIFlashController + AppleEffaceableNOR, so the keybag's locker lives here instead of NAND |
| Keybag | `/usr/libexec/keybagd` is `helpers/keybag_bootstrap` (real one renamed `keybagd.real`): formats effaceable if needed, calls MobileKeyBag's `MKBKeyBagCreateSystem(NULL, "/private/var")` — exactly what restore does — then execs keybagd.real | restore normally creates the system keybag; without it keybagd says `FATAL KEYBAG ERROR: kb_load` → recovery |
| Code signing | boot-args `amfi_get_out_of_my_way=1 cs_enforcement_disable=1` (Apple's own debug switches) | lets the unsigned helper run |
| Clocks | arm-io `clock-frequencies` filled (all 24 MHz); PMU RTC reg 0x4c = host time | zero clocks made BasebandSPI bail and NULL-deref; RTC fixes the 1969 dates |
| Display | `CA_ENABLE_OGL=0` in backboardd's launchd environment | Apple's switch: `EAGLServer::renderer()` returns NULL and `render_update` falls back to the base `Server` software compositor. No SGX needed; `sgx` DT node removed |
| Sensors | compass(×3), i2c2 (accel/gyro), mikey removed from DT | unmodelled I2C devices blocked backboardd's main thread (compass user client) |
| Modem | baseband left in the DT; CommCenterClassic runs and gets no answer from the modem, which is fine | removing it made CommCenter assert (no AppleSerialMultiplexer) and DataMigrator wait on it forever |

## Hardware fixes on the way

- **CFI NOR**: QEMU's pflash_cfi02 didn't accept SST-style CFI entry (AA/55/98
  at 0x5555, which masks to 0x555); fixed. Added a `fast-timings` property
  advertising minimum typical program/erase times — the Apple driver IOSleeps
  for the typical time before polling, which made locker writes take minutes.
- **S5L UART** (`hw/arm/s5l8930x_uart.c`): real S5L interrupt scheme (UCON
  0x2000/0x1000/0x800 enables → UTRSTAT 0x20/0x08/0x10, W1C).
- **MIPI-DSI status** (+0): `_waitStatus` wants stop/ULPS bits, bits 20 and 31
  set and bit 10 clear; a constant 0x801003ff satisfies every call site.
  Without it, the first display power-down panics.
- **Display pipe**: two UI layers (+0x4040, +0x5040, enables in +0x1038 bits
  8/9), composited with premultiplied alpha in the scan-out.

## Debugging tools added

- `tools/research/stackshot.py` — decodes iOS 6 kernel stackshots (format reversed and
  verified against ReportCrash output), symbolicating user frames against the
  shared cache with the ASLR slide derived from `mach_msg_trap`. The keybagd
  shim prints a stackshot hex-encoded to the console every 30 s.
- `syslog.conf` `*.* /dev/console` plus `-bsd_out 1` for syslogd: all of
  userland's logging appears on the serial console.
- `tools/research/dumpfs.sh` — `pmemsave` the RAM disk and mount it on the host to read
  crash reports and databases (page-cache contents are not visible).

These found every userland blocker by following wait chains, e.g.
SpringBoard → backboardd → lockdownd → securityd → AppleKeyStore → keybagd →
NOR write latency.

## Current state

SpringBoard runs (`lockdown says the device is: [Unactivated]`), shows the boot
logo, then the display turns off ~30 s later — consistent with the idle
auto-lock, since nothing provides input yet. Next: buttons (GPIO) and the
multi-touch controller, then persistence.
