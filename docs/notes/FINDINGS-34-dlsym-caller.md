# Bad Piggies crashed on launch: libemuload's dlsym lost the caller

Bad Piggies (1.6-era Unity 4.2 build, and the newer 1.7.0)
crashed about a second after Unity's "Initialize engine" line, on every
launch: SIGABRT in the old build, SIGSEGV at address 0 in the new one. It
ran on Sep 30 (FINDINGS-32 measured its menu). Sonic Dash (Unity too) was
fine. Not the cause: its saved data (uninstalled, fresh install), the
date, the camera/encoder/scaler/microphone switches (CAMERA=0 VENC=0
SCALE=0 MIC=0), the GL extension string.

## What the game does

Disassembled at the crash (frame 1, 0xc6637c in the 1.7.0 binary, ARM):
a call into a Thumb wrapper (0x142ce48) that calls a function pointer from
a table in `__bss` (0x1ab4350, slot +4). The table is filled at startup by

    dlsym(RTLD_NEXT, "AudioOutputUnitStart")
    dlsym(RTLD_NEXT, "AudioOutputUnitStop")
    dlsym(RTLD_NEXT, "AudioSessionInitialize")
    dlsym(RTLD_NEXT, "AUGraphStart")  ...

the game's own hooks around Core Audio (most likely the Everyplay SDK,
which records gameplay with its sound). The AudioOutputUnitStop slot was
NULL; Unity starts its audio right after engine init, and the call went
to 0.

## Why NULL

dyld's `dlsym(RTLD_NEXT, ...)` (and RTLD_SELF) searches from the image of
whoever called it, which it takes from the return address. libemuload
interposes dlsym (helpers/emuload.c, for EAGL's gli* names, the cameras
and the video encoder). Its wrapper ended in `return dlsym(handle,
symbol);`, and that only works if the compiler makes it a tail call (the
app's return address still in lr). Until the camera and encoder lookups
were added on Oct 2 it was one; with them inlined, the function needed a
frame (stack realignment, local buffers) and called dlsym with `bl`
(0x46b4 in the old build). From then on, every app's dlsym(RTLD_NEXT)
searched only the images loaded after libemuload: AudioToolbox's
functions weren't found. The CAMERA/VENC/... switches didn't help: it is
the code's shape, not what runs. dlopen has the same dependence
(@loader_path, @rpath resolved against the caller).

## Fix

`emuload_dlsym` asks a separate, non-inlined `emuload_dlsym_ours()` for
its own names and otherwise ends in
`__attribute__((musttail)) return dlsym(handle, symbol);`; `emuload_dlopen`
logs in a separate function and tail-calls dlopen the same way. musttail
makes the compiler refuse anything but a tail call, so later additions
can't break it again silently. Built code: `pop {r4, r5, r7, lr}; b
_dlsym` in both.

Installed with tools/mksystem.sh and `MODE=system tools/install.sh 3000`,
tried first on a clone of the NAND. Bad Piggies now reaches its title
screen (1.7.0 then shows "Everyplay SDK: This build has expired", the
game's own SDK; OK dismisses it). The NAND from before the fix is kept as
work/state/nand.img.before-dlsym-fix.

## Lock during Bad Piggies (FINDINGS-23, -27)

First run after the fix (game on screen,
Everyplay alert up, the game reporting "Music is off"): no mediaserverd
hang or kill. Then three runs with Bad Piggies 1.5.2 on its main menu
(1.7.0 needs Rovio's asset servers): none either (FINDINGS-35).
