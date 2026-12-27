# 23 — Sound: CS42L61 playback through CDMA and I2S to the host

System sounds (keyboard clicks, lock and unlock) and ringtone previews play
on the Mac through QEMU's audio backend. `tools/run.sh` uses CoreAudio;
`AUDIO=none` turns sound off, and `AUDIO=wav,path=out.wav` records it.

## Path

mediaserverd (VirtualAudio, "Device_Codec_Aspen") → the kernel's audio
engine → AppleCDMA channel 26 (i2s0 TX, FIFO 0x84500410, from the i2s0
`dma-channels` property) → i2s0 (`s5l8930x_i2s.c`) → audio backend. The
format is fixed at the codec's 44.1 kHz, 16-bit stereo.

## What it took

1. **AMC hidden** (`--hide=amc`). `amc,s5l8920x` is a hardware media codec.
   Its driver asserted, and every AAC sound failed with mediaserverd
   "Prime failed ('nope')". Without the device, AudioToolbox decodes AAC in
   software.
2. **Paced DMA, one command at a time** (`s5l8930x_cdma.c`). A CDMA
   channel whose FIFO has a registered "sink" (i2s0 TX) works through its
   command queue the way the hardware does:
   - Each 4096-byte data command lasts its playing time (23.2 ms). Its buffer
     is read when that time is up, because the audio server writes samples
     just ahead of the playback position.
   - Bit 8 of the flags means "interrupt when done", and the channel carries
     on into the next data command either way. The driver queues 16 commands
     with only the first flagged, and appends more while the channel runs.
   - The channel stops at the end marker (kind 0). START written while it
     runs (the driver's "kick" after queueing) is a no-op.

   The first version got this wrong in two ways that together made the
   audible jumps. Each kick restarted the transfer, so in-flight audio was
   lost. And a whole 16-command batch (372 ms) was paced as one unit and
   copied at its end, by which time the audio server had refilled the start
   of its buffer with newer audio.
3. **Jitter buffer on the host side** (`s5l8930x_i2s.c`). The guest delivers
   23 ms chunks on the virtual clock; CoreAudio pulls smaller pieces on its
   own clock.
   - Playback starts once about 116 ms is queued, and re-primes if the
     buffer ever runs dry mid-stream.
   - The tail is flushed when a sound ends.
   - Latency is trimmed if the buffer grows past 250 ms.
4. **Position registers.** On stop, AppleCDMA checks that the memory address
   register (+0x10) lies within the descriptor at +0x14, or panics with
   "CDMA stop with MAR 0x00000000 but command MA …". A paced transfer now
   reports its data descriptor there, and an address that moves through the
   buffer at the playback rate.
5. **Ring/silent switch.** The GPIO default was "silent": low is ring. With
   silent on, clicks and alerts are muted.

**Verification.**
- Test tone: a 12 s, 1 kHz sine served from the host over HTTP (the media
  stack needs byte ranges) and played in Safari. Recorded with the WAV
  backend, then fitted per 5 ms block. Result: 2,402 blocks, 0 phase
  discontinuities.
- CoreAudio: 827 periods (about 19 s) with 0 underruns, and the buffer
  steady around 80 ms (`I2S_DEBUG=1` logs underruns).
- Earlier checks, recorded to WAV: Nineteen keyboard clicks gave nineteen onsets
0.2 s apart, and ringtone previews (AAC) play at full level.

## Also

- **BTServer** crashed every ~13 s, because there's no Bluetooth chip on
  uart3. Hiding the Bluetooth node isn't an option: MobileGestalt derives
  the UniqueDeviceID from the Bluetooth address, and it came back NULL. The
  node is disabled instead (`--kill=bluetooth`, which keeps the address),
  and the system image sets BTServer's launchd `Disabled` key.
- **Tooling.**
  - `tools/screen.py` classifies screenshots (off, locked, spotlight, home)
    against reference crops in `tools/ref/`.
  - `touch.sh unlock` and `touch.sh springboard` use it, so they're safe to
    run from any state.

## Open

Microphone input: see "Microphone" below (i2s0 RX, channel 27: FINDINGS-28); headset and route detection, the
volume buttons' codec gain (volume is applied in software today), and a
Bluetooth chip model.

## Sample rates other than 44.1 kHz (Bad Piggies)

Apps can pick the hardware rate through their audio session. Bad Piggies
(Unity 4.2, FMOD) runs the hardware at 24 kHz with a 42.7 ms IO buffer
(`helpers/audioprobe.c` injected into the app: `AudioSessionGetProperty`
'chsr', 'chbd'; Flappy Bird stays at 44.1 kHz, 23.2 ms). The rate isn't in
the I2S or codec registers (written the same for both; codec writes logged
with `I2C_SLAVE_DEBUG=1`). It is the master clock: i2s0's
`function-mclk_frequency` is the clock controller's `'NCOf'`, and PMGR
+0x104 holds the bit clock, 64 per stereo frame (0x2b1100 = 44.1 kHz,
0x177000 = 24 kHz; `PMGR_DEBUG=1`). The I2S model was fixed at 44.1 kHz,
so a 24 kHz stream was consumed 1.84 times too fast. The kernel then logged
"audio client IO has fallen behind" about five times a second, and the
sound would have come out fast. Now the PMGR write sets the I2S rate
(`s5l8930x_i2s_set_rate`): DMA is paced at it and the host voice reopened
at it. After: 0 fall-behind messages.

## Resolved: mediaserverd killed when locking during Bad Piggies

No longer reproduces (three tries, FINDINGS-35). The original report:

Locking the phone while Bad Piggies' audio runs gets mediaserverd a hang
report and SIGKILL about 10 s later (then relaunched). Locking from the
home screen or during Flappy Bird is fine, and it isn't the rate bug above.
Stackshots (`emu-stackshot=1`, the Sleep press timed to land a shot in the
window) show SpringBoard's main thread in mach_msg inside
`FigPlayerFileCreate` (Celestial, from PhotoLibrary: the lock sound). It is
waiting on mediaserverd, whose threads all look idle (its real-time IO
thread is in its normal timed wait). The display comes back on as the call
fails. Why mediaserverd doesn't answer is still to be found. (The same
window also has CoreMotion in backboardd giving up on setting properties:
there are no motion sensors. It looks unrelated.)


