# 19 — NAND: iOS installed to and booted from emulated flash

The memory wall from #18 is gone: iOS now lives on an emulated NAND chip set,
written through Apple's own storage stack (AppleIOPFMI → IOFlashStorage →
partition scheme → AppleNANDLegacyFTL (VSVFL + YAFTL) → LwVM → HFS), laid down
by an installer that follows restored's steps. The kernel boots with
`rd=disk0s1s1` and no RAM disk, so all 1 GB of DRAM belongs to iOS.

## IOP FMI service (hw/arm/s5l8930x_iop.c)

The IOP firmware isn't run; its host protocol is. FMI commands arrive on
endpoint 5 as 0x200-byte messages. Word 0 is the opcode and word 2 the
status. Layouts come from the firmware's `fmi_message_process` (iop_fw +0x14c0,
jump table at +0x15e0) and the `h2fmi_iop_*` handlers:

| op | name | fields |
|---|---|---|
| 1 | set config | +0x2c page bytes, +0x9c meta bytes (10) |
| 2 | reset everything | |
| 3 | erase single | +0x18 CE, +0x1c block |
| 4 | read single | +0x18 CE, +0x1c page, +0x20 data, +0x24 meta, +0x28 per-page byte |
| 5 / 7 | read / write raw | +0x20 buffer: page then spare |
| 6 | write single | as 4 |
| 8 / 9 | read / write multiple | +0x18 count, +0x1c CE[] (u16), +0x20 page[] (u32), +0x24/+0x28 data CDMA segments {addr,len}/bytes, +0x2c/+0x30 meta segments/bytes, +0x34 per-page corrections (u8) |
| 10 / 11 | write / read boot page | 0x600 bytes at +0x20 |
| 12 | erase multiple | +0x18 count, +0x1c CE (u16×16), +0x3c block (u32×16) |
| 20 | read chip IDs | 16 CEs × 5 bytes at +0x18 |

Status: 1 ok, 2 all pages blank, 0x80000023 some blank, 0x80000013 erase
failed, 0x80000004 unimplemented. Per-sector stats: 0xfe blank, 0xff
uncorrectable, otherwise corrected bits. Kernel mapping in
`_fmiTranslateResult` (AppleIOPFMI 0x8093ced4).

Storage is `-drive if=mtd,discard=unmap`: one slot per page, holding 8 KB of data
plus 512 bytes for state, metadata and spare. A zeroed/sparse image is a
blank chip, and erase punches holes (F_PUNCHHOLE), so the file only holds live
data (~1.5 GB after install, 18.5 GB apparent). FMI AES and metadata whitening
round-trip symmetrically, so data is stored exactly as the host hands it over.

## Geometry (tools/fixup_dt.py --nand)

iBoot fills `flash-controller0/disk` from its chip table (iBoot.bin +0x434b0:
id, blocks/CE, pages/block, page bytes, spare, ECC bits, vendor, dies). We
present four Toshiba `98 D7 94 32` on one bus, a 16 GB iPhone 4: 4148 blocks ×
128 pages × 8192 + 376 bytes. `vendor-type` must be one AppleIOPFMI accepts
(0x10001 = plain single-plane); 0 panics "Illegal type 0 for vendor
parameters". The NOR stand-in for effaceable storage is dropped: the NAND
`plog` partition holds it, as on a real n90.

## Installer (helpers/installer.c, tools/install.sh)

Installer mode boots the RAM-disk OS with `emu-install=1`; the keybagd shim
execs `/usr/local/bin/emu-install`, which repeats restored_external's sequence:

1. `ioflashstoragetool format s5l8930x` (Apple's tool, from the restore
   ramdisk) → IOFlashPartitionScheme writes the BFN partition table. Needs
   `/chosen/system-trusted` = 1 (iBoot sets it for signed restore ramdisks;
   only the installer DT gets it).
2. With `nand-enable-reformat=1`, AppleNANDLegacyFTL runs
   VFL_ProductionFormat + FTL format itself → `/dev/disk0`.
3. Format effaceable storage (before anything writes to the Data volume, which
   uses content protection).
