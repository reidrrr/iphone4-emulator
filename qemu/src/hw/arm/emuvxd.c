/*
 * Video decoding for the guest, on the host's VideoToolbox.
 *
 * The iPhone 4 decodes MPEG-4 and H.264 in its vxd block (AppleVXD375),
 * which isn't modelled. iOS reaches it through VideoToolbox's decoder
 * plugins (/System/Library/VideoDecoders/MP4VH2, H264H2), which do all the
 * CoreMedia work themselves and call eight functions of the private
 * AppleVXD375Framework for the decoding proper. libemuload replaces those
 * with libemuvxd's (helpers/emuvxd.c), which forward the bitstream here.
 * The picture comes back into a 4:2:0 bi-planar ('420v') buffer from the
 * plugin's pool, which the plugin hands on to VideoToolbox.
 *
 * Hypercalls (a0... as in s5l8930x_emu.c):
 *   OPEN    ret = handle, or 0
 *   INIT    a0 handle, a1 codec (1 MPEG-4, 2 H.264), a2 width, a3 height,
 *           a4 config, a5 its length: the stream's esds or avcC atom
 *   DECODE  a0 handle, a1 data, a2 length, a3 the frame's slot: ret 0
 *           when pictures are ready
 *   OUTPUT  a0 handle, a1 luma, a2 its bytes per row, a3 chroma (CbCr),
 *           a4 its bytes per row, a5 width | height << 16 of the buffer:
 *           the oldest ready picture into it (the calling process's
 *           memory); ret the slot of the frame it came from, ~0 for none
 *
 * Pictures come in decoding order, each tagged with the slot of the frame
 * it is: with B-frames (most H.264) that isn't the frame just sent, and the
 * plugin gives each picture its own frame's timestamp by that slot.
 *   CLOSE   a0 handle
 *
 * MPEG-4 without an esds: the plugin also puts the configuration (visual
 * object sequence and layer headers, up to the first VOP) in front of the
 * first frame, and one is made from that.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "target/arm/cpu.h"
#include "hw/arm/emuvxd.h"
#include <VideoToolbox/VideoToolbox.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>

#define VXD_MAX 16

typedef struct Vxd {
    uint32_t codec, w, h;
    GByteArray *cfg;                /* the stream's esds or avcC, if sent */
    CMVideoFormatDescriptionRef fmt;
    VTDecompressionSessionRef session;
    GQueue ready;                   /* pictures (VxdPicture), oldest first */
    uint64_t frames, failures;
} Vxd;

typedef struct VxdPicture {
    CVPixelBufferRef image;
    uint32_t slot;
} VxdPicture;

static Vxd *vxds[VXD_MAX];
int emuvxd_debug = -1;

static Vxd *vxd_get(uint32_t h)
{
    return h && h < VXD_MAX ? vxds[h] : NULL;
}

static void vxd_output(void *opaque, void *frame_refcon, OSStatus status,
                       VTDecodeInfoFlags flags, CVImageBufferRef image,
                       CMTime pts, CMTime dur)
{
    Vxd *v = opaque;

    if (status || !image) {
        v->failures++;
        return;
    }
    {
        VxdPicture *pic = g_new(VxdPicture, 1);

        pic->image = CVPixelBufferRetain(image);
        pic->slot = (uintptr_t)frame_refcon;
        g_queue_push_tail(&v->ready, pic);
    }
    v->frames++;
}

static void vxd_reset(Vxd *v)
{
    if (v->session) {
        VTDecompressionSessionInvalidate(v->session);
        CFRelease(v->session);
        v->session = NULL;
    }
    if (v->fmt) {
        CFRelease(v->fmt);
        v->fmt = NULL;
    }
    while (!g_queue_is_empty(&v->ready)) {
        VxdPicture *pic = g_queue_pop_head(&v->ready);

        CVPixelBufferRelease(pic->image);
        g_free(pic);
    }
}