## Microphone

i2s0's receive DMA (CDMA channel 27, `s5l8930x_i2s_record`) reads the Mac's
microphone through the audio backend. It runs at the codec's rate (the
master clock the playback uses) in 16-bit stereo, which QEMU resamples.

- **The Mac's microphone is opened only while the guest records.** The first
  receive transfer turns the input voice on, and 300 ms without one turns
  it off: macOS's microphone indicator shows only then. Recording starts
  with an emptied buffer, so nothing stale or delayed comes through.
- **audio/coreaudio.m had no input.** It now has one: an AudioQueue on the
  input device, which converts rate and channels itself (each app's audio
  session sets the hardware rate), filling the voice's ring as SDL's
  backend does. It needs AudioToolbox and CoreFoundation (meson.build).
- **Bluetooth headphones are skipped.** Recording from AirPods switched them
  to their headset profile: input and output both went to 24 kHz, and
  playback was call quality while Talking Tom (which listens all the time)
  was open. When the default input is Bluetooth, the built-in microphone
  is used instead, chosen afresh each time recording starts.
  `MIC_DEVICE=default` uses the default input regardless.
- **Stereo frames; iOS keeps the left.** The audio session reports one input
  channel (helpers/audioprobe.c), but the receive FIFO carries 16-bit
  stereo frames and iOS takes the left sample of each. Delivered as mono,
  it took every other sample: speech at double speed ("helium"), half of
  it gone. (Channel 27's settings, 0x500a4, say 2-byte elements against
  transmit's 4: that is the FIFO's width, not the frame's.)
- **Each receive buffer is filled ahead of the guest.** CDMA writes a
  command's buffer when the command before it starts, so the audio server,
  which reads just behind the DMA position, never sees a page from the
  previous lap of the ring. Recording starts with three transfers of
  silence so the host stays that far ahead.
- **The level is set automatically, for any microphone (`MIC_GAIN=dB` fixes
  it).** iOS raises the microphone with a gain control of its own, tuned
  for the iPhone 4's quiet capsule: about 7-10x for speech, still 1.5x for
  loud noise. The Mac's built-in microphone arrives at line level, so
  unscaled every word clipped; other microphones differ by tens of dB. The
  loudness of speech (10 ms blocks 12 dB above the noise floor, averaged
  over 0.5 s at first and 3 s after) is brought to -44 dBFS, with a
  limiter at -12 dBFS for sudden sounds and dithered rounding. Room noise
  between words doesn't move it. Measured through the live path with
  synthetic speech, with the target at -40 dBFS: the Mac's microphone
  settled at -19.3 dB, one 20 dB quieter at +0.5, one overloaded at -27.1,
  each within a second; all three delivered the same level, and iOS
  recorded it about 10x louder, peaking at full scale (one clipped
  sample). In this range iOS's gain is fixed (4 dB less in gave 5 dB less
  out), so the target went 4 dB lower for headroom: -23, -3.5 and -31 dB,
  recordings peaking near -5 dBFS.
