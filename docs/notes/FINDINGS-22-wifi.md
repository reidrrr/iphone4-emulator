# 22 — Wi-Fi: an emulated BCM4329, with internet through QEMU's NAT

Apple's whole Wi-Fi stack runs: AppleIOPSDIO → IOSDIOFamily →
AppleBCMWLANBusInterfaceSDIO/AppleBCMWLANCore → wifid/configd → Settings and
Safari. It finds a network called "QEMU", joins it, gets an address by DHCP
(10.0.2.15), and browses. The real firmware (`4329b1/bachelor.bin`) is
downloaded into the emulated chip's RAM but not run. `hw/arm/bcm4329.c`
answers as that firmware would.

## Transport

- **IOP endpoint 3** (`s5l8930x_iop.c`, firmware task at iop_fw +0x18e0).
  0x200-byte messages: +0 opcode, +8 status (0 ok, 0x607 command timeout),
  +0xc SDHC base, +0x10 slot handle.
  - Ops 1–5: ping, start slot (the handle comes back at +0x10), stop, reset,
    bus parameters.
  - Op 6, SD command: index at +0x14, argument at +0x18, response
    +0x1c..+0x28.
  - Op 7, CMD53 transfer: argument at +0x30, block size at +0x36, block count
    at +0x38, then a segment count and inline {address, length} segments from
    +0x4c.
  - A write whose buffer starts with "DUUD" (0x44555544) carries several
    frames. Its first block lists each frame's block count from +8
    (zero-terminated). Dropping these starved the driver of TX credit.
- **Card interrupt:** the kernel reads an SDHCI-layout block at the `sdio` node
  (IRQ 38): status +0x30 bit 8, enables +0x34/+0x38 (`s5l8930x_sdio.c`).

## Card

- **Identity.** CCCR/FBR, and a CIS with MANFID 0x02d0:0x4329. Its VERS_1
  strings feed IOSDIOManufacturer, …Product, …ProductInfo0 and …ProductInfo1.
  The personality "N90 Bachelor - 4329b1 - Murata" needs Info0 to contain
  "s=B1" and Info1 to contain "P=N90" and "V=m"; otherwise the default C0
  personality asks for `4329c0/uno.bin`, which isn't installed.
- **Function 1.** Backplane window (0x1000a–c), chip clock CSR (0x1000e).
  - Backplane: chipcommon (chip 0x4329, rev 2), SB config space.
  - The ARM core is released through sbtmstatelow; RAM is 288 KB at 0.
  - The SDIO core is at 0x18011000: intstatus, hostintmask, mailboxes.
    "Firmware ready" is HMB_DATA_FWREADY in tohostmailboxdata.
- **Function 2.** SDPCM frames:
  - The frame tag is length and ~length, followed by an 8-byte header:
    sequence number, channel, data offset, and max sequence (TX credit).
  - The host stalls once its sequence number reaches the credit (its
    watchdog reason: "command Q stall"). The card sends empty frames that
    only carry new credit whenever the host is low.
- **Control.** BCDC ioctls, all logged under `BCM_DEBUG=1`:
  - Answered: `ver`, `cap` (must include "ap"), `cur_etheraddr`, `chanspec`
    and `chanspecs` (2.4 GHz channels 1–11), and `iscan`/`iscanresults`
    (a `wl_bss_info` v108 with SSID, rates and DS IEs).
  - Joining: SET_SSID leads to AUTH, ASSOC, LINK (flags 1) and SET_SSID
    events. BSSID, SSID, channel, RSSI, rate and BSS_INFO queries are
    answered. Everything else succeeds with zeroed output.
- **Events.** Sent on channel 1: BDC header, then Ethernet with type 0x886c,
  then bcmeth (OUI 00:10:18, subtype 1), then `wl_event_msg` v2
  (big-endian). Scan completion must come after the `iscan` reply;
  completing inside the request left scans "busy" (error 16).
- **Data.** Channel 2 carries a BDC header plus an Ethernet frame, going to
  and from a QEMU NIC (`-nic user`, added by `tools/run.sh`). The driver
  enables checksum offload (`toe`), so the card fills in TCP/UDP checksums on
  transmit; without that, slirp dropped every DNS query.

## Device tree

- `local-mac-address` for the SDIO and Bluetooth nodes is set to
  52:54:00:12:69:01 / 02 (iBoot copies it from syscfg; AppleBCMWLANCore won't
  start without it).
- The baseband node is hidden (`--hide=baseband`, which renames the node as
  well as blanking `compatible`, since IOKit also matches by name).
  MobileGestalt's HasBaseband is then false: no "Restore Needed" alert, and
  lockdownd logs `has_telephony: false`.

## Safety

The guest is an unpatched 2013 OS. It sits behind slirp's NAT, with no
inbound connections. The card drops packets addressed to 10.0.2.2, the path
slirp offers to the host's own localhost services. Use it for browsing, not
for real credentials: iOS 6.1.3 has the "goto fail" TLS bug. Modern HTTPS
sites (TLS 1.2 with AES-GCM and newer certificate chains) won't load; plain
HTTP and older TLS sites do.
