/*
 * libemuvenc: the iPhone 4's H.264 encoder (recording video), on the host.
 *
 * VideoToolbox loads /System/Library/VideoEncoders/H264H2.videoencoder and
 * calls its H264H2EncoderRegister (dlopen, dlsym), which registers an
 * 'avc1' encoder driving the A4's video encoder through the
 * H3H264VideoEncoderDriver kext. The emulator doesn't model that hardware,
 * so libemuload redirects the dlsym to emuvenc_H264H2EncoderRegister here
 * (served from the host, like libemugl), which registers this encoder
 * instead: each frame goes to the host's VideoToolbox (hw/arm/emuvenc.c),
 * and comes back as H.264 (AVCC) to be emitted at once.
 *
 * A VTVideoEncoder (from H264H2's own class): a CMBaseObject (Finalize,
 * CopyProperty, SetProperty) with StartSession(encoder, session,
 * dimensions, allocator), EncodeFrame(encoder, frame, pixelBuffer, pts,
 * duration, frameProperties, &infoFlags), CompleteFrames(encoder, until),
 * CopySupportedPropertyDictionary, SetProperties and
 * CopySerializableProperties. Frames go out through
 * VTEncoderSessionEmitEncodedFrame(session, frame, status, infoFlags,
 * sampleBuffer), with the format description that
 * VTEncoderSessionCreateVideoFormatDescription makes from the stream's
 * avcC.
 */
#include <stddef.h>
#include <stdint.h>
#include "emu.h"

typedef const void *CFTypeRef;
typedef const void *CFStringRef;
typedef const void *CFAllocatorRef;
typedef void *CFMutableDictionaryRef;
typedef long CFIndex;
typedef int32_t OSStatus;
typedef void *CVPixelBufferRef;
typedef struct { int64_t value; int32_t timescale; uint32_t flags; int64_t epoch; } CMTime;
typedef struct { CMTime duration, pts, dts; } CMSampleTimingInfo;

extern const CFAllocatorRef kCFAllocatorDefault, kCFAllocatorMalloc;
extern const CFTypeRef kCFBooleanTrue;
extern const char kCFTypeDictionaryKeyCallBacks[], kCFTypeDictionaryValueCallBacks[];
CFMutableDictionaryRef CFDictionaryCreateMutable(CFAllocatorRef, CFIndex, const void *, const void *);
void CFDictionarySetValue(CFMutableDictionaryRef, const void *, const void *);
CFTypeRef CFDictionaryGetValue(CFTypeRef, const void *);
CFIndex CFDictionaryGetCount(CFTypeRef);
void CFDictionaryGetKeysAndValues(CFTypeRef, const void **, const void **);
CFTypeRef CFDataCreate(CFAllocatorRef, const uint8_t *, CFIndex);
CFTypeRef CFStringCreateWithCString(CFAllocatorRef, const char *, uint32_t);
uint8_t CFNumberGetValue(CFTypeRef, CFIndex type, void *value);
unsigned long CFGetTypeID(CFTypeRef);
unsigned long CFNumberGetTypeID(void);
unsigned long CFStringGetTypeID(void);
uint8_t CFStringGetCString(CFStringRef, char *, CFIndex, uint32_t);
uint8_t CFEqual(CFTypeRef, CFTypeRef);
CFTypeRef CFArrayGetValueAtIndex(CFTypeRef, CFIndex);
CFIndex CFArrayGetCount(CFTypeRef);
CFTypeRef CFRetain(CFTypeRef);
void CFRelease(CFTypeRef);
#define kCFNumberSInt32Type 3
#define kCFNumberFloat64Type 6
#define kCFStringEncodingUTF8 0x08000100

OSStatus CMDerivedObjectCreate(CFAllocatorRef, const void *vtable, const void *classID, void *out);
void *CMBaseObjectGetDerivedStorage(const void *obj);
const void *VTVideoEncoderGetClassID(void);
OSStatus VTRegisterVideoEncoder(uint32_t codec, void *create);
OSStatus VTEncoderSessionSetPixelBufferAttributes(void *session, CFTypeRef attrs);
OSStatus VTEncoderSessionCreateVideoFormatDescription(void *session, uint32_t codec,
    int32_t w, int32_t h, CFTypeRef extensions, void *out);
