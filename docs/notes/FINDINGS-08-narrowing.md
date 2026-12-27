# Spike 08 — narrowing the IOKit stall

No boot progress this round: still 17 registrations, still short of userland.
Three bugs fixed, one wrong theory retracted, and a large amount of the search
space eliminated.

## Bugs fixed

**topOfKernelData did not cover the ramdisk.** Set just past boot_args at
0x41104000 while the ramdisk loads at 0x42000000, so the VM treated the ramdisk
as free memory. Now the max of boot_args-end and ramdisk-end.

**fixup_dt.py was growing the device tree.** `set_val` wrote `length` bytes over
a slice of `len(data)`:

    b[off:off+len(data)] = data + b'\0' * (length - len(data))   # wrong

Every earlier fixup happened to have `len(data) == length` (4-byte integers,
random seeds sized to their fields), so it was silent. The first short string
grew the tree 71932 -> 72190 bytes, shifting every subsequent node, and the
kernel produced no output at all. Now slices by `length`.

**/chosen/firmware-version was never filled.** The console had been printing
`iBoot version: ` with nothing after it -- the kernel reads that property. Now
set to `iBoot-1537.9.55`, and the console prints it. Not the blocker, but it
confirms the fixup path works end to end.

## Retraction

Spike 07 said the platform expert was "not enumerating the device tree". Wrong.
Checking which kernel functions the trace ever enters:

    IODeviceTreeAlloc            ENTERED    IOCatalogue::findDrivers     ENTERED
    IOService::probeCandidates   ENTERED    IOService::startCandidate    ENTERED
    IOPlatformExpert::start      ENTERED    IOPlatformExpert::configure  ENTERED
    IOService::setPowerState     ENTERED    IOService::joinPMtree        ENTERED

Matching genuinely runs, and power management is active.

## What is established

    IODTPlatformExpert::createNubs            never entered
    IOPlatformExpert::createNub               never entered
    IOPlatformExpert::registerInterruptController  never entered
    IOPlatformExpert::PMInstantiatePowerDomains    never entered
    IOKitBSDInit / IOFindBSDRoot              never reached

So device-tree children never become IOService nubs, and no interrupt
controller ever registers -- which would stop any driver needing interrupts
from attaching. AppleARMPlatform (the platform expert, 0x803c3000+0x3a000) runs
from 40.4% to 49.9% of the trace, makes a call into `IOService::startMatching`,
and from there the machine is idle for the remaining 50%. The blocking call is
`waitQuiet`, reached from com.apple.driver.DiskImages.

## Ruled out

- USB (usb-complex/device/ehci/ohci0/ohci1/otgphyctrl disabled: no change)
- iop, clcd, flash-controller0 individually (no change)
- /chosen/firmware-version (filled: no change)
- topOfKernelData (fixed: no change)
- phandle wiring. Phandles are stored big-endian; vic=13, gpio=14, pmu=52, and
  every interrupt-parent resolves to a real node. The interrupt tree is sound.
- arm-io is *load bearing*: blanking its compatible drops registrations from 17
  to 0 and the kernel stops even earlier, so the subtree is required.

## Tooling added

    tools/research/kva.py      map any kernelcache VA to a file offset across all
                      segments, including __PRELINK_TEXT
    tools/research/kexts.py    attribute an address to its owning kext. __PRELINK_INFO is
                      Apple's ID/IDREF-compressed XML plist with no <plist>
                      wrapper -- plistlib cannot follow the IDREFs, so this
                      tokenises it directly. 153 kexts with real sizes.
    tools/fixup_dt.py --kill=node,node blanks a node's compatible so nothing
                      matches it; this is how the eliminations above were done.

Attribution needs the __PRELINK_TEXT bound (0x80396000-0x80c8a000) or anything
above the last kext -- the 0xffff0000 vectors especially -- is misattributed to
whichever kext sorts last.

## Next

The shape is: matching runs, nothing hardware-backed is ever published, an
interrupt controller never registers, and something holds IOKit busy forever.

1. Disassemble AppleARMPlatform around +0x6358 (its last code before the block)
   and +0x680c (a provider-chain walk). It ends at a call into startMatching, so
   what it publishes -- or fails to -- is the crux.
2. Check whether AppleARMPL192VIC ever probes. If the VIC driver cannot attach,
   registerInterruptController never happens and that alone would explain why no
   interrupt-using driver completes start().
3. The steady state is genuinely idle, not spinning, so whatever holds the busy
   count is blocked on an event, not polling.