/* an MPEG-4 descriptor: tag, length (always four bytes), body */
static void desc(GByteArray *b, uint8_t tag, const uint8_t *body, uint32_t n)
{
    uint8_t hdr[5] = { tag, 0x80 | ((n >> 21) & 0x7f), 0x80 | ((n >> 14) & 0x7f),
                       0x80 | ((n >> 7) & 0x7f), n & 0x7f };

    g_byte_array_append(b, hdr, 5);
    g_byte_array_append(b, body, n);
}

/* the esds box body for MPEG-4 Visual with decoder configuration @cfg */
static CFDataRef mpeg4_esds(const uint8_t *cfg, uint32_t n)
{
    g_autoptr(GByteArray) dsi = g_byte_array_new();
    g_autoptr(GByteArray) dcd = g_byte_array_new();
    g_autoptr(GByteArray) es = g_byte_array_new();
    g_autoptr(GByteArray) box = g_byte_array_new();
    static const uint8_t dcd_head[13] = {
        0x20,                           /* MPEG-4 Visual */
        0x11,                           /* visual stream */
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 /* buffer size, bit rates */
    };
    static const uint8_t es_head[3] = { 0, 1, 0 }, sl = 2, zero[4];

    desc(dsi, 0x05, cfg, n);
    g_byte_array_append(dcd, dcd_head, sizeof(dcd_head));
    g_byte_array_append(dcd, dsi->data, dsi->len);
    g_byte_array_append(es, es_head, sizeof(es_head));
    desc(es, 0x04, dcd->data, dcd->len);
    desc(es, 0x06, &sl, 1);
    g_byte_array_append(box, zero, 4);  /* version, flags */
    desc(box, 0x03, es->data, es->len);
    return CFDataCreate(NULL, box->data, box->len);
}

/* offset of the first start code 00 00 01 @code in @d, or -1 */
static int64_t find_code(const uint8_t *d, uint32_t n, uint8_t code)
{
    for (uint32_t i = 0; i + 3 < n; i++) {
        if (!d[i] && !d[i + 1] && d[i + 2] == 1 && d[i + 3] == code) {
            return i;
        }
    }
    return -1;
}

static bool vxd_start(Vxd *v, const uint8_t *d, uint32_t n)
{
    CFStringRef atom_key = CFSTR("esds");
    CFDataRef atom = NULL;
    CMVideoCodecType type;
    CFDictionaryRef atoms, ext = NULL, dst;
    VTDecompressionOutputCallbackRecord cb = { vxd_output, v };
    int32_t pf = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    CFNumberRef pfn;
    const void *k, *val;
    OSStatus st;

    if (v->codec == 1 && v->cfg && v->cfg->len) {
        type = kCMVideoCodecType_MPEG4Video;
        atom = CFDataCreate(NULL, v->cfg->data, v->cfg->len);
    } else if (v->codec == 1 && n >= 3 && !d[0] && !d[1] && (d[2] & 0xFC) == 0x80) {
        /*
         * H.263 ('h263', 's263' tracks): the MPEG-4 plugin decodes them as
         * codec 1, with no esds; each frame opens with H.263's 22-bit
         * picture start code (0000 0000 0000 0000 1000 00), not an MPEG-4
         * VOP. VideoToolbox decodes H.263 itself and needs no atom.
         */
        type = kCMVideoCodecType_H263;
    } else if (v->codec == 1) {
        int64_t vop = find_code(d, n, 0xB6);

        if (vop <= 0) {
            return false;               /* no configuration yet */
        }
        type = kCMVideoCodecType_MPEG4Video;
        atom = mpeg4_esds(d, vop);      /* from the headers in front */
    } else if (v->codec == 2 && v->cfg && v->cfg->len) {
        type = kCMVideoCodecType_H264;
        atom_key = CFSTR("avcC");
        atom = CFDataCreate(NULL, v->cfg->data, v->cfg->len);
    } else {
        return false;
    }
    if (atom) {
        k = atom_key;
        val = atom;
        atoms = CFDictionaryCreate(NULL, &k, &val, 1, &kCFTypeDictionaryKeyCallBacks,
                                   &kCFTypeDictionaryValueCallBacks);
        k = kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms;
        val = atoms;
        ext = CFDictionaryCreate(NULL, &k, &val, 1, &kCFTypeDictionaryKeyCallBacks,
                                 &kCFTypeDictionaryValueCallBacks);
        CFRelease(atoms);
        CFRelease(atom);
    }
    st = CMVideoFormatDescriptionCreate(NULL, type, v->w, v->h, ext, &v->fmt);
    if (ext) {
        CFRelease(ext);
    }
    if (st) {
        error_report("emuvxd: format description: %d", (int)st);
        return false;
    }
    pfn = CFNumberCreate(NULL, kCFNumberSInt32Type, &pf);
    k = kCVPixelBufferPixelFormatTypeKey;
    val = pfn;
    dst = CFDictionaryCreate(NULL, &k, &val, 1, &kCFTypeDictionaryKeyCallBacks,
                             &kCFTypeDictionaryValueCallBacks);
    st = VTDecompressionSessionCreate(NULL, v->fmt, NULL, dst, &cb, &v->session);
    CFRelease(dst);
    CFRelease(pfn);
    if (st) {
        error_report("emuvxd: decompression session (codec %u): %d",
                     v->codec, (int)st);
        vxd_reset(v);
        return false;
    }
    return true;
}

