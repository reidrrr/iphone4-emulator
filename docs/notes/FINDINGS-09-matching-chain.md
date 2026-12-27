# Spike 09 — the driver matching chain, and where it breaks

Still 17 registrations. No boot progress. But the stall is now understood
structurally rather than guessed at, and two readings from earlier spikes are
corrected.

## The chain iOS 6 actually uses

Pulled from the IOKitPersonalities in __PRELINK_INFO (303 personalities with a
literal IOClass):

    IOPlatformExpertDevice
      └─ AppleARMPE                        IONameMatch "AppleARM"
           └─ IOPlatformDevice nubs        created by AppleARMPE::createNubs
                ├─ AppleS5L8930XIO         IONameMatch "arm-io,s5l8930x"
                │    └─ AppleARMIODevice nubs
                │         ├─ AppleARMPL192VIC    IONameMatch "vic,pl192"
                │         ├─ AppleSamsungSWI     IONameMatch "swi-1,samsung"
                │         └─ 44 others
                ├─ AppleARMCPU             IONameMatch "cpu"
                └─ AppleM68Buttons         IONameMatch "buttons"

46 personalities take `AppleARMIODevice` as their provider, 20 take
`AppleARMIICDevice`, 6 `AppleARMSPIDevice`. So essentially every SoC driver
hangs off nubs that **AppleS5L8930XIO** must create.

## The two that never run

    com.apple.driver.AppleARMPL192VIC   0x80934000+0x3000   never ran (0 PCs)
    com.apple.driver.AppleS5L8930X      0x80b59000+0xa000   never ran (0 PCs)

`AppleS5L8930XIO` never running is the whole problem: no AppleARMIODevice nubs,
so no SoC driver can match, so `registerInterruptController` never happens, so
nothing interrupt-driven can attach.

## Corrections to spikes 07/08

**`createNubs` *is* called.** Disassembling `IODTPlatformExpert::configure`
(0x802650e0) shows it calls the base `IOPlatformExpert::configure`, checks the
result, then dispatches **virtually** through `vtable+0x3c4`:

    0x802650fa  ldr.w r2, [r0, #0x3c4]
    0x80265100  blx   r2

so AppleARMPE's override runs and the base-class `IODTPlatformExpert::createNubs`
is correctly never entered. Spike 08 read that "never" as a failure; it is not.

**The device tree plane is fully built.** `IORegistryEntry::attachToChild` is
called **167 times** against a tree of ~105 nodes. `IODeviceTreeAlloc` runs once
and completes. Matching genuinely runs too: 19 `probeCandidates`,
22 `startCandidate`, 19 `IOCatalogue::findDrivers`, 20 `registerService`.

Method: test symbol **entry addresses** against the trace, not symbol *ranges*.
Range tests produce false positives whenever the next symbol is far away --
that is what made `IOPlatformDevice::matchLocation` look entered in spike 08
when it never was.

## What AppleARMPE was doing when it stopped

Its last executed code (AppleARMPlatform+0x6358, at 49.9% of the trace) resolves
three string literals:

    +0x635c -> 'interrupt-controller'
    +0x636e -> 'InterruptControllerName'
    +0x638a -> 'interrupt-controller'

so the platform expert is identifying the interrupt controller and stamping
`InterruptControllerName` on it, and the machine goes idle immediately after.

The `vic` node is not at fault -- it carries everything that code wants:

    interrupt-controller = 'master'
    device_type          = 'interrupt-controller'
    compatible           = 'vic,pl192'
    #interrupt-cells     = 1
    vic-offset = 0, vic-stride = 0x10000   (matches the 4 banks we model)

Phandles are big-endian in this tree: vic = 13, gpio = 14, pmu = 52, and every
`interrupt-parent` resolves to a real node.

## The shape of the remaining problem

AppleARMPE creates nubs and gets as far as the interrupt controller, but the
`arm-io` nub never matches AppleS5L8930XIO. Either the nub is not of a class
AppleS5L8930XIO accepts as a provider, or AppleARMPE stops creating nubs at the
interrupt controller and waits for its driver -- which cannot appear, because
AppleARMPL192VIC needs an AppleARMIODevice nub that only AppleS5L8930XIO can
create. On real silicon that ordering resolves; something in this setup does
not let it.

## Next

1. Disassemble AppleARMPE::createNubs (the vtable+0x3c4 override in
   AppleARMPlatform) and see which nub class it instantiates and whether it
   iterates all device-tree children or stops at the interrupt controller.
2. Check what `AppleS5L8930XIO`'s personality really requires -- the regex window
   used here picked up a neighbouring personality's IONameMatch, so that needs
   reading properly rather than by text proximity.
3. If AppleARMPE is waiting on the VIC driver, the fix is upstream of the device
   model: it is about nub classes, not about emulating more hardware.
