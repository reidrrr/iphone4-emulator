# The cameras

The iPhone 4's back and front cameras now work from the Mac's camera: the
Camera app's preview (both cameras, the front one mirrored), 5 MP photos
(640x480 from the front) saved to the Camera Roll with the phone's own
EXIF, and recording video (720p H.264 with AAC sound, encoded by the Mac's
VideoToolbox).

## How iOS 6 drives the camera

- Celestial (in mediaserverd) finds the camera with
  `FigLoadAspenCaptureDevices`: if the IOKit service `AppleH3CamIn` exists
  (the A4's ISP driver; the emulator has it), it dlopens
  `/System/Library/MediaCapture/H3ISP.mediacapture` (in the shared cache)
  and calls `H3ISPCaptureDeviceCreate(allocator, NULL, &device)`.
- That plugin drives the ISP (a processor running Apple firmware, behind a
  mailbox) through H3ISPServices and the driver. The emulator doesn't model
  the ISP: its mailbox commands time out ("ISP_waitCommunicationEnd").
- The device is a CMBaseObject (FigCaptureDevice class): properties
  `Clock`, `StreamArray`. Each stream (FigCaptureStream: `Start`, `Stop`)
  has `PortType` (back or front), `SupportedFormatsArray`, `FormatIndex`,
  `BufferQueue` (frames, as CMSampleBuffers), `StillImageBufferQueue` and
  `StillImageCaptureNow`, and dozens of tuning properties (exposure, focus,
  white balance, flash).
- Which format a preset uses comes from
  `MediaToolbox.framework/N90/AVCaptureSession.plist`: the photo preset
  streams the sensor's 2592x1936 '420f' at 15 fps and previews at 852x640;
  video presets are '420v'.

## What the emulator does

**A capture device of its own** (helpers/emucam.c, libemucam, fetched from
the host). libemuload redirects Celestial's dlsym of
`H3ISPCaptureDeviceCreate` to it. Two streams with the device plist's
formats, each size in both '420v' and '420f'; frames from a timer at the
format's rate into IOSurface-backed pixel buffers, which the host fills
(`EMU_CAM_FRAME`, hw/arm/emucam.c). Stills: the next frame, through the
still queue. Properties Celestial needs beyond the obvious, found by
logging every property request (`CAMERA_DEBUG=1`):

- `ColorPrimaries`, `TransferFunction`, `YCbCrMatrix`: without them it gives
  up and recreates the device, again and again (524 times in 20 s).
- Formats in both ranges: offered only '420v', the photo preset matched
  nothing and fell back to the first format (352x288).
- `AlternateOutputSizeLimits` is asked before the format is chosen: the
  limits are the largest format's.

**The host camera** (hw/arm/emucam.m): AVFoundation, the built-in camera
unless `CAMERA_DEVICE` names another, at 1280x720. It runs only while the
guest asks for frames: on with the first, off 2 s after the last, so the
camera light shows only while an app uses the camera. Each frame is cropped
to fill and turned as the phone's sensor would see the scene: the sensors
are landscape, and the phone turns their pictures by 90 degrees (and photos
say so, EXIF orientation 6), so the host's frame goes in turned the other
way. Celestial mirrors the front camera's preview itself; front photos are
unmirrored, as on the phone. `CAMERA_TEST=1`: a test card (red top,
gray steps left to right, colored bottom corners) instead of the camera,
which is how all of this was tested.

**The M2 scaler** (helpers/emuscale.c, hw/arm/emuscale.c). Celestial
scales the 5 MP frames to the preview (and thumbnails) with VideoToolbox,
on the A4's M2 scaler; its driver starts, and the first request waited
forever, so the preview never appeared. libemuload interposes the two
calls VideoToolbox makes, `IOSurfaceAcceleratorTransferSurface` and
`IOSurfaceAcceleratorBlitSurface` (src and dst rectangles), and the host
does the work: '420v', '420f', 'BGRA', '2vuy', 'yuvs', box filter down,
bilinear up, BT.601, and the Transform option (flips 1 and 2, of the
source; rotations 8, 0x10, 0x20). 2592x1936 to 640x852 takes 10 ms.
Celestial's preview scaling is asynchronous: the last three arguments are
a completion, `callback(refcon1, result, refcon2)`, which is called after
the work, in order, from a queue of its own. Without it the preview
stopped after six frames (the pool ran dry) and the Camera app's shutter
never opened: it opens on the first preview buffer
(`livesource_EnqueuePreviewBuffer` posts PreviewStarted).

**The JPEG unit.** Photos are encoded on the A4's JPEG unit, which the
emulator doesn't model either, so the device tree hides it (tools/run.sh,
`--hide=jpeg`) and AppleJPEGDriver doesn't start. Celestial's JPEG code
assumes the unit, and libemuload patches it in each process (4 bytes each,
checked first):