OSStatus VTEncoderSessionEmitEncodedFrame(void *session, void *frame, OSStatus status,
    uint32_t infoFlags, void *sampleBuffer);
OSStatus CMBlockBufferCreateWithMemoryBlock(CFAllocatorRef, void *mem, size_t len,
    CFAllocatorRef blockAllocator, const void *custom, size_t offset, size_t dataLen,
    uint32_t flags, void *out);
OSStatus CMSampleBufferCreate(CFAllocatorRef, void *dataBuffer, uint8_t ready, void *cb,
    void *refcon, CFTypeRef fd, CFIndex nSamples, CFIndex nTiming,
    const CMSampleTimingInfo *timing, CFIndex nSizes, const size_t *sizes, void *out);
CFTypeRef CMSampleBufferGetSampleAttachmentsArray(void *sb, uint8_t create);
extern const CFStringRef kCMSampleAttachmentKey_NotSync, kCMSampleAttachmentKey_DependsOnOthers;
extern const CFStringRef kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms;
extern const CFStringRef kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferIOSurfacePropertiesKey;
extern const CFStringRef kVTEncodeFrameOptionKey_ForceKeyFrame;
int CVPixelBufferLockBaseAddress(CVPixelBufferRef, uint64_t);
int CVPixelBufferUnlockBaseAddress(CVPixelBufferRef, uint64_t);
void *CVPixelBufferGetBaseAddressOfPlane(CVPixelBufferRef, size_t);
size_t CVPixelBufferGetBytesPerRowOfPlane(CVPixelBufferRef, size_t);
size_t CVPixelBufferGetWidth(CVPixelBufferRef);
size_t CVPixelBufferGetHeight(CVPixelBufferRef);
uint32_t CVPixelBufferGetPixelFormatType(CVPixelBufferRef);
CFTypeRef CFArrayCreate(CFAllocatorRef, const void **, CFIndex, const void *);
CFTypeRef CFNumberCreate(CFAllocatorRef, CFIndex, const void *);
extern const char kCFTypeArrayCallBacks[];
void *malloc(size_t);
void free(void *);
int snprintf(char *, size_t, const char *, ...);
const char *getprogname(void);

enum {
    EMU_VENC_OPEN = 0x2a, EMU_VENC_ENCODE, EMU_VENC_OUTPUT, EMU_VENC_FORMAT,
    EMU_VENC_CLOSE,
};

#define CODEC_AVC1      0x61766331
#define FMT_420V        0x34323076
#define FMT_420F        0x34323066
#define ERR_PARAM       (-12902)        /* kVTParameterErr */
#define ERR_ENCODE      (-12911)        /* kVTVideoEncoderMalfunctionErr */

/* a surface as the host takes it (hw/arm/emuscale.c, hw/arm/emuvenc.c) */
typedef struct {
    uint32_t format, width, height, planes;
    uint32_t va[3], bpr[3];
    uint32_t x, y, w, h;
} HostSurface;

typedef struct {
    void *session;
    int32_t w, h;
    uint32_t handle;                    /* the host's, or ~0 */
    CFTypeRef fd;                       /* made from the first frame's avcC */
    int32_t bitrate, keyint, profile;
    double keyint_secs, fps;
    uint32_t frames;
    int debug;
} Encoder;

static void logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int vsnprintf(char *, size_t, const char *, __builtin_va_list);
static void logf(const char *fmt, ...)
{
    char buf[300];
    __builtin_va_list ap;

    __builtin_va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    __builtin_va_end(ap);
    emu_log(buf);
}

/* ---- properties ---- */

static const char *const supported[] = {
    "AverageBitRate", "DataRateLimits", "MaxKeyFrameInterval",
    "MaxKeyFrameIntervalDuration", "ProfileLevel", "RealTime",
    "AllowFrameReordering", "AllowTemporalCompression", "ExpectedFrameRate",
    "Quality", "ConvergenceDurationForAverageDataRate", "FrameLevelRateControl",
    "CleanAperture", "PixelAspectRatio", "FieldDetail", "ColorPrimaries",
    "TransferFunction", "YCbCrMatrix", "H264EntropyMode", "Depth",
};