- **Play-and-record shares one ring between both directions (the crackle).**
  Voice Memos, Talking Tom and any PlayAndRecord session run transmit (CDMA
  26) and receive (27) over the same 16 buffers: on the phone one I2S clock
  plays each sample and writes the microphone's over it in the same
  instant. The whole-command model broke that: recording a command at its
  start (and the next ahead) put microphone audio over output not yet
  played, which reached the speaker (Voice Memos seemed to "repeat" you),
  and the server's next output (silence) over input not yet read.
  Recordings were 70% zeros, a gap in every 23 ms command: words survived
  only as a crackle in their rhythm. Now an in-place recording writes its
  command gradually, 2 ms ahead of the position every 1 ms, and a playing
  channel takes the samples it hasn't played yet before they are
  overwritten (s5l8930x_cdma.c, cdma_duplex_catchup). Measured with the
  noise feed: no zeros, every 10 ms window continuous, nothing of the
  microphone in the output; Voice Memos' AAC file continuous throughout.
  Plain recording (no playback) keeps the whole-command path.

  The two directions needn't be in step. The audio server queues a single
  receive command at first; the channel ran out and was restarted 30 ms
  later, and from then on trailed transmit by 1.3 commands. Each side
  still reads or writes at its own position (on the phone too), so a
  receive buffer anywhere in a playing channel's ring counts as in place
  (cdma_shared_ring). Matching only the current or next command first
  missed that offset, fell back to the whole-command path, and left a
  lighter crackle. Measured through the live microphone path
  (`COREAUDIO_IN_FILE=x.wav` swaps what the Mac's microphone heard for a
  file, at the microphone's own pace): a 1 kHz tone clean for 8 s, noise
  continuous after the first second. `CDMA_DUPLEX_DEBUG=1` logs how far
  the in-place writes trailed the position (at most 63 frames, under the
  2 ms lead). Left: a few jumps in the first second, and about 0.2 s of
  the recording audible in the output as it stops.
- **`MIC=0`:** no input voice at all; the guest records silence, as before.
- **`I2S_DEBUG=1`:** logs "microphone on/off", and once a second the bytes
  delivered, the loudest sample, and reads the host couldn't fill.
- **Testing without a microphone:** `I2S_MIC_FILE=x.wav` (16-bit mono,
  44.1 kHz) feeds a file instead (`COREAUDIO_IN_FILE` does so inside the
  live path; `I2S_NO_SPEAKER=1` opens no output, so a test plays nothing), and `I2S_DUMP=prefix` writes what goes
  out and in (prefix.tx, prefix.rx: raw 16-bit stereo).
  helpers/recprobe.dylib, injected into an app, records 8 s with an
  AudioQueue and logs the samples, so what iOS recorded can be compared
  with what was fed. With random noise (unique at every offset) the
  recording followed the feed sample for sample: no gaps or repeats.
  Repetitive material (looped speech) matched at wrong offsets and looked
  like jumps; don't use it for that. Record in both categories: 'reca'
  (record only) and 'plar' (PlayAndRecord) take different paths here.

Measured with Talking Tom on a clone:

- 180,224 bytes/s (44.1 kHz stereo 16-bit is 176,400), no short reads;
- the built-in microphone's room noise peaks at 1,500-3,800 (silence is 0);
- AirPods stayed at 48 kHz while it listened;
- the microphone went off 300 ms after Home;
- the suite (AUDIO=none, so a silent input) was unchanged.

## Audio/video sync

Sound seemed to come a little after the picture, so there is a way to
measure it. **AV Sync** (helpers/avsync.c in helpers/testapp/main.c's app;
tools/mkavsync.sh builds work/state/AVSync.ipa) is a black OpenGL ES view drawn
from a CADisplayLink that flashes white for 6 frames once a second, and on
the same frame starts a click (5 ms of 2 kHz square wave at -12 dBFS)
through RemoteIO, which is how games play sound (OpenAL sits on it), in the
MediaPlayback category so the ring/silent switch doesn't mute it. iOS
applies its volume to the samples, so the emulator takes anything above
digital silence after 100 ms of it as the click: any volume but mute.

The emulator stamps each with the host's uptime clock while logging is on
(util/avsync.c; machine property `avsync-log`: a file, or `off`):

- **picture:** the frame reaches QEMU's window (`s5l8930x_fb_draw`, centre
  pixel turning white). The Mac shows it a frame or two later; not measured.
- **phone:** a click in a DMA transfer to the I2S, backdated by its place in
  the transfer (CDMA hands a transfer over once its time has played).
- **emulator:** the click leaves the I2S jitter buffer for QEMU's audio.
- **mac:** the time CoreAudio says the buffer holding it reaches the output
  device (`inOutputTime`), plus once per device its reported latency
  (device and stream). Bluetooth headphones report less than they add.

