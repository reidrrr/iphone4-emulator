# Spike 06 — the kernel boots

**XNU now reaches IOKit with a working console. Kexts load, corecrypto's full
FIPS self-test suite passes. It then wedges in driver matching, waiting for a
root device it does not have.**

## Three fixes, all device-tree placeholders

Spike 05 ended with a data abort at DFAR 0x18. Following the trace to
`0x8027bb66` found this in pexpert:

    r1 -> 'pram' ; bl DTLookupEntry
    r1 -> 'reg'  ; bl DTGetProperty
    0x8027baf6  ldrd r0, r1, [r0]   ; {addr,size} out of /pram/reg
    0x8027bafa  bl   ml_io_map
    0x8027bafe  mov  r4, r0
    0x8027bb66  ldr  r0, [r4]       ; read the panic-log magic -> abort

`/pram` is the panic-log buffer and its reg was `{0, 0}`, so `ml_io_map(0,0)`
returned a bogus pointer and the first read faulted at 0x18. `/vram` had the
same hole. Both now get real regions carved off the top of DRAM
(vram 0x5f000000+0x300000, pram 0x5f400000+0x4000).

That got the console alive, which immediately paid for itself -- the next
failure arrived as text instead of a trace:

    panic(cpu 0 caller 0x8008b2f5): "rtclock timebase_callback: invalid constant 0 / 1"

Every clock in `/cpu0` ships as zero. Filled in:

    timebase-frequency    24 MHz   <- must match the emulated counter's rate
    fixed-frequency       24 MHz
    clock-frequency      800 MHz   (A4)
    bus-frequency        200 MHz
    memory-frequency     200 MHz
    peripheral-frequency  24 MHz

The timebase value is not cosmetic: it has to agree with S5L8930X_TIMER_HZ in
the machine model or the kernel's sense of time is wrong.

Third, XNU writes a 4 KB exception vector page to **physical address 0** (1020
word writes, no reads, the classic 0xeafffffe `b .` filler) before mapping it at
0xffff0000. Nothing was mapped there, so the writes were being discarded into
the catch-all. Added 1 MB of RAM at 0 -- on real silicon this is very likely the
SRAM aliased low.

## Where it gets to

    corecrypto kext started!
    Running kernel space in FIPS MODE
    Plist hmac value is    9fd77803e256b61c91d83182dfb9aee94e57b18702a272b6a206fb074ca8e541
    Computed hmac value is 9fd77803e256b61c91d83182dfb9aee94e57b18702a272b6a206fb074ca8e541
    corecrypto.kext FIPS integrity POST test passed!
    corecrypto.kext FIPS AES CBC / TDES CBC / SHA / HMAC / ECDSA / DRBG POST test passed!
    corecrypto.kext FIPS POST passed!

Worth pausing on: the kext's HMAC over its own plist computed *exactly* the
expected digest, and every symmetric, hash and asymmetric self-test passed. That
is a much stronger end-to-end statement about the CPU, MMU, cache and memory
emulation than any amount of boot progress -- those tests fail loudly on a
subtly wrong emulator.

## Where it stops

It does not panic and it does not idle: 24 million translation blocks in 40 s.
But it is wedged, and the trace proves it rather than suggesting it --

    unique PCs in first quarter of trace: 6680
    unique PCs in last quarter:            149
    of those, never seen earlier:           16
    distinct PCs in the final 2000 entries: 149

A 149-block cycle whose hot entries are `OSCompareAndSwap`, `lck_mtx_lock`,
`lck_mtx_unlock`, `strncmp` and `OSObject::taggedRelease` is IOKit re-running
driver matching forever.

That is the expected shape of a kernel with no root device: there is no NAND
(H2FMI is still a stub) and no ramdisk, so nothing can ever publish the media
IOKit is waiting for.

## Next

This lands exactly on the storage question. Two ways forward, in order:

1. **A ramdisk**, to prove userland comes up at all. The kernel has
   `DiskImages.RAMBackingStore` and the `md0` path the restore ramdisk uses;
   `-initrd` plus a `RAMDisk` entry in /chosen/memory-map is the usual wiring.
   Non-persistent, and capped by the 512 MB of guest RAM, so this is a probe
   rather than a destination.
2. **H2FMI + a file-backed NAND image**, which is what persistence actually
   requires -- the kernel has no virtio and no USB mass storage, so NAND is the
   only route to a writable /private/var. The root filesystem is 1.27 GB, well
   past what a ramdisk can hold in 512 MB, so this is not optional for the real
   thing.

The image for (2) can be built offline from the decrypted root filesystem
already extracted in spike 01, rather than by emulating a full restore.
