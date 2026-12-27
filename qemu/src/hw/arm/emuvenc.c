/*
 * H.264 encoding for the guest, on the host's VideoToolbox (the guest side
 * is helpers/emuvenc.c, a VideoToolbox encoder in place of H264H2's, which
 * drives the A4's video encoder: the emulator doesn't model it).
 *
 *   OPEN    a[0] width | height << 16, a[1] average bit rate (0: default),
 *           a[2] key frame interval in frames (0: default), a[3] profile
 *           (0 baseline, 1 main, 2 high): a handle, or ~0
 *   ENCODE  a[0] handle, a[1] the frame (a guest surface, as hw/arm/
 *           emuscale.c takes them: '420v' or '420f'), a[2] its size, a[3]
 *           and a[4] its time (value low, high), a[5] timescale | force key
 *           frame << 31: the bytes of the encoded frame (AVCC: 4-byte
 *           lengths), 0 if it was dropped, ~0 on error; bit 31 set for a
 *           key frame
 *   OUTPUT  a[0] handle, a[1] buffer, a[2] size: copies the encoded frame
 *           out and forgets it
 *   FORMAT  a[0] handle, a[1] buffer, a[2] size: the stream's avcC (its
 *           SPS and PPS): its size, 0 before the first frame
 *   CLOSE   a[0] handle
 *
 * Each frame is encoded before ENCODE returns (the session is real time
 * and told to complete the frame), so the guest emits it at once.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "target/arm/cpu.h"
#include "hw/arm/emuvenc.h"
#include <VideoToolbox/VideoToolbox.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>

#define VENC_MAX    4

typedef struct {
    uint32_t format, width, height, planes;
    uint32_t va[3], bpr[3];
    uint32_t x, y, w, h;
} VencSurface;

typedef struct Venc {
    VTCompressionSessionRef session;
    CVPixelBufferPoolRef pool;
    uint32_t pool_fmt;
    int w, h;
    uint8_t *out;               /* the last frame encoded, AVCC */
    size_t out_len;
    bool out_key, have_out;
    CFDataRef avcc;
    uint32_t frames, failures;
} Venc;

static Venc *vencs[VENC_MAX];

static Venc *venc_get(uint32_t h)
{
    return h < VENC_MAX ? vencs[h] : NULL;
}