tools/avsync.sh switches the log on for 15 s (`EMU_MON_PORT` for an
emulator on another monitor port), pairs each flash with the nearest click
events within half a second, and prints each stage and the medians. The
log stays in work/state/avsync.log.

Testing it without a sound: `COREAUDIO_OUT_DEVICE=name` plays on the
output device whose name contains it (not the default) and
`COREAUDIO_OUT_SILENT=1` gives it silence, so a clone has a real device's
timing (the Mac's speakers) and makes no noise.

### Measured, and made shorter

On a clone, the Mac's speakers, flash to click (medians):

| stage | before | after |
|---|---|---|
| in the phone (RemoteIO, mixer, DMA) | +12 | +6 to +14 |
| the emulator's jitter buffer | +82 | +11 to +13 |
| QEMU's and macOS's output buffers | +60 | +20 to +25 |
| the device's reported latency | +16 | +16 |
| **total** | **+172 ms** | **+46 to +57 ms** |

Where it went:

- **The jitter buffer primed 116 ms** before playing (I2S_PREBUF), sized
  for the worst case, and the DMA handed over whole 4096-byte commands
  (23 ms) once each had played. Measured (`I2S_JITTER=1`: every 5 s the
  longest gaps between the guest's transfers and the host's pulls, the
  buffer's range, its corrections), it never fell below 58 ms: idle
  weight.
- **QEMU's output buffer** was four 11.6 ms device periods, refilled to
  the top every 10 ms: 35-46 ms queued at all times.

What changed:

- **The DMA hands samples over every 2 ms as their time passes**
  (`cdma_play_tick`, `CDMA_PLAY_TICK_US`), not per command. The in-place
  duplex path's early copies still apply (`cdma_take_early` fills the
  same shadow).
- **QEMU's output** (tools/run.sh): periods of 5.8 ms
  (`out.buffer-length=5805`), refilled every 4 ms (`timer-period=4000`),
  and room for eight (`out.buffer-count=8`), of which the phone keeps only
  two filled (`hw_target`), more after a gap. `AUDIO_LOW_LATENCY=0`: QEMU's
  defaults.
- **The jitter buffer** (s5l8930x_i2s.c) keeps about 4 ms of slack after
  each refill (`I2S_MARGIN_MS`), measured each second as the least left;
  above it, single frames are dropped as they go out, below, repeated (a
  23 us frame at a time, inaudible: this also absorbs the drift between
  the virtual clock and the device's). The host's fill level grows by a
  period whenever the device finds too little to play (`audio_out_starved`,
  counted by the CoreAudio backend: an audible gap each) while the guest
  is still playing, and comes back down 1 ms every 5 s without one.
- **macOS's timer coalescing** (hw/arm/emuhost.m). With the buffers small,
  Sonic Dash still caused gaps: QEMU's 4 ms audio timer, and the DMA's,
  woke 12-24 ms late, while the main loop thread sat idle in select() (a
  sample of the process; no lock waits in `sync-profile`). macOS was
  coalescing the process's timers. The emulator now holds an
  `NSProcessInfo` activity (user-initiated, latency-critical: no App Nap)
  and its main loop thread is QoS user-interactive. The longest pull gap
  in Sonic Dash went from 24 ms to about 14, and its loading no longer
  caused a single gap (before: three to five, each raising the level).
  This affects every timer, so the display and the guest's clocks benefit
  too; the suite was unchanged (boot 15 s, flick 17.5 fps, Flappy 58,
  Tom 8.2, Sonic 27). `EMU_APP_NAP=1` turns it off.

Checked: AV Sync in PlayAndRecord (`AVSYNC_CFLAGS=-DAVSYNC_CATEGORY=
0x706c6172`, the duplex in-place path) with the phone's output dumped
(`I2S_DUMP`): every click intact, 220 samples, evenly spaced; 45 ms flash
to click. Boot and app switches still cause the odd gap (iOS's own audio
server stalls under the emulated load: up to 30 ms without samples), which
raises the level for a minute.

What's left is mostly not the emulator's: the phone's own pipeline (RemoteIO
buffers of 23 ms, as on the phone), one device period being played, the
device's latency, and the Mac drawing the frame a frame or two after the
window gets it. Bluetooth headphones add their own 150-250 ms, which no
setting here changes.

An AudioQueue in the test app played nothing: its callbacks ran, every
call succeeded, and the phone sent the I2S digital silence, even for a
continuous tone, in MediaPlayback or SoloAmbient. Not looked into: the
user has heard AudioQueue playback (Voice Memos) work, so it may be this
app's own use of it.
