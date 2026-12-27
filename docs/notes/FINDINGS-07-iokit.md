# Spike 07 — interrupts reach the kernel; IOKit starts

**Fixed a real bug in the machine: XNU drives the timer on FIQ, and the PL192's
FIQ output was never wired to the CPU. With it connected the kernel gets its
tick and IOKit goes from 2 registrations to 17.** It still does not reach
userland.

## The ramdisk

The IPSW's restore ramdisk (048-2441-007.dmg) decrypts with the published key to
a **raw HFS+ filesystem**, 9.95 MB, not UDIF. Contents are the real provisioning
environment:

    /sbin/launchd
    /usr/local/bin/restored_external
    /usr/sbin/asr                     <- Apple Software Restore
    /usr/local/bin/ioflashstoragetool
    /sbin/fsck_hfs, /usr/sbin/nvram, /usr/sbin/fdisk

That matters beyond this spike: once H2FMI exists, this ramdisk can run a
genuine restore onto the emulated NAND rather than us hand-building an image.

Wiring: the machine loads `-initrd` at 0x42000000, `fixup_dt.py` adds a
`RAMDisk` entry to /chosen/memory-map, boot-args carry `rd=md0`.

## The FIQ bug

With no interrupts arriving, the kernel wedged right after registering
IOPMrootDomain. Instrumenting the VIC showed the kernel's *entire* interrupt
setup is two writes:

    pl192: W 0x00c <- 0x00000040    ; INTSELECT bit 6 -> route line 6 to FIQ
    pl192: W 0x010 <- 0x00000040    ; INTENABLE  bit 6

**XNU routes the timer to FIQ, not IRQ.** Each PL192 exposes IRQ as sysbus line
0 and FIQ as line 1; `sysbus_create_simple` only connects line 0, so the FIQ
output went nowhere and the tick never arrived. Added a second OR gate across
the four banks into ARM_CPU_FIQ.

Result: **0 interrupts -> 3611 FIQ exceptions** in 40 s, with the timer re-armed
at sensible deadlines (0x39678, 0x3a488, 0x3a770 ~= 10 ms at 24 MHz). The
kernel has a working clock.

Worth noting for later: iBoot used the same timer on **IRQ** 6, XNU uses it on
**FIQ** 6. Both now work because both lines are connected.

## What IOKit does now

17 registrations, up from 2:

    IOService:/
    IOService:/AppleARMPE/IOPMrootDomain
    IOService:/IOResources/IOHDIXController          <- handles the ramdisk
    IOService:/IOResources/IOUserEthernetResource
    IOService:/IOResources/com_apple_driver_FairPlayIOKit
    IOService:/IOResources/com_apple_driver_KeyDeliveryIOKit
    IOService:/IOResources/AppleProfileOSHooks  (+5 children)
    IOService:/IOResources/AppleAC3Passthrough  (+2 children)
    IOService:/IOResources/IOPFirmware
    IOService:/IOResources/AppleKeyStore

## Where it stops, and the shape of the problem

Every one of those is an **IOResources** entry -- software-only nub, no hardware
behind it. Not a single device-tree node has been published as an IOService.
There is no AppleS5L8930XIO, no gpio, no uart, nothing from `arm-io`.

And the kernel touches **zero** unimplemented devices in 45 s of running, while
executing 26 M translation blocks in a cycle (8643 unique PCs early, 522 in the
last quarter, 36 of them new). So it is busy-looping in software, not waiting on
a device it cannot reach.

The reading: the platform expert is not enumerating the device tree into the
IOService plane, so nothing hardware-backed ever matches, and whatever IOKit
does next retries forever. That is a device-tree or platform-driver problem, not
a missing peripheral -- consistent with everything else in this project so far,
where each blocker has been a property iBoot would have filled in.

## Localising the stall

Two more things were fixed and then the stall was pinned down properly.

**topOfKernelData did not cover the ramdisk.** It was set just past boot_args at
0x41104000 while the ramdisk sits at 0x42000000, so the VM considered the
ramdisk free memory and was free to allocate over it. Now computed as the top of
whichever of boot_args/ramdisk ends highest. (A real bug; not the stall.)

**The device tree plane *is* built.** Checking which kernel functions the trace
ever enters settles what was previously guesswork:

    StartIOKit                   ENTERED   (17 distinct PCs)
    IODeviceTreeAlloc            ENTERED   (129)
    IOService::registerService   ENTERED   (90)
    IOService::publishResource   ENTERED   (22)
    IOKitBSDInit                 never reached
    IOFindBSDRoot                never reached

So IOKit starts, the tree is converted to nubs, services register -- and the
kernel never reaches the BSD layer, which is where a root device would be
looked for. The earlier reading ("the platform expert is not enumerating the
device tree") was wrong; the enumeration happens.

**The blocking call is `IOService::waitQuiet`.** Its caller, via
`_IOServiceJob::startJob` and `registerService`, resolves through
`tools/research/kexts.py` to **com.apple.driver.DiskImages**. waitQuiet blocks until the
whole IOService plane drops to busy count zero, so some driver's `start()` never
returns and the plane never quiesces.

The other blocker, `waitForService`, is called from AppleAC3Passthrough waiting
on `com_apple_driver_FairPlayIOKit` -- which does register, so that one should
complete and is probably not the problem.

Corroborating: the steady-state hot PCs are `ml_set_interrupts_enabled`, the FIQ
vector at 0xffff001c, and `lck_rw_done`. That is the **idle thread** taking
timer ticks. Nothing is spinning; every worker is blocked. And the behaviour is
identical with and without `-initrd`, so DiskImages' waitQuiet is part of its own
init rather than something the ramdisk triggers.

## Next

1. Find which driver holds IOKit busy. Nothing is running, so it is a `start()`
   blocked on something that never arrives -- most likely a driver waiting on an
   interrupt from hardware that is not modelled. Note the kernel only ever
   programs VIC line 6 (INTSELECT/INTENABLE = 0x40), so no hardware driver has
   got far enough to enable an interrupt of its own; that is a useful constraint.
2. The last thing to register is AppleKeyStore, so whatever hangs comes after it.
3. `tools/research/kexts.py` now maps any kernelcache address to its owning kext (142 of
   them), which makes attributing these stalls cheap.
4. Only after userland comes up is H2FMI worth building -- then the ramdisk's
   own `asr` can populate the NAND image and persistence follows.
