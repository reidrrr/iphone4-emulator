# iPhone 4 emulator

Runs the full iOS 6.1.3 on an emulated iPhone 4, on a Mac with Apple silicon.
It is a new machine for [QEMU](https://www.qemu.org) that boots Apple's own
kernel and system from emulated flash storage, the way the real phone does.

<img src="docs/home-screen.png" width="300" alt="The iOS 6 home screen running in the emulator">

**This repository contains no Apple software and no decryption keys.** To run it
you need your own copy of the firmware and its keys. See [Setup](#setup).

## What works

- The home screen, Setup Assistant, Apple's apps, and settings that survive a
  restart
- Touch, the Home, Sleep and volume buttons, and the ring/silent switch, in a
  window drawn as an iPhone 4
- Graphics on the Mac's GPU, including 3D games at up to 60 fps
- Sound and the microphone
- Wi-Fi, through the Mac's connection
- Photos and video with the Mac's camera
- Hardware video decoding and encoding, done by the Mac
- Sleep and wake, shutdown, restart, and Erase All Content and Settings
- Installing your own unsigned apps. App Store downloads are encrypted for the
  Apple ID that bought them and won't open.

Not working: phone calls and cellular data, Bluetooth, the camera flash, and the
motion sensors (accelerometer, gyroscope, compass).

## When and how it was made

I made this for fun in September 2026, mostly between September 20 and 30, with
small additions and fixes in early October and December. It wasn't published
until the end of December, which is why the commits here are all recent. The
setup script is new too. Some of the installation steps had been done by hand, so
it was written in December to make this usable by anyone else.

Claude Code wrote the code, and I directed it. It kept a note for each step,
from the first instruction of Apple's bootloader to the last open bugs. They are
in [docs/notes](docs/notes) and are the best way to see how it works and what
went wrong along the way.

### Light Touch

[Light Touch](https://github.com/samhenrigold/LightTouchMac) by Sam Henri Gold is
a Mac app that emulates old iPhones, iPods and iPads, also on top of QEMU. It
supports far more devices and versions than this does, including the iPhone 4 on
iOS 6.1.3, and it is much easier to install. If you just want to use an old
iPhone, get that.

Because the two overlap today, here is the order things happened in:

| 2026 | Light Touch | This project |
|---|---|---|
| August 12 | [First release](https://github.com/samhenrigold/LightTouchMac/releases/tag/v1.0): iPod touch (2nd generation), iOS 3.1.3 | |
| September 11 | [1.0](https://github.com/samhenrigold/LightTouchMac/releases/tag/v1.0-2026.09.11): the same device and version | |
| September 20 | | Started: iPhone 4, iOS 6.1.3 |
| September 23 | | [Home screen](docs/notes/FINDINGS-21-home-screen.md), from emulated flash |
| September 27 | | [Graphics on the Mac's GPU](docs/notes/FINDINGS-26-gpu-path.md) |
| October 6 | [Adds the iPhone 4](https://github.com/samhenrigold/LightTouchMac/releases/tag/v1.0-2026.10.06), iOS 4.0 to 7.1.2 | |

So there was no iPhone 4 or iOS 6 emulation in Light Touch to copy from when this
was built. One idea did come from it: replacing the phone's graphics driver with
one that passes OpenGL calls to the Mac. The implementation here is separate. An
automated comparison of the two codebases found only short stretches in common,
such as the boilerplate every QEMU device has and declarations of Apple's public
functions.

## Setup

You need:

- a Mac with Apple silicon, Apple's command line tools (`xcode-select --install`)
  and [Homebrew](https://brew.sh)
- about 12 GB of free space
- `iPhone3,1_6.1.3_10B329_Restore.ipsw`, the iOS 6.1.3 firmware for the GSM
  iPhone 4, downloaded from Apple
- the decryption keys for that firmware. They aren't provided here, so please
  don't ask for them or post them in issues.

Then:

    brew install dmg2img glib libslirp meson ninja pixman pkgconf
    mkdir -p work && cp keys.example.txt work/keys.txt     # and fill it in
    ./setup.sh path/to/iPhone3,1_6.1.3_10B329_Restore.ipsw
    tools/run.sh

`setup.sh` downloads QEMU 11.0.0 from qemu.org and
[ANGLE](https://chromium.googlesource.com/angle/angle) (from an Electron
release), builds everything, and installs iOS on the emulated phone. All of it
goes in `work/`, which git ignores. If it stops, fix what it reports and run it
again. It skips what is already done.

Apple's iOS licence covers running iOS on Apple's own iOS devices. Whether you
may do this with your copy depends on where you live and is for you to judge.

## Using it

Click and drag to touch. The phone's buttons in the window work, and so do keys:

| Key | |
|---|---|
| H | Home |
| P | Sleep/Wake |
| = and - | Volume |
| M | Ring/silent switch |
| R | Turn the window, for landscape games |

Quit with ⌘Q and choose Shut Down, so that iOS can save its files. For Wi-Fi, join
the network called QEMU. iOS 6 has had no security updates for many years, so
don't type real passwords into it.

    tools/ipa.sh install APP.ipa       # also: list, uninstall BUNDLE_ID
    tools/touch.sh home                # drive the phone from a script
    tools/touch.sh shot out.png        # screenshot
    tools/shutdown.sh                  # shut the phone down

`tools/run.sh` takes its settings from the environment, for example `CAMERA=0`,
`MIC=0`, `AUDIO=none`, `NIC=none`, `HEADLESS=1`, `VERBOSE=1`. The comments in the
script explain them. The camera and microphone are only on while an app on the
phone uses them.

## How it works

The emulated hardware is in [qemu/src/hw/arm](qemu/src/hw/arm): the A4's interrupt
controller, timers, DMA and AES engine, flash storage, display, touchscreen,
audio, and Wi-Fi chip. The kernel is Apple's, unmodified.

A few things would be too slow or too large to emulate, so small libraries in
[helpers](helpers) run inside iOS and hand the work to the Mac: OpenGL ES (to
ANGLE, on Metal), video, the camera, and image scaling.

`setup.sh` changes your copy of the system in these ways:

- It adds those helpers and the app installer.
- It sends the system log to the console, and turns off the Bluetooth service.
- It creates the keys that protect the phone's storage, which Apple's restore
  process normally does.
- It changes one instruction in `lockdownd`, so that Setup skips activation. The
  emulated phone has no modem to activate with.
- The kernel starts with Apple's own debugging options that turn off code
  signature checks, because the helpers aren't signed by Apple. Unsigned apps can
  be installed for the same reason.

| | |
|---|---|
| `qemu/src` | New files, laid out as in QEMU's source tree |
| `qemu/qemu-11.0.0.patch` | Changes to QEMU's own files |
| `helpers` | Code that runs inside iOS |
| `tools` | Setup, running, and driving the phone |
| `tools/research` | Scripts used to study the firmware |
| `docs/notes` | Notes from building it |

Left out of this repository: anything from Apple, fast versions of a few Apple
routines that followed Apple's code too closely, and an app store client. Without
those routines, apps that decode many JPEGs and the `GL=0` mode are slower than
the notes say.

## Credits

- [QEMU](https://www.qemu.org), which this is built on
- [openiBoot](https://github.com/iDroid-Project/openiBoot) by the iDroid Project,
  whose A4 drivers documented the DMA controller, GPIO and display registers
- [Light Touch](https://github.com/samhenrigold/LightTouchMac), for the idea of
  forwarding OpenGL ES
- [ANGLE](https://chromium.googlesource.com/angle/angle) and the Khronos headers

## Licence

New code is GPL-2.0-or-later (see [LICENSE](LICENSE)). The patch to QEMU's own files
keeps the licence of each file it changes, and the Khronos headers in
`tools/research/khronos` are under the MIT licence.

iPhone, iOS and iPod touch are trademarks of Apple Inc. This project is not
affiliated with or endorsed by Apple.