static double number_of(CFTypeRef v)
{
    double d = 0;

    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) {
        CFNumberGetValue(v, kCFNumberFloat64Type, &d);
    }
    return d;
}

static void set_one(Encoder *e, CFStringRef key, CFTypeRef value)
{
    char k[64] = "", s[64] = "";

    CFStringGetCString(key, k, sizeof(k), kCFStringEncodingUTF8);
    if (value && CFGetTypeID(value) == CFStringGetTypeID()) {
        CFStringGetCString(value, s, sizeof(s), kCFStringEncodingUTF8);
    }
    if (!strcmp(k, "AverageBitRate")) {
        e->bitrate = (int32_t)number_of(value);
    } else if (!strcmp(k, "MaxKeyFrameInterval")) {
        e->keyint = (int32_t)number_of(value);
    } else if (!strcmp(k, "MaxKeyFrameIntervalDuration")) {
        e->keyint_secs = number_of(value);
    } else if (!strcmp(k, "ExpectedFrameRate")) {
        e->fps = number_of(value);
    } else if (!strcmp(k, "ProfileLevel")) {
        e->profile = strstr(s, "High") ? 2 : strstr(s, "Main") ? 1 : 0;
    }
    if (e->debug) {
        logf("emuvenc: property %s = %s%g\n", k, s, number_of(value));
    }
}

static void set_all(Encoder *e, CFTypeRef dict)
{
    CFIndex n = dict ? CFDictionaryGetCount(dict) : 0;
    const void *keys[64], *values[64];

    if (n <= 0 || n > 64) {
        return;
    }
    CFDictionaryGetKeysAndValues(dict, keys, values);
    for (CFIndex i = 0; i < n; i++) {
        set_one(e, keys[i], values[i]);
    }
}

/* ---- the encoder ---- */

static OSStatus enc_start(void *enc, void *session, int32_t w, int32_t h, CFAllocatorRef a)
{
    Encoder *e = CMBaseObjectGetDerivedStorage(enc);
    CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
        kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks);
    CFMutableDictionaryRef io = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
        kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks);
    int32_t f[2] = { FMT_420V, FMT_420F };
    const void *nums[2] = {
        CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &f[0]),
        CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &f[1]),
    };
    CFTypeRef fmts = CFArrayCreate(kCFAllocatorDefault, nums, 2, kCFTypeArrayCallBacks);

    e->session = session;
    e->w = w;
    e->h = h;
    CFDictionarySetValue(attrs, kCVPixelBufferPixelFormatTypeKey, fmts);
    CFDictionarySetValue(attrs, kCVPixelBufferIOSurfacePropertiesKey, io);
    VTEncoderSessionSetPixelBufferAttributes(session, attrs);
    CFRelease(fmts);
    CFRelease(nums[0]);
    CFRelease(nums[1]);
    CFRelease(io);
    CFRelease(attrs);
    logf("emuvenc: %dx%d H.264 in %s\n", w, h, getprogname());
    return 0;
}

/* the stream's format description, from the host's avcC, once it has one */
static void make_format(Encoder *e)
{
    uint8_t avcc[512];
    uint32_t n = emu_call6(EMU_VENC_FORMAT, e->handle, (uint32_t)(uintptr_t)avcc,
                           sizeof(avcc), 0, 0);
    CFMutableDictionaryRef ext, atoms;
    CFTypeRef data, key;

    if (!n || n > sizeof(avcc)) {
        return;
    }
    ext = CFDictionaryCreateMutable(kCFAllocatorDefault, 0, kCFTypeDictionaryKeyCallBacks,
                                    kCFTypeDictionaryValueCallBacks);
    atoms = CFDictionaryCreateMutable(kCFAllocatorDefault, 0, kCFTypeDictionaryKeyCallBacks,
                                      kCFTypeDictionaryValueCallBacks);
    data = CFDataCreate(kCFAllocatorDefault, avcc, n);
    key = CFStringCreateWithCString(kCFAllocatorDefault, "avcC", kCFStringEncodingUTF8);
    CFDictionarySetValue(atoms, key, data);
    CFDictionarySetValue(ext, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms,
                         atoms);
    VTEncoderSessionCreateVideoFormatDescription(e->session, CODEC_AVC1, e->w, e->h, ext,
                                                 &e->fd);
    CFRelease(key);
    CFRelease(data);
    CFRelease(atoms);
    CFRelease(ext);
}

