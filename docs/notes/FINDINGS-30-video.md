# 30 — Video decoding

Video played with sound and a black picture (Cut the Rope's intro). The
iPhone 4 decodes MPEG-4 and H.264 in its vxd block (driver AppleVXD375),
which isn't modelled. Now the host's VideoToolbox decodes it.

## How iOS 6 decodes video on this device

- VideoToolbox loads decoder plugins from `/System/Library/VideoDecoders`.
  Each one's `…Register` calls `VTRegisterVideoDecoder` if
  `AppleVXD375CheckPlatform()` returns 1. The iPhone 4 uses the "H2" ones:
  `MP4VH2` ('mp4v', 'h263', 's263') and `H264H2` ('avc1'). "H4" is VXD390.
- The plugins do all the CoreMedia and VideoToolbox work. They decode
  through eight functions of the private AppleVXD375Framework (read from
  their disassembly; they keep their symbol names):
  - `OpenConnection(&conn)`, `CloseConnection`, `TerminateDecoder`
  - `SetParameter(conn, 1, &callback)`, `(conn, 2, refcon)` (the plugin's
    state: its format description is at +4), `(conn, 3, pool)` (the
    session's pixel buffer pool, '420v'). 5 and 6 are for protected content.
  - `InitializeDecoder(conn, {codec: 1 MPEG-4 or 2 H.264, width, height, …})`
  - `GetParameter(conn, 7, {buffer, size})`: an input buffer of that size.
    `GetParameter(conn, 8, …)`: a capability flag.
  - `DecodeFrame(conn, {buffer, size, slot})`. MPEG-4: the plugin puts
    the VOL headers in front of the first frame and ends each frame with
    `00 00 01 AF`. H.264: the sample as stored (length-prefixed NALs).
  - `callback(refcon, slot, pixelBuffer, status)` → the plugin's
    DisplayCallBack → `VTDecoderSessionEmitDecodedFrame` with the frame
    refcon and flags it saved for that slot.
- Decoding runs in mediaserverd.

## The emulation

- **libemuload** (system image) weak-links AppleVXD375Framework, so it's
  loaded (and its functions interposable) in every process, and interposes
  the eight functions. When the host says it decodes video
  (`EMU_Q_VIDEO`), they go to `libemuvxd.dylib`, which is fetched from the
  host on first use like libemugl.
- **libemuvxd** (`helpers/emuvxd.c`): takes the stream's `esds` or `avcC`
  from the plugin's format description. Per frame, it sends the bitstream
  to the host, then for each picture ready: takes a pool buffer, has the
  host write the picture into its two planes, and calls the plugin's
  callback with that picture's slot. Synchronous: done before DecodeFrame
  returns.
- **Host** (`hw/arm/emuvxd.c`, hypercalls 0x20–0x24): one
  VTDecompressionSession per decoder, for 'mp4v' (esds; else made from the
  in-band VOL headers) or 'avc1' (avcC), output '420v'. Pictures are queued
  with the slot of the frame they are (passed as the source frame refcon).
  With B-frames they come in decoding order, and the plugin stamps each
  with its own frame's time by that slot. `VXD_DEBUG=1` logs sessions and
  frames.
- **Display:** Core Animation draws a '420v' frame from two textures, both
  `texImageIOSurface` on the same surface: plane 0 (Y, `GL_LUMINANCE`) and
  plane 1 (CbCr, `GL_LUMINANCE_ALPHA`). libemugl ignored the plane (whole
  surface, as BGRA: diagonal stripes). It now sends the plane's base,
  pitch and size, with formats 'L008', 'LA08' or 'RG08'.

## Checked

- Safari, test videos made with ffmpeg (`testsrc2`, 480x320, 30 fps,
  frame counter burned in), served over HTTP with byte ranges from the
  Mac's LAN address. (10.0.2.2 didn't connect from this sandboxed
  session.) MPEG-4 Part 2 and H.264 Main with B-frames: correct picture
  and colours; the counter only rises, in step with real time; no decode
  failures.
- Cut the Rope's intro (mp4v 480x320, esds 74 bytes) decoded in
  mediaserverd without failures. It only plays on the first entry after a
  fresh start, so it was seen decoding rather than on screen.

## Open

- H.263 ('h263', 's263': FaceTime-era): fixed, FINDINGS-35. (VideoToolbox
  on the Mac does decode it; the stream just never reached it.)
- "CoreAnimation: rendering error 500" once as Safari starts: fixed,
  FINDINGS-35 (an Apple-only texture parameter, GL_INVALID_ENUM in ANGLE).
