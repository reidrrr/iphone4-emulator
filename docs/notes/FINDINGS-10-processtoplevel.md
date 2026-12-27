# Spike 10 — following the platform expert into processTopLevel

Still 17 registrations. But several of spike 09's open questions are now closed,
and two more of my own readings were wrong.

## What the virtual dispatch actually is

Spike 09 said `vtable+0x3c4` was `createNubs`. It is
**`IODTPlatformExpert::processTopLevel`**. Following the trace out of
`IODTPlatformExpert::configure`:

    configure            0x802650e0
      IOPlatformExpert::configure   0x802640cc   (looks up "top-level", returns)
      processTopLevel               0x802651b8
        AppleARMPlatform+0x6654                  <- deleteList()
        IODTFindMatchingEntries     0x80241f54
          IORegistryIterator::iterateOver

So the platform expert is executing the standard XNU path.

## The two AppleARMPE accessors

    AppleARMPlatform+0x6654  ->  ""                                       deleteList()
    AppleARMPlatform+0x6660  ->  "('chosen', 'memory', 'options', 'aliases')"  excludeList()

`deleteList()` returning "" is correct, not a bug: XNU's `IODTMatchNubWithKeys`
runs the key list through `OSUnserialize`, an empty string yields NULL, and the
match returns false. Nothing is deleted. (I briefly thought an empty list might
match everything and detach the whole tree; it does not.)

Note the literal resolves to 0x803dd89f, one byte before "AppleARMIODevice" at
0x803dd8a0 -- adjacent strings, easy to misread as an off-by-one. It is genuinely
the empty string.

## Call counts tell the story

    processTopLevel                   1
    IODTFindMatchingEntries           1     <- called once, not three times
    AppleARMPlatform+0x6654           1     <- deleteList
    AppleARMPlatform+0x6660           0     <- excludeList NEVER called
    IODTPlatformExpert::createNub     0
    IODTPlatformExpert::createNubs    0

`processTopLevel` should call `IODTFindMatchingEntries` three times: once for
deleteList, once for /cpus, once for the top level minus excludeList. It calls it
**once** and never reaches the excludeList pass.

The zero counts on createNub/createNubs are *not* evidence of failure:
`createNubs` is small enough to inline, and `createNub` is virtual so AppleARMPE's
override runs instead of the base. AppleARMPlatform does run continuously from
40.4% to 49.9% of the trace, which is consistent with it creating nubs.

## The device tree is not malformed

Worth ruling out explicitly, since a cycle in the registry plane would explain a
non-terminating recursive walk. A strict validator over the flattened tree --
checking every node header, every 32-byte property name, every length against
the file bounds -- consumes **71932 of 71932 bytes exactly, with zero issues**.
The odd-looking node name seen in an earlier spike is a node whose `name`
property is binary, not a parser desync.

## The matching requirement, read properly

Spike 09 quoted AppleS5L8930XIO's personality from a regex window that had
drifted into a neighbouring entry. Read correctly:

    AppleS5L8930XIO   IONameMatch "arm-io,s5l8930x"   IOProviderClass IOPlatformDevice
    AppleARMPL192VIC  IONameMatch "vic,pl192"         IOProviderClass AppleARMIODevice
    AppleS5L8930XWatchDogTimer  "wdt,s5l8930x"        AppleARMIODevice

So AppleS5L8930XIO needs an **IOPlatformDevice** nub, and everything else needs
**AppleARMIODevice** nubs that only AppleS5L8930XIO creates. Our `arm-io` node
carries `compatible = "arm-io,s5l8930x"`, which is what IONameMatch compares
against (via name/compatible/device_type/model), so the match ought to succeed.

## Where that leaves it

processTopLevel starts, does the deleteList pass, and never advances to the
top-level createNubs pass -- while AppleARMPE keeps running for another 9% of
the trace and ends in its interrupt-controller code. Either the first
`IODTFindMatchingEntries` never returns, or AppleARMPE's createNub override is
doing the work itself and blocking partway.

The likeliest shape, still unproven: AppleARMPE wants the interrupt controller
live before finishing, AppleARMPL192VIC cannot attach because it needs an
AppleARMIODevice nub, and only AppleS5L8930XIO creates those -- which cannot run
until the arm-io nub is registered. On real silicon that ordering resolves.

## Next

1. Instrument rather than infer: make the QEMU machine log guest writes to the
   PL192 (already known: only line 6) *and* correlate with AppleARMPlatform PCs,
   to see whether it is polling for the VIC driver.
2. Disassemble AppleARMPE's createNub override (its vtable slot, reachable from
   the 2.2M TBs it runs between 40.4% and 49.9%) and see which class it
   instantiates and where it stops.
3. Worth trying: give the `vic` node a `name` of "vic,pl192" as well as its
   compatible, in case the nub-side match is name-only.