static OSStatus enc_frame(void *enc, void *frame, CVPixelBufferRef pb, CMTime pts,
                          CMTime duration, CFTypeRef props, uint32_t *info)
{
    Encoder *e = CMBaseObjectGetDerivedStorage(enc);
    HostSurface d = { 0 };
    uint32_t r, len, force = 0, keyint;
    CFTypeRef fk = props ? CFDictionaryGetValue(props, kVTEncodeFrameOptionKey_ForceKeyFrame)
                         : NULL;
    void *bb = NULL, *sb = NULL;
    uint8_t *buf;
    CMSampleTimingInfo ti;
    OSStatus st;

    if (info) {
        *info = 0;
    }
    if (e->handle == ~0u) {
        keyint = e->keyint ? e->keyint :
                 e->keyint_secs > 0 ? (uint32_t)(e->keyint_secs * (e->fps > 0 ? e->fps : 30)) : 30;
        e->handle = emu_call6(EMU_VENC_OPEN, (uint32_t)e->w | (uint32_t)e->h << 16,
                              e->bitrate, keyint, e->profile, 0);
        if (e->handle == ~0u) {
            logf("emuvenc: the host has no H.264 encoder\n");
            return ERR_ENCODE;
        }
    }
    force = fk == kCFBooleanTrue || e->frames == 0;
    CVPixelBufferLockBaseAddress(pb, 1);
    d.format = CVPixelBufferGetPixelFormatType(pb);
    d.width = CVPixelBufferGetWidth(pb);
    d.height = CVPixelBufferGetHeight(pb);
    d.planes = 2;
    for (int p = 0; p < 2; p++) {
        d.va[p] = (uint32_t)(uintptr_t)CVPixelBufferGetBaseAddressOfPlane(pb, p);
        d.bpr[p] = CVPixelBufferGetBytesPerRowOfPlane(pb, p);
    }
    d.w = d.width;
    d.h = d.height;
    {
        emu_request q = { EMU_VENC_ENCODE, { e->handle, (uint32_t)(uintptr_t)&d, sizeof(d),
            (uint32_t)pts.value, (uint32_t)((uint64_t)pts.value >> 32),
            (uint32_t)pts.timescale | force << 31 }, ~0u, 0 };

        r = emu_call(&q);
    }
    CVPixelBufferUnlockBaseAddress(pb, 1);
    if (r == ~0u) {
        logf("emuvenc: frame %u: the host failed to encode it\n", e->frames);
        return ERR_ENCODE;
    }
    e->frames++;
    if (r == 0) {                       /* dropped */
        return VTEncoderSessionEmitEncodedFrame(e->session, frame, 0, 2 /* dropped */, NULL);
    }
    len = r & 0x7fffffff;
    buf = malloc(len);
    if (!buf || emu_call6(EMU_VENC_OUTPUT, e->handle, (uint32_t)(uintptr_t)buf, len, 0, 0)
                != len) {
        free(buf);
        return ERR_ENCODE;
    }
    if (!e->fd) {
        make_format(e);
        if (!e->fd) {
            free(buf);
            logf("emuvenc: no format description\n");
            return ERR_ENCODE;
        }
    }
    st = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, buf, len, kCFAllocatorMalloc,
                                            NULL, 0, len, 0, &bb);
    if (st) {
        free(buf);
        return st;
    }
    ti.duration = duration;
    ti.pts = pts;
    ti.dts = pts;
    {
        size_t size = len;

        st = CMSampleBufferCreate(kCFAllocatorDefault, bb, 1, NULL, NULL, e->fd, 1, 1, &ti,
                                  1, &size, &sb);
    }
    CFRelease(bb);
    if (st) {
        return st;
    }
    if (!(r >> 31)) {                   /* not a key frame */
        CFTypeRef att = CMSampleBufferGetSampleAttachmentsArray(sb, 1);

        if (att && CFArrayGetCount(att)) {
            CFDictionarySetValue((void *)CFArrayGetValueAtIndex(att, 0),
                                 kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
        }
    }
    if (e->debug && e->frames % 30 == 1) {
        logf("emuvenc: frame %u, %u bytes%s\n", e->frames, len, r >> 31 ? ", key" : "");
    }
    st = VTEncoderSessionEmitEncodedFrame(e->session, frame, 0, 0, sb);
    CFRelease(sb);
    return st;
}