static void venc_output(void *refcon, void *frame_refcon, OSStatus status,
                        VTEncodeInfoFlags flags, CMSampleBufferRef sb)
{
    Venc *v = refcon;
    CMBlockBufferRef bb;
    CFArrayRef att;
    CMFormatDescriptionRef fd;

    if (status || !sb || (flags & kVTEncodeInfo_FrameDropped)) {
        if (status) {
            v->failures++;
        }
        return;
    }
    bb = CMSampleBufferGetDataBuffer(sb);
    if (!bb) {
        return;
    }
    g_free(v->out);
    v->out_len = CMBlockBufferGetDataLength(bb);
    v->out = g_malloc(v->out_len ? v->out_len : 1);
    CMBlockBufferCopyDataBytes(bb, 0, v->out_len, v->out);
    v->out_key = true;
    att = CMSampleBufferGetSampleAttachmentsArray(sb, false);
    if (att && CFArrayGetCount(att)) {
        CFDictionaryRef d = CFArrayGetValueAtIndex(att, 0);
        CFBooleanRef not_sync = CFDictionaryGetValue(d, kCMSampleAttachmentKey_NotSync);

        v->out_key = !(not_sync && CFBooleanGetValue(not_sync));
    }
    v->have_out = true;
    fd = CMSampleBufferGetFormatDescription(sb);
    if (fd && !v->avcc) {
        CFDictionaryRef atoms = CMFormatDescriptionGetExtension(fd,
            kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
        CFDataRef avcc = atoms ? CFDictionaryGetValue(atoms, CFSTR("avcC")) : NULL;

        if (avcc) {
            v->avcc = CFRetain(avcc);
        }
    }
}

static void set_num(VTCompressionSessionRef s, CFStringRef key, int32_t n)
{
    CFNumberRef v = CFNumberCreate(NULL, kCFNumberSInt32Type, &n);

    VTSessionSetProperty(s, key, v);
    CFRelease(v);
}

static uint32_t venc_open(const uint32_t *a)
{
    int w = a[0] & 0xffff, h = a[0] >> 16, slot;
    CFStringRef profile = a[3] == 2 ? kVTProfileLevel_H264_High_AutoLevel :
                          a[3] == 1 ? kVTProfileLevel_H264_Main_AutoLevel :
                                      kVTProfileLevel_H264_Baseline_AutoLevel;
    Venc *v;
    OSStatus st;

    if (w < 16 || h < 16 || w > 4096 || h > 4096) {
        return ~0u;
    }
    for (slot = 0; slot < VENC_MAX && vencs[slot]; slot++) {
    }
    if (slot == VENC_MAX) {
        return ~0u;
    }
    v = g_new0(Venc, 1);
    v->w = w;
    v->h = h;
    st = VTCompressionSessionCreate(NULL, w, h, kCMVideoCodecType_H264, NULL, NULL,
                                    NULL, venc_output, v, &v->session);
    if (st) {
        error_report("emuvenc: no H.264 encoder (%d)", (int)st);
        g_free(v);
        return ~0u;
    }
    VTSessionSetProperty(v->session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    VTSessionSetProperty(v->session, kVTCompressionPropertyKey_AllowFrameReordering,
                         kCFBooleanFalse);
    VTSessionSetProperty(v->session, kVTCompressionPropertyKey_ProfileLevel, profile);
    set_num(v->session, kVTCompressionPropertyKey_AverageBitRate,
            a[1] ? a[1] : 10000000);
    set_num(v->session, kVTCompressionPropertyKey_MaxKeyFrameInterval, a[2] ? a[2] : 30);
    VTCompressionSessionPrepareToEncodeFrames(v->session);
    vencs[slot] = v;
    return slot;
}

static void venc_close(uint32_t slot)
{
    Venc *v = venc_get(slot);

    if (!v) {
        return;
    }
    VTCompressionSessionInvalidate(v->session);
    CFRelease(v->session);
    if (v->pool) {
        CVPixelBufferPoolRelease(v->pool);
    }
    if (v->avcc) {
        CFRelease(v->avcc);
    }
    g_free(v->out);
    g_free(v);
    vencs[slot] = NULL;
}

/* a host pixel buffer of the guest's frame */
static CVPixelBufferRef venc_frame(Venc *v, CPUARMState *env, const VencSurface *s,
                                   uintptr_t ra)
{
    CVPixelBufferRef pb = NULL;
    OSType fmt = s->format == 0x34323066 ?
                 kCVPixelFormatType_420YpCbCr8BiPlanarFullRange :
                 kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;

    if (!v->pool || v->pool_fmt != fmt) {
        CFMutableDictionaryRef a = CFDictionaryCreateMutable(NULL, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFNumberRef n;
        int32_t i;

        if (v->pool) {
            CVPixelBufferPoolRelease(v->pool);
            v->pool = NULL;
        }
        i = fmt;
        n = CFNumberCreate(NULL, kCFNumberSInt32Type, &i);
        CFDictionarySetValue(a, kCVPixelBufferPixelFormatTypeKey, n);
        CFRelease(n);
        n = CFNumberCreate(NULL, kCFNumberSInt32Type, &v->w);
        CFDictionarySetValue(a, kCVPixelBufferWidthKey, n);
        CFRelease(n);
        n = CFNumberCreate(NULL, kCFNumberSInt32Type, &v->h);
        CFDictionarySetValue(a, kCVPixelBufferHeightKey, n);
        CFRelease(n);
        CVPixelBufferPoolCreate(NULL, NULL, a, &v->pool);
        CFRelease(a);
        v->pool_fmt = fmt;
    }
    if (!v->pool || CVPixelBufferPoolCreatePixelBuffer(NULL, v->pool, &pb)) {
        return NULL;
    }
    CVPixelBufferLockBaseAddress(pb, 0);
    for (int p = 0; p < 2; p++) {
        uint8_t *dst = CVPixelBufferGetBaseAddressOfPlane(pb, p);
        size_t dbpr = CVPixelBufferGetBytesPerRowOfPlane(pb, p);
        uint32_t rows = MIN((uint32_t)(p ? v->h / 2 : v->h), p ? s->height / 2 : s->height);
        uint32_t n = MIN((uint32_t)v->w, s->width);

        for (uint32_t y = 0; y < rows; y++) {
            arm_guest_read(env, s->va[p] + y * s->bpr[p], dst + y * dbpr, n, ra);
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    return pb;
}

static uint32_t venc_encode(CPUARMState *env, const uint32_t *a, uintptr_t ra)
{
    Venc *v = venc_get(a[0]);
    VencSurface s;
    CVPixelBufferRef pb;
    CMTime pts;
    CFDictionaryRef props = NULL;
    OSStatus st;

    if (!v || a[2] != sizeof(s)) {
        return ~0u;
    }
    arm_guest_read(env, a[1], &s, sizeof(s), ra);
    if ((s.format != 0x34323076 && s.format != 0x34323066) || s.planes != 2) {
        return ~0u;
    }
    pb = venc_frame(v, env, &s, ra);
    if (!pb) {
        return ~0u;
    }
    pts = CMTimeMake((int64_t)((uint64_t)a[4] << 32 | a[3]), a[5] & 0x7fffffff);
    if (a[5] >> 31) {
        const void *k = kVTEncodeFrameOptionKey_ForceKeyFrame, *val = kCFBooleanTrue;

        props = CFDictionaryCreate(NULL, &k, &val, 1, &kCFTypeDictionaryKeyCallBacks,
                                   &kCFTypeDictionaryValueCallBacks);
    }
    v->have_out = false;
    st = VTCompressionSessionEncodeFrame(v->session, pb, pts, kCMTimeInvalid, props,
                                         NULL, NULL);
    if (props) {
        CFRelease(props);
    }
    CVPixelBufferRelease(pb);
    if (st) {
        return ~0u;
    }
    VTCompressionSessionCompleteFrames(v->session, pts);
    v->frames++;
    if (!v->have_out) {
        return 0;
    }
    return (uint32_t)MIN(v->out_len, 0x7fffffffu) | (v->out_key ? 0x80000000u : 0);
}

uint32_t emuvenc_hypercall(CPUARMState *env, uint32_t op, const uint32_t *a,
                           uintptr_t ra, uint32_t *fault)
{
    Venc *v;

    switch (op) {
    case EMUVENC_OP_OPEN:
        return venc_open(a);
    case EMUVENC_OP_ENCODE:
        return venc_encode(env, a, ra);
    case EMUVENC_OP_OUTPUT:
        v = venc_get(a[0]);
        if (!v || !v->have_out || a[2] < v->out_len) {
            return ~0u;
        }
        if (!arm_guest_writable(env, a[1], v->out_len, ra, fault)) {
            return ~0u;
        }
        arm_guest_write(env, a[1], v->out, v->out_len, ra);
        v->have_out = false;
        return v->out_len;
    case EMUVENC_OP_FORMAT: {
        uint32_t n;

        v = venc_get(a[0]);
        if (!v || !v->avcc) {
            return 0;
        }
        n = CFDataGetLength(v->avcc);
        if (a[2] < n) {
            return n;
        }
        if (!arm_guest_writable(env, a[1], n, ra, fault)) {
            return ~0u;
        }
        arm_guest_write(env, a[1], CFDataGetBytePtr(v->avcc), n, ra);
        return n;
    }
    case EMUVENC_OP_CLOSE:
        venc_close(a[0]);
        return 0;
    }
    return ~0u;
}
