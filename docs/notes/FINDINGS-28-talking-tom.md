# 28 — Talking Tom: the microphone, and native JPEG decoding

> The host versions of Apple's routines described here (`hle_ca.c`) are not in
> this repository, because they follow Apple's code step by step. The emulator
> runs the originals instead.

## Frozen, then crashing: no microphone

Talking Tom listens all the time. Starting its input AudioQueue made
mediaserverd start the codec's input, and the HAL waited 5.2 s for the
input device to report it was running ("timed out waiting ... for property
[goin/glob/0]", "error starting IO on the active device"), every time. The
app does this on its main thread, so it froze, Core Animation fences timed
out both ways (`CoreAnimation: timed out fence` in backboardd, `failed to
receive fence reply` in the app), and it eventually crashed. It is not GL:
it did the same with the software compositor.

The input is AppleCDMA channel 27, from i2s0's RX FIFO at +0x38 (settings
0x500a4; the TX FIFO is +0x10). `s5l8930x_cdma.c` now takes "sources" as
well as sinks: a device-to-memory channel on a registered FIFO is paced
like playback (one data command at a time, at the codec's rate), and when
each command's time is up the source fills its buffer, which is written to
guest memory. `s5l8930x_i2s_record` supplies silence for now: QEMU's
CoreAudio backend only plays. With it, Tom starts, animates and reacts.

## Native JPEG decoding

Tom's animations are a full-screen JPEG per frame, and more than half of
the guest's instructions went to ImageIO's libjpeg ("cg_" build), mostly
Apple's NEON kernels, slow to emulate. Three now run natively
(`target/arm/tcg/hle_ca.c`, the same hook mechanism as the Core Animation
routines):

- `vec_ycc_bgrx_convert(cinfo, input_buf, input_row, output_buf, rows)`:
  JFIF YCbCr to BGRX (X = 255); width at cinfo + 0x70.
- `neon_h2v2_fancy_upsample(cinfo, compptr, input, output_ptr)`: libjpeg's
  triangle filter; downsampled_width at compptr + 0x28, max_v_samp_factor
  at cinfo + 0x138.
- `vec_jpeg_idct_islow_neon(consts, coef, quant, output_buf, output_col)`:
  checked against the original run in Unicorn on blocks captured from a
  real decode. Its int16 coefficient block and quantisation table are
  column-major, and the table carries 4 extra bits (x16); with those,
  libjpeg's integer "islow" IDCT matches to within 1. (Treating it as the
  AAN "ifast" IDCT, as its constants first suggested, was wrong.)

`HLE_JPEG_OFF=<mask>` (1 colour, 2 upsample, 4 IDCT) turns them off one by
one; that is how the IDCT was singled out.

Result: guest instructions for the same four pokes 2.37 G -> 1.59 G, frame
interval during an animation 165 ms -> 122 ms. What remains:

- Huffman decoding (`decode_mcu_optimized`, 20%): state-heavy, not done.
- The kernel (54%): each decoded frame goes into freshly allocated memory,
  so ~7,000 zero-fill page faults a second (~15,000 emulated kernel
  instructions each: exception entry, vm_fault, bzero, pmap). Making XNU's
  fault path cheaper is the lever there.