static OSStatus enc_complete(void *enc, CMTime until)
{
    return 0;                           /* every frame is out already */
}

static OSStatus enc_supported(void *enc, CFTypeRef *out)
{
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
        kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks);

    for (unsigned i = 0; i < sizeof(supported) / sizeof(supported[0]); i++) {
        CFTypeRef k = CFStringCreateWithCString(kCFAllocatorDefault, supported[i],
                                                kCFStringEncodingUTF8);
        CFMutableDictionaryRef v = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
            kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks);

        CFDictionarySetValue(d, k, v);
        CFRelease(v);
        CFRelease(k);
    }
    *out = d;
    return 0;
}

static OSStatus enc_set_properties(void *enc, CFTypeRef dict)
{
    set_all(CMBaseObjectGetDerivedStorage(enc), dict);
    return 0;
}

static OSStatus enc_serializable(void *enc, CFAllocatorRef a, CFTypeRef *out)
{
    *out = NULL;
    return 0;
}

static OSStatus enc_copy_property(const void *enc, CFStringRef key, CFAllocatorRef a,
                                  void *out)
{
    *(CFTypeRef *)out = NULL;
    return -12900;                      /* kVTPropertyNotSupportedErr */
}

static OSStatus enc_set_property(const void *enc, CFStringRef key, CFTypeRef value)
{
    set_one(CMBaseObjectGetDerivedStorage(enc), key, value);
    return 0;
}

static void enc_finalize(const void *enc)
{
    Encoder *e = CMBaseObjectGetDerivedStorage(enc);

    if (e->handle != ~0u) {
        emu_call6(EMU_VENC_CLOSE, e->handle, 0, 0, 0, 0);
    }
    if (e->fd) {
        CFRelease(e->fd);
    }
    logf("emuvenc: done, %u frames\n", e->frames);
}

static const struct {
    uintptr_t version, size;
    void *equal, *invalidate, *finalize, *debug, *copy, *set, *barrier;
} enc_base = { 1, sizeof(Encoder), NULL, NULL, (void *)enc_finalize, NULL,
               (void *)enc_copy_property, (void *)enc_set_property, NULL };
static const struct {
    uintptr_t version;
    void *start, *encode, *complete, *supported, *set, *serializable, *reserved;
} enc_class = { 1, (void *)enc_start, (void *)enc_frame, (void *)enc_complete,
                (void *)enc_supported, (void *)enc_set_properties,
                (void *)enc_serializable, NULL };
static const struct { void *reserved; const void *base, *derived; } enc_vtable = {
    NULL, &enc_base, &enc_class };

static OSStatus enc_create(uint32_t codec, CFAllocatorRef a, void **out)
{
    void *obj = NULL;
    Encoder *e;
    OSStatus st;

    if (codec != CODEC_AVC1) {
        return ERR_PARAM;
    }
    st = CMDerivedObjectCreate(a, &enc_vtable, VTVideoEncoderGetClassID(), &obj);
    if (st) {
        return st;
    }
    e = CMBaseObjectGetDerivedStorage(obj);
    e->handle = ~0u;
    e->debug = emu_query(EMU_Q_VENC) == 2;
    *out = obj;
    return 0;
}

/* in place of H264H2EncoderRegister (libemuload redirects the dlsym) */
void emuvenc_H264H2EncoderRegister(void)
{
    VTRegisterVideoEncoder(CODEC_AVC1, (void *)enc_create);
}