4. LwVM header on `/dev/rdisk0`, built like the kernel's own
   `lwvmCreateHeader` (LightweightVolumeManager 0x806027d0): 16 MB chunks,
   one "LwVM" partition, chunk map 0xf000 / index / 0xf111 free / 0xf3ff past
   end, CRC32. → `disk0s1`.
5. GPT with System (1372 MB = 1212 + 160 padding, Restore.plist) and Data
   written to `/dev/rdisk0s1`; LwVM turns it into its partition table
   (`_gptLazyRepartition`) → `disk0s1s1`, `disk0s1s2`.
6. System image copied block-for-block. It arrives through the installer
   window: `-M iphone4,install-image=work/boot/system.img` maps 64 MB
   of RAM plus a control page after the RAM disk, inside md0's range. The guest
   writes the control sector to load the next 64 MB.
7. `newfs_hfs -s -J -P -b 8192 -v Data`; fixup_var (copy System's
   /private/var); fstab with LwVM nodes; `MKBKeyBagCreateSystem` on Data.

`tools/mksystem.sh` builds `system.img` from the untrimmed 10B329 rootfs
(unwrapped from its Apple partition map) plus the emulator's changes
(CA_ENABLE_OGL=0, syslog to console, keybagd shim). `MODE=system
tools/install.sh` replaces only System and keeps Data.

`tools/run.sh` boots it: root `/dev/disk0s1s1` read-only, `/private/var`
`disk0s1s2` (journaled, protect), keybagd "System Keybag loaded".

## Getting SpringBoard to stay up

With the memory wall gone, SpringBoard still respawned every ~45 s: its RPC
to mediaserverd (`InitializeSystemSoundPorts`) timed out, it killed
mediaserverd, and backboardd's watchdog then killed SpringBoard. The report
(read back via `MODE=logs tools/install.sh`, which mounts the NAND Data
volume and prints `/var/logs/CrashReporter`) showed mediaserverd's
VirtualAudio HAL plugin waiting for an audio device that never appeared.
Kernel stackshots led through three emulation bugs:

1. **mikey removed from the DT.** AppleEmbeddedAudio (the CS42L61 codec's base
   class) waits for the `mikey` service, the CD3282 headset controller.
2. **No I2S model.** AppleSamsungI2S sets the control register and polls bit 1
   (clock running). Added `hw/arm/s5l8930x_i2s.c`.
3. **One register file for every I2C slave.** Mikey (0x39) read the PMU's
   registers as its interrupt status and serviced a phantom interrupt forever
   (~15k reads in 2 min) while holding the audio workloop. That also blocked
   backboardd's HID open, which is why mikey had been removed in the first
   place. Each slave now gets its own registers.

Also: the 64-bit timer counter is now latched across its two word reads
(a torn read can jump 2^32 ticks, ~179 s).

Result: SpringBoard + Setup Assistant run steadily with no kills (400 s
test), off the full untrimmed OS. The display auto-locks after ~20 s. Wake it
with a held Home press: `sendkey h 300` in the monitor. The default 100 ms tap
is too short to register.

## Open

- ~~Killing QEMU is a power cut~~: clean power-off in #21 (`tools/shutdown.sh`).
- ~~Touch input~~: #20.
- Sleep/resume (the keybagd shim still holds a no-idle-sleep assertion).
- Audio data path (I2S DMA via CDMA) is not modelled; the codec only initialises.

## Later (Dec 27): a blank NAND no longer installed

Found while testing the published setup. The installer had only been used with
`MODE=system` since September, and on a blank image it now failed every time:
"FTL_Open failed", or a panic in the FTL (null pointer at 0x8069e1ec, called from
0x80c5d44f).

The FTL allocates its buffer zones as one physically contiguous
IOBufferMemoryDescriptor (options 0x13, 0x8069e10c). When that fails, FTL_Init
gives up and its cleanup frees a segment that was never filled in, which is the
panic. The installer booted all of iOS next to itself, so memory was fragmented
by the time formatting was done. It now starts only keybagd (the installer) and
syslogd.