/* decode one frame: 0 when pictures are ready */
static uint32_t vxd_decode(Vxd *v, const uint8_t *d, uint32_t n, uint32_t slot)
{
    CMBlockBufferRef block = NULL;
    CMSampleBufferRef sample = NULL;
    size_t size;
    OSStatus st;

    /* the plugin ends each frame with a marker: 00 00 01 AF */
    if (v->codec == 1 && n >= 4 && !d[n - 4] && !d[n - 3] && d[n - 2] == 1 &&
        d[n - 1] == 0xAF) {
        n -= 4;
    }
    if (!v->session && !vxd_start(v, d, n)) {
        return 1;
    }
    size = n;
    st = CMBlockBufferCreateWithMemoryBlock(NULL, NULL, n, NULL, NULL, 0, n,
                                            0, &block);
    if (!st) {
        st = CMBlockBufferReplaceDataBytes(d, block, 0, n);
    }
    if (!st) {
        st = CMSampleBufferCreateReady(NULL, block, v->fmt, 1, 0, NULL, 1,
                                       &size, &sample);
    }
    if (!st) {
        st = VTDecompressionSessionDecodeFrame(v->session, sample, 0,
                                               (void *)(uintptr_t)slot, NULL);
    }
    if (!st) {
        VTDecompressionSessionWaitForAsynchronousFrames(v->session);
    }
    if (sample) {
        CFRelease(sample);
    }
    if (block) {
        CFRelease(block);
    }
    if (emuvxd_debug > 0 && (st || v->frames < 3 || v->frames % 300 == 0)) {
        fprintf(stderr, "emuvxd: frame of %u bytes: status %d, %" PRIu64
                " pictures, %" PRIu64 " failed\n", n, (int)st, v->frames,
                v->failures);
    }
    return st ? 2 : g_queue_is_empty(&v->ready) ? 1 : 0;
}