- `__initalizeService`, run once under pthread_once, finds no service and
  asks `__internalCheckSupportsDCTDownScaling`, which runs the same
  pthread_once and waits on itself: mediaserverd's recorder thread hung
  there (found with stackshots, `emu-stackshot=1`). The call is skipped.
- `FigAspenCreateJPEGFromCVPixelBuffer` gives up when the unit can't be
  opened, but encodes in software when the unit fails to encode; the first
  branch now goes to the second. A photo takes about 2 s.

Found by tracing mediaserverd with breakpoints (tools/research/lldb-trace.sh on the
shared cache, slid by the boot's slide from a stackshot): the photo path
reached the JPEG function and never returned; then returned an error
without trying software.

**Permission.** macOS attributes a process's use of the camera to the app
responsible for it: whatever app started the shell that started QEMU. The
first user test got a black preview, no camera light and no prompt: QEMU,
started from the Claude app's shell, asked for access in that app's name,
and no prompt came (the microphone had worked: that app already had it).
QEMU now runs as its own app: tools/boot.sh keeps a copy of the build in
work/qemu/build/iOS6Emulator.app (Info.plist with NSCameraUsageDescription
and NSMicrophoneUsageDescription, ad-hoc signed as local.ios6-emu) and
starts it through tools/emuapp/disclaim.c, which execs it with
responsibility disclaimed (posix_spawn, POSIX_SPAWN_SETEXEC: same process).
macOS then asks for "iOS 6 Emulator". The signature is ad hoc, so each new
build of QEMU is a new app to macOS and asks again. ANGLE is given by path
(EMUGL_ANGLE): it was found next to the build.

**Camera Roll thumbnails** came out garbled (each grid row squeezed in
twice, in magenta and green), while the photos themselves were fine. Not
the camera: Photos keeps thumbnails in 16-bit x1555 tables
(PhotoData/Thumbnails/*.ithmb: the test card's red band matched as x1555,
blue in the low bits, top bit unused), shown from 'L555' IOSurfaces, which
the GL forwarding uploaded as BGRA: two pixels read as one. emugl.c now
widens 'L555' surfaces, and texture uploads of the 16-bit types ANGLE has
no use for (UNSIGNED_SHORT_1_5_5_5_REV, 4_4_4_4_REV), to BGRA. The stored
thumbnails were right all along, so nothing needs remaking.

**Recording video.** VideoToolbox loads its encoders by name
(`VTLoadVideoEncoders`: dlopen, then dlsym of `<Name>EncoderRegister`);
the iPhone 4's is /System/Library/VideoEncoders/H264H2.videoencoder, which
registers an 'avc1' encoder driving the A4's video encoder (the
H3H264VideoEncoderDriver kext on the device tree's `venc` node; the
emulator doesn't model it). libemuload redirects the dlsym of
`H264H2EncoderRegister` to libemuvenc (helpers/emuvenc.c, fetched from the
host), which registers an encoder of the same class shape (taken from
H264H2's own tables, whose C++ names give the signatures): StartSession
declares '420v' and '420f' IOSurface buffers; EncodeFrame hands the frame's
planes to the host (hw/arm/emuvenc.c), where a real-time
VTCompressionSession encodes it (CompleteFrames: before the call returns);
the AVCC bytes come back and go out at once through
`VTEncoderSessionEmitEncodedFrame(session, frame, status, flags,
sampleBuffer)`, the first after a format description made from the
stream's avcC (`VTEncoderSessionCreateVideoFormatDescription`). The
preset's properties (ProfileLevel H264_Baseline_3_1, AverageBitRate
10.5 Mb/s, MaxKeyFrameIntervalDuration 1 s, and H264H2's private
FrameLevelRateControl and ConvergenceDurationForAverageDataRate) are
accepted; profile, bit rate and key frame interval reach the host. Sound is
AAC, as for Voice Memos. Measured: 6.96 s of the test card, 203 frames at
1280x720 (30 fps, none dropped), H.264 Baseline with AAC LC, the right way
up (its rotation tag), decoding cleanly on the Mac and playing back in
Photos (the host decoder, FINDINGS-30). `VENC=0` turns it off,
`VENC_DEBUG=1` logs it.

## Measured (on a clone, with the test card)

- Preview: back 2592x1936 at 15 fps scaled to 640x852 (rotated) in 10 ms
  per frame; front 640x480 at 30 fps, mirrored.
- Photos: 2592x1936 JPEG (98 KB of test card), EXIF Make Apple, Model
  iPhone 4, Software 6.1.3, Orientation 6; front 640x480. Shown upright in
  Photos; the thumbnail appears in about 2 s.
- The test suite: unchanged.

## Switches

`CAMERA=0` no cameras (Celestial's own plugin, and the ISP's timeouts);
`CAMERA_DEVICE=name`; `CAMERA_TEST=1`; `CAMERA_DEBUG=1` (every property);
`SCALE=0` (the M2 scaler's requests hang, as before); `SCALE_DEBUG=1`.
