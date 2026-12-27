# Spike 05 — booting the XNU kernel directly

**The iOS 6.1.3 kernel now runs: page tables built, MMU enabled, ~20k blocks of
kernel code executed. It gets into pexpert and dies on a null dereference.**

## Why we stopped chasing NAND

Spike 04 ended at `h2fmi_reset_and_read_chipids` with a divide by zero. Reading
iBoot's driver gave the shape of the fix (`h2fmi_wait_done` at 0x5ff048a4 polls
`base+offset` until `(val & mask) == expected`, then writes `expected` back),
but the destination is a dead end for now:

**the IPSW contains no NAND image.** A device's flash is produced by the restore
ramdisk, not shipped in the firmware bundle. Booting off NAND therefore means
implementing H2FMI *and* LwVM partitioning *and* effaceable storage *and*
synthesising a filesystem -- i.e. writing a restore. That is a project in
itself.

The prior art (alephsecurity, zhuowei, qemu-t8030) all take the other route:
load the kernelcache into memory and hand it a boot_args block directly, which
is exactly what iBoot would have done after reading NAND. That is what this
spike does.

## Kernelcache

`tools/lzss.c` implements Apple's LZSS (N=4096, F=18, THRESHOLD=2) for the
`complzss` wrapper. 7,413,340 compressed -> 13,393,874 bytes (the header claims
13,393,920; the last match run is truncated at end-of-input, which is padding).
(Later: the last 12 bytes hadn't been decrypted, because the final AES block
includes the container's padding. `tools/firmware.py` decrypts it.)

    Darwin Kernel Version 13.0.0: Wed Feb 13 21:36:52 PST 2013;
    root:xnu-2107.7.55.2.2~1/RELEASE_ARM_S5L8930X

Mach-O, arm_v7, 15 load commands:

    __TEXT          0x80001000  0x2d1000
    __DATA          0x802d2000  0x06e000
    __PRELINK_TEXT  0x80396000  0x8f4000   (the kexts)
    __PRELINK_INFO  0x80c8a000  0x07d000
    entry (LC_UNIXTHREAD pc) = 0x80086084

Linked at 0x80000000, runs from DRAM at 0x40000000, so
`physical = vmaddr - virtBase + physBase`; entry lands at 0x40086084.

## boot_args, settled by reading the entry rather than guessing

The first instructions of `_start` fix the layout:

    0x800860b4  ldr r8, [r0, #8]    ; physBase
    0x800860b8  ldr sb, [r0, #4]    ; virtBase

virtBase at +4 and physBase at +8 means the header is **uint16 Revision then
uint16 Version**, not two uint32s. `PE_init_platform` confirms it and pins the
value:

    0x8027ad4a  ldrh r0, [r0, #2]   ; boot_args->Version
    0x8027ad4c  cmp  r0, #3
    0x8027ad4e  beq  #0x8027ad5e
    0x8027ad5a  bl   _panic         ; "pe_identify_machine: Epoch Mismatch"

**Version must be 3.** (Amusingly the same "Epoch Mismatch" wording as iBoot's
miu_init in spike 03, but an unrelated check -- there it was a fused silicon
epoch, here it is the boot_args ABI version.)

r0 holds the boot_args pointer at entry.

## The device tree is a template, not a finished tree

The copy in the IPSW has placeholders that iBoot fills in at runtime:

    /memory  reg                  = 8 zero bytes
    /chosen  chip-id, board-id    = 0
    /chosen  random-seed, die-id, unique-chip-id = zeros
    /chosen/memory-map            = MemoryMapReserved-0..15, all {0,0}

The format is fixed-size records, which is precisely so iBoot can overwrite
values *and the 32-byte property names* in place. `tools/fixup_dt.py` does the
same: sets /memory reg to {0x40000000, 0x20000000}, fills chip-id (0x8930),
board-id, debug-enabled, random-seed, die-id, unique-chip-id, and renames
MemoryMapReserved-0/1 to `DeviceTree` and `BootArgs` with their addresses.

DT and boot_args are placed at fixed addresses (0x41000000 / 0x41100000) so the
tool and the machine model agree; see XNU_DT_BASE / XNU_BA_BASE.

## Reading panics without a console

XNU has no working console here, so `tools/research/panic.py` recovers the message from
the image: take a `-d exec` PC trace, find the entry to `_panic`, then replay
the `movw`/`movt`/`add rN, pc` sequence at the call site to materialise the
format-string pointer. That is how both panics above were read.

Note the kernel mixes ARM and Thumb; disassembling the wrong mode produces
plausible-looking garbage. The 4-byte PC steps in a trace are the tell.

## Where it is now

19,880 translation blocks (up from 15,331 before the Version fix), MMU enabled,
PCs running at virtual 0x80xxxxxx. It then takes a data abort with **DFAR 0x18**
-- a null dereference -- inside pexpert around 0x8027bb3a, in what looks like
DRAM sizing. The abort handler then panics with:

    "sleh_abort at interrupt context"

because `ml_at_interrupt_context()` is true this early in boot.

So the fault is still a device-tree property that iBoot would have populated and
`fixup_dt.py` does not yet. The fix is more fixups, not more hardware.

## Next

1. Work out which property the pexpert path at 0x8027bafe/0x8027bb3a reads, and
   add it to `fixup_dt.py`. The `-d exec` + `panic.py` loop makes this cheap.
2. Once past it, XNU's early serial (`serial=3` is already in the command line)
   should start producing output, at which point this becomes as legible as the
   iBoot bring-up was.
3. The kernel will eventually want a ramdisk to mount as root; `-initrd` plus a
   `RAMDisk` memory-map entry is the usual answer, and avoids NAND entirely.

## State of the tree

    tools/lzss.c        Apple LZSS for complzss kernelcaches
    tools/fixup_dt.py   iBoot's device-tree fixups
    tools/research/panic.py      recover panic strings from a PC trace
    hw/arm/s5l8930x.c   machine; now loads Mach-O kernels as well as raw iBoot