/* the oldest ready picture into the guest's planes (the caller's memory) */
static uint32_t vxd_copy_out(Vxd *v, CPUARMState *env, const uint32_t *a,
                             uintptr_t ra, uint32_t *fault)
{
    uint32_t bw = a[5] & 0xffff, bh = a[5] >> 16, plane, slot;
    uint32_t va[2] = { a[1], a[3] }, bpr[2] = { a[2], a[4] };
    VxdPicture *pic = g_queue_peek_head(&v->ready);
    CVPixelBufferRef frame;

    if (!pic || !bw || !bh) {
        return ~0u;
    }
    frame = pic->image;
    /* both planes writable first: the call is repeated after a fault */
    for (plane = 0; plane < 2; plane++) {
        uint32_t rows = plane ? bh / 2 : bh;

        if (!arm_guest_writable(env, va[plane], bpr[plane] * (rows - 1) + bw,
                                ra, fault)) {
            return ~0u;                 /* repeated once writable */
        }
    }
    CVPixelBufferLockBaseAddress(frame, kCVPixelBufferLock_ReadOnly);
    for (plane = 0; plane < 2; plane++) {
        const uint8_t *src = CVPixelBufferGetBaseAddressOfPlane(frame, plane);
        size_t sbpr = CVPixelBufferGetBytesPerRowOfPlane(frame, plane);
        size_t w = CVPixelBufferGetWidthOfPlane(frame, plane) * (plane ? 2 : 1);
        size_t h = CVPixelBufferGetHeightOfPlane(frame, plane);
        uint32_t rows = MIN(h, plane ? bh / 2 : bh), y;

        w = MIN(w, bw);
        for (y = 0; y < rows; y++) {
            arm_guest_write(env, va[plane] + y * bpr[plane], src + y * sbpr, w,
                            ra);
        }
    }
    CVPixelBufferUnlockBaseAddress(frame, kCVPixelBufferLock_ReadOnly);
    slot = pic->slot;
    g_queue_pop_head(&v->ready);
    CVPixelBufferRelease(frame);
    g_free(pic);
    return slot;
}

uint32_t emuvxd_hypercall(CPUARMState *env, uint32_t op, const uint32_t *a,
                          uintptr_t ra, uint32_t *fault)
{
    Vxd *v;
    uint32_t h;

    if (emuvxd_debug < 0) {
        emuvxd_debug = getenv("VXD_DEBUG") ? atoi(getenv("VXD_DEBUG")) : 0;
    }
    switch (op) {
    case EMUVXD_OP_OPEN:
        for (h = 1; h < VXD_MAX && vxds[h]; h++) {
        }
        if (h == VXD_MAX) {
            return 0;
        }
        vxds[h] = g_new0(Vxd, 1);
        return h;
    case EMUVXD_OP_INIT:
        v = vxd_get(a[0]);
        if (!v) {
            return 1;
        }
        vxd_reset(v);
        v->codec = a[1];
        v->w = a[2];
        v->h = a[3];
        if (v->cfg) {
            g_byte_array_free(v->cfg, true);
            v->cfg = NULL;
        }
        if (a[4] && a[5] && a[5] < 65536) {
            g_autofree uint8_t *cfg = g_malloc(a[5]);

            arm_guest_read(env, a[4], cfg, a[5], ra);
            v->cfg = g_byte_array_new();
            g_byte_array_append(v->cfg, cfg, a[5]);
        }
        if (emuvxd_debug > 0) {
            fprintf(stderr, "emuvxd: decoder %u: codec %u, %ux%u, config %u "
                    "bytes\n", a[0], a[1], a[2], a[3], a[5]);
        }
        return 0;
    case EMUVXD_OP_DECODE: {
        g_autofree uint8_t *d = NULL;

        v = vxd_get(a[0]);
        if (!v || !a[2] || a[2] > (16u << 20)) {
            return 2;
        }
        d = g_malloc(a[2]);
        arm_guest_read(env, a[1], d, a[2], ra);
        return vxd_decode(v, d, a[2], a[3]);
    }
    case EMUVXD_OP_OUTPUT:
        v = vxd_get(a[0]);
        return v ? vxd_copy_out(v, env, a, ra, fault) : ~0u;
    case EMUVXD_OP_CLOSE:
        v = vxd_get(a[0]);
        if (v) {
            vxd_reset(v);
            if (v->cfg) {
                g_byte_array_free(v->cfg, true);
            }
            g_free(v);
            vxds[a[0]] = NULL;
        }
        return 0;
    }
    return ~0u;
}
