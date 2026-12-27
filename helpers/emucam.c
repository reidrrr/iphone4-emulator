/*
 * libemucam: the iPhone 4's cameras, in place of the ISP the emulator
 * doesn't model.
 *
 * Celestial (FigLoadAspenCaptureDevices) loads the camera plugin
 * /System/Library/MediaCapture/H3ISP.mediacapture when the AppleH3CamIn
 * driver is present, and calls its H3ISPCaptureDeviceCreate(allocator,
 * NULL, &device). That plugin drives the ISP through H3ISPServices and the
 * driver; here there is no ISP behind them. libemuload redirects the dlsym
 * of that name to emucam_H3ISPCaptureDeviceCreate below (fetched from the
 * host, like libemuvxd), which makes a FigCaptureDevice of the same shape:
 *
 *   device (CMBaseObject, FigCaptureDevice class): properties Clock (the
 *     host time clock) and StreamArray (back and front camera streams);
 *   stream (FigCaptureStream class, Start/Stop): PortType,
 *     SupportedFormatsArray (the sizes of the device's AVCaptureSession.plist
 *     "formats"), FormatIndex, BufferQueue (preview/video frames,
 *     CMSampleBuffers of IOSurface-backed '420v' pixel buffers), and
 *     StillImageBufferQueue with StillImageCaptureNow for photos.
 *
 * The ISP's tuning properties (exposure, focus, white balance, ...) are
 * accepted and ignored. Frames come from the host's camera (EMU_CAM_FRAME:
 * hw/arm/emucam.c fills each pixel buffer, scaled, cropped and turned as
 * the sensor would see it), black until it has one.
 *
 * The photo preset streams 2592x1936 (the sensor) at 15 fps, and Celestial
 * scales the preview from that on the M2 scaler (helpers/emuscale.c does
 * that on the host); stills are the same frames, through
 * StillImageBufferQueue. Properties Celestial needs: ColorPrimaries,
 * TransferFunction and YCbCrMatrix (it gives up without them),
 * AlternateOutputSizeLimits (asked before the format is set).
 */
#include <stddef.h>
#include <stdint.h>
#include "emu.h"

typedef const void *CFTypeRef;
typedef const void *CFStringRef;
typedef const void *CFAllocatorRef;
typedef void *CFMutableDictionaryRef;
typedef void *CFMutableArrayRef;
typedef long CFIndex;
typedef int32_t OSStatus;
typedef void *CVPixelBufferRef;
typedef void *CVPixelBufferPoolRef;
typedef void *CMSampleBufferRef;
typedef void *CMBufferQueueRef;
typedef const void *CMFormatDescriptionRef;
typedef const void *CMClockRef;
typedef struct { int64_t value; int32_t timescale; uint32_t flags; int64_t epoch; } CMTime;
typedef struct { CMTime duration, pts, dts; } CMSampleTimingInfo;
typedef struct dispatch_queue_s *dispatch_queue_t;
typedef struct dispatch_source_s *dispatch_source_t;

/* CoreFoundation */
extern const CFAllocatorRef kCFAllocatorDefault;
extern const CFTypeRef kCFBooleanTrue, kCFBooleanFalse;
extern const char kCFTypeDictionaryKeyCallBacks[], kCFTypeDictionaryValueCallBacks[];
extern const char kCFTypeArrayCallBacks[];
CFMutableDictionaryRef CFDictionaryCreateMutable(CFAllocatorRef, CFIndex, const void *, const void *);
void CFDictionarySetValue(CFMutableDictionaryRef, const void *, const void *);
CFTypeRef CFDictionaryGetValue(CFTypeRef, const void *);
CFMutableArrayRef CFArrayCreateMutable(CFAllocatorRef, CFIndex, const void *);
void CFArrayAppendValue(CFMutableArrayRef, const void *);
CFIndex CFArrayGetCount(CFTypeRef);
CFTypeRef CFArrayGetValueAtIndex(CFTypeRef, CFIndex);
CFTypeRef CFNumberCreate(CFAllocatorRef, CFIndex type, const void *value);
uint8_t CFNumberGetValue(CFTypeRef, CFIndex type, void *value);
uint8_t CFEqual(CFTypeRef, CFTypeRef);
CFTypeRef CFRetain(CFTypeRef);
void CFRelease(CFTypeRef);
uint8_t CFStringGetCString(CFStringRef, char *, CFIndex, uint32_t);
CFTypeRef CFCopyDescription(CFTypeRef);
#define kCFNumberSInt32Type 3
#define kCFNumberFloat32Type 5
#define kCFStringEncodingUTF8 0x08000100

/* CoreMedia */
OSStatus CMDerivedObjectCreate(CFAllocatorRef, const void *vtable, const void *classID, void *out);
void *CMBaseObjectGetDerivedStorage(const void *obj);
const void *FigCaptureDeviceGetClassID(void);
const void *FigCaptureStreamGetClassID(void);
const void *CMBufferQueueGetCallbacksForUnsortedSampleBuffers(void);
OSStatus CMBufferQueueCreate(CFAllocatorRef, CFIndex capacity, const void *callbacks, CMBufferQueueRef *out);
OSStatus CMBufferQueueEnqueue(CMBufferQueueRef, CFTypeRef);
CFTypeRef CMBufferQueueDequeueAndRetain(CMBufferQueueRef);
CFIndex CMBufferQueueGetBufferCount(CMBufferQueueRef);
OSStatus CMVideoFormatDescriptionCreate(CFAllocatorRef, uint32_t codec, int32_t w, int32_t h, CFTypeRef ext, CMFormatDescriptionRef *out);
OSStatus CMVideoFormatDescriptionCreateForImageBuffer(CFAllocatorRef, CVPixelBufferRef, CMFormatDescriptionRef *out);
OSStatus CMSampleBufferCreateForImageBuffer(CFAllocatorRef, CVPixelBufferRef, uint8_t ready, void *cb, void *refcon, CMFormatDescriptionRef, const CMSampleTimingInfo *, CMSampleBufferRef *out);
CMClockRef CMClockGetHostTimeClock(void);
CMTime CMClockGetTime(CMClockRef);
CMTime CMTimeMake(int64_t value, int32_t timescale);

/* CoreVideo */
extern const CFStringRef kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferWidthKey,
    kCVPixelBufferHeightKey, kCVPixelBufferIOSurfacePropertiesKey;
OSStatus CVPixelBufferPoolCreate(CFAllocatorRef, CFTypeRef poolAttrs, CFTypeRef pbAttrs, CVPixelBufferPoolRef *out);
OSStatus CVPixelBufferPoolCreatePixelBuffer(CFAllocatorRef, CVPixelBufferPoolRef, CVPixelBufferRef *out);
void CVPixelBufferPoolRelease(CVPixelBufferPoolRef);
OSStatus CVPixelBufferLockBaseAddress(CVPixelBufferRef, uint64_t);
OSStatus CVPixelBufferUnlockBaseAddress(CVPixelBufferRef, uint64_t);
void *CVPixelBufferGetBaseAddressOfPlane(CVPixelBufferRef, size_t);
size_t CVPixelBufferGetBytesPerRowOfPlane(CVPixelBufferRef, size_t);
size_t CVPixelBufferGetHeightOfPlane(CVPixelBufferRef, size_t);
void CVPixelBufferRelease(CVPixelBufferRef);

/* Celestial's capture keys */
#define K(name) extern const CFStringRef name;
K(kFigCaptureDeviceProperty_Clock) K(kFigCaptureDeviceProperty_StreamArray)
K(kFigCaptureProperty_SupportedPropertiesDictionary)
K(kFigCapturePropertyTypeKey) K(kFigCapturePropertyReadWriteStatusKey)
K(kFigCapturePropertyShouldBeSerializedKey)
K(kFigCapturePropertyType_Clock) K(kFigCapturePropertyType_Collection)
K(kFigCapturePropertyType_Number) K(kFigCapturePropertyType_String)
K(kFigCapturePropertyType_BufferQueue) K(kFigCapturePropertyType_FormatDescription)
K(kFigCapturePropertyType_Boolean) K(kFigCapturePropertyType_Unused)
K(kFigCapturePropertyReadWriteStatus_ReadOnly) K(kFigCapturePropertyReadWriteStatus_ReadWrite)
K(kFigCapturePropertyReadWriteStatus_WriteOnly)
K(kFigCaptureStreamProperty_PortType) K(kFigCapturePortType_Camera)
K(kFigCapturePortType_FrontFacingCamera)
K(kFigCaptureStreamProperty_SupportedFormatsArray) K(kFigCaptureStreamProperty_FormatIndex)
K(kFigCaptureStreamProperty_FormatDescription) K(kFigCaptureStreamProperty_BufferQueue)
K(kFigCaptureStreamProperty_StillImageBufferQueue)
K(kFigCaptureStreamProperty_StillImageCaptureNow)
K(kFigCaptureStreamProperty_MinimumFrameRate) K(kFigCaptureStreamProperty_MaximumFrameRate)
K(kVTCompressionPropertyKey_ColorPrimaries) K(kVTCompressionPropertyKey_TransferFunction)
K(kVTCompressionPropertyKey_YCbCrMatrix)
K(kCVImageBufferColorPrimaries_ITU_R_709_2) K(kCVImageBufferTransferFunction_ITU_R_709_2)
K(kCVImageBufferYCbCrMatrix_ITU_R_601_4)
K(kFigCaptureStreamProperty_AlternateOutputSizeLimits)
K(kFigCaptureStreamProperty_AlternateOutputSize)
K(kFigCaptureStreamPropertyValue_OutputWidthMinimum) K(kFigCaptureStreamPropertyValue_OutputWidthMaximum)
K(kFigCaptureStreamPropertyValue_OutputHeightMinimum) K(kFigCaptureStreamPropertyValue_OutputHeightMaximum)
K(kFigCaptureStreamPropertyValue_OutputWidth) K(kFigCaptureStreamPropertyValue_OutputHeight)
K(kFigSupportedFormat_FormatDescription) K(kFigSupportedFormat_VideoMaxFrameRate)
K(kFigSupportedFormat_VideoMinFrameRate) K(kFigSupportedFormat_VideoIsBinned)

/* libdispatch, libc */
extern const char _dispatch_source_type_timer[];
dispatch_queue_t dispatch_queue_create(const char *, void *);
dispatch_source_t dispatch_source_create(const void *type, uintptr_t, unsigned long, dispatch_queue_t);
void dispatch_source_set_timer(dispatch_source_t, uint64_t start, uint64_t interval, uint64_t leeway);
void dispatch_source_set_event_handler_f(dispatch_source_t, void (*)(void *));
void dispatch_set_context(void *, void *);
void dispatch_resume(void *);
void dispatch_source_cancel(dispatch_source_t);
void dispatch_release(void *);
void dispatch_async_f(dispatch_queue_t, void *, void (*)(void *));
void dispatch_sync_f(dispatch_queue_t, void *, void (*)(void *));
uint64_t dispatch_time(uint64_t when, int64_t delta);
void *calloc(size_t, size_t);
void free(void *);
int snprintf(char *, size_t, const char *, ...);
const char *getprogname(void);
uint64_t mach_absolute_time(void);

#define ERR_NOT_AVAILABLE   (-12783)    /* kCMBaseObjectError_ValueNotAvailable */
#define FMT_420V            0x34323076  /* '420v': video range */
#define FMT_420F            0x34323066  /* '420f': full range (photos) */

static void logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int vsnprintf(char *, size_t, const char *, __builtin_va_list);
static void logf(const char *fmt, ...)
{
    char buf[512];
    __builtin_va_list ap;

    __builtin_va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    __builtin_va_end(ap);
    emu_log(buf);
}

/* CAMERA_DEBUG=1 on the host: every property and the frame counts logged */
static int debug;
#define dlogf(...) do { if (debug) logf(__VA_ARGS__); } while (0)

static const char *keyname(CFStringRef key, char *buf, size_t n)
{
    if (!key || !CFStringGetCString(key, buf, n, kCFStringEncodingUTF8)) {
        snprintf(buf, n, "?");
    }
    return buf;
}

/* the formats each camera offers (MediaToolbox's N90/AVCaptureSession.plist) */
typedef struct { int w, h, maxfps, binned; uint32_t pixfmt; } Format;
/* each in both ranges: video presets ask for '420v', the photo one '420f' */
#define BOTH(w, h, fps, binned) { w, h, fps, binned, FMT_420V }, { w, h, fps, binned, FMT_420F }
static const Format back_formats[] = {
    BOTH(352, 288, 30, 1), BOTH(640, 480, 30, 1), BOTH(960, 540, 30, 1),
    BOTH(1280, 720, 30, 0), BOTH(2592, 1936, 15, 0),
};
static const Format front_formats[] = {
    BOTH(352, 288, 30, 1), BOTH(640, 480, 30, 1),
};
#define NFORMATS(a) ((int)(sizeof(a) / sizeof((a)[0])))

typedef struct {
    int front;
    int alt_w, alt_h;                   /* AlternateOutputSize, or 0 */
    const Format *formats;
    int nformats, index, running;
    CFMutableArrayRef supported;        /* of dictionaries */
    CMBufferQueueRef queue, still_queue;
    CVPixelBufferPoolRef pool;
    int pool_w, pool_h;
    uint32_t pool_fmt;
    CMFormatDescriptionRef fd;          /* of the pool's buffers */
    dispatch_queue_t dq;
    dispatch_source_t timer;
    uint32_t frames;
    int still_pending;
    void *self;
} Stream;

typedef struct {
    CFMutableArrayRef streams;
} Device;

/* ---- frames ---- */

static CVPixelBufferPoolRef make_pool(int w, int h, uint32_t pixfmt)
{
    CFMutableDictionaryRef a = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
        kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks);
    CFMutableDictionaryRef io = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
        kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks);
    int32_t fmt = pixfmt;
    CFTypeRef n;
    CVPixelBufferPoolRef pool = NULL;

    n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &fmt);
    CFDictionarySetValue(a, kCVPixelBufferPixelFormatTypeKey, n);
    CFRelease(n);
    n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &w);
    CFDictionarySetValue(a, kCVPixelBufferWidthKey, n);
    CFRelease(n);
    n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &h);
    CFDictionarySetValue(a, kCVPixelBufferHeightKey, n);
    CFRelease(n);
    CFDictionarySetValue(a, kCVPixelBufferIOSurfacePropertiesKey, io);
    CFRelease(io);
    if (CVPixelBufferPoolCreate(kCFAllocatorDefault, NULL, a, &pool)) {
        logf("emucam: no pixel buffer pool for %dx%d\n", w, h);
    }
    CFRelease(a);
    return pool;
}

enum { EMU_CAM_FRAME = 0x29 };

/* a surface as the host's scaler takes it (hw/arm/emuscale.c) */
typedef struct {
    uint32_t format, width, height, planes;
    uint32_t va[3], bpr[3];
    uint32_t x, y, w, h;
} HostSurface;

/*
 * The host camera's newest frame into @pb (locked): 0, or nonzero while
 * there is none (the host's camera is starting) or no camera at all.
 */
static uint32_t fill_from_host(Stream *s, CVPixelBufferRef pb, int w, int h)
{
    HostSurface d = { s->formats[s->index].pixfmt, w, h, 2 };

    for (int p = 0; p < 2; p++) {
        d.va[p] = (uint32_t)(uintptr_t)CVPixelBufferGetBaseAddressOfPlane(pb, p);
        d.bpr[p] = CVPixelBufferGetBytesPerRowOfPlane(pb, p);
    }
    d.w = w;
    d.h = h;
    return emu_call6(EMU_CAM_FRAME, (uint32_t)(uintptr_t)&d, sizeof(d), s->front, 0, 0);
}

/* black, while the host camera starts */
static void fill_black(CVPixelBufferRef pb, int h, uint32_t pixfmt)
{
    size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    size_t uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);

    memset(CVPixelBufferGetBaseAddressOfPlane(pb, 0), pixfmt == FMT_420F ? 0 : 16, ys * h);
    memset(CVPixelBufferGetBaseAddressOfPlane(pb, 1), 128, uvs * (h / 2));
}

/* one frame of @w x @h into a new sample buffer, or NULL */
static CMSampleBufferRef make_frame(Stream *s, int w, int h)
{
    CVPixelBufferRef pb = NULL;
    CMSampleBufferRef sb = NULL;
    CMFormatDescriptionRef fd = NULL;
    CMSampleTimingInfo ti;
    int fps = s->formats[s->index].maxfps;

    uint32_t pixfmt = s->formats[s->index].pixfmt;

    if (!s->pool || s->pool_w != w || s->pool_h != h || s->pool_fmt != pixfmt) {
        if (s->pool) {
            CVPixelBufferPoolRelease(s->pool);
        }
        if (s->fd) {
            CFRelease(s->fd);
            s->fd = NULL;
        }
        s->pool = make_pool(w, h, pixfmt);
        s->pool_w = w;
        s->pool_h = h;
        s->pool_fmt = pixfmt;
    }
    if (!s->pool || CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, s->pool, &pb)) {
        return NULL;
    }
    CVPixelBufferLockBaseAddress(pb, 0);
    if (fill_from_host(s, pb, w, h)) {
        fill_black(pb, h, pixfmt);
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    if (!s->fd) {
        CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pb, &s->fd);
    }
    fd = s->fd;
    ti.duration = CMTimeMake(1, fps);
    ti.pts = CMClockGetTime(CMClockGetHostTimeClock());
    ti.dts = CMTimeMake(0, 0);
    ti.dts.flags = 0;                   /* invalid: no decode time */
    CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pb, 1, NULL, NULL, fd, &ti, &sb);
    CVPixelBufferRelease(pb);
    return sb;
}

static void tick(void *ctx)
{
    Stream *s = ctx;
    const Format *f = &s->formats[s->index];
    CMSampleBufferRef sb;

    if (!s->running) {
        return;
    }
    if (s->still_pending) {
        s->still_pending = 0;
        sb = make_frame(s, f->w, f->h);
        if (sb) {
            CMBufferQueueEnqueue(s->still_queue, sb);
            CFRelease(sb);
            dlogf("emucam: still %dx%d delivered\n", f->w, f->h);
        }
    }
    sb = s->alt_w ? make_frame(s, s->alt_w, s->alt_h) : make_frame(s, f->w, f->h);
    if (!sb) {
        return;
    }
    while (CMBufferQueueGetBufferCount(s->queue) >= 4) {   /* nobody reading */
        CFTypeRef old = CMBufferQueueDequeueAndRetain(s->queue);

        if (!old) {
            break;
        }
        CFRelease(old);
    }
    CMBufferQueueEnqueue(s->queue, sb);
    CFRelease(sb);
    if (s->frames++ % 150 == 0) {
        dlogf("emucam: %s camera frame %u (%dx%d), %ld queued\n", s->front ? "front" : "back",
             s->frames, s->alt_w ? s->alt_w : f->w, s->alt_w ? s->alt_h : f->h,
             (long)CMBufferQueueGetBufferCount(s->queue));
    }
}

/* ---- the supported-properties dictionary ---- */

static void add_prop(CFMutableDictionaryRef d, CFStringRef key, CFStringRef type,
                     CFStringRef rw)
{
    CFMutableDictionaryRef p = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
        kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks);

    CFDictionarySetValue(p, kFigCapturePropertyTypeKey, type);
    CFDictionarySetValue(p, kFigCapturePropertyReadWriteStatusKey, rw);
    CFDictionarySetValue(p, kFigCapturePropertyShouldBeSerializedKey, kCFBooleanFalse);
    CFDictionarySetValue(d, key, p);
    CFRelease(p);
}

static CFMutableDictionaryRef new_dict(void)
{
    return CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
        kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks);
}

/* ---- stream ---- */

static OSStatus stream_copy(const void *obj, CFStringRef key, CFAllocatorRef a, void *out)
{
    Stream *s = CMBaseObjectGetDerivedStorage(obj);
    CFTypeRef *v = out;
    char name[128];

    *v = NULL;
    if (CFEqual(key, kFigCaptureProperty_SupportedPropertiesDictionary)) {
        CFMutableDictionaryRef d = new_dict();

        add_prop(d, kFigCaptureStreamProperty_PortType, kFigCapturePropertyType_String,
                 kFigCapturePropertyReadWriteStatus_ReadOnly);
        add_prop(d, kFigCaptureStreamProperty_SupportedFormatsArray,
                 kFigCapturePropertyType_Collection, kFigCapturePropertyReadWriteStatus_ReadOnly);
        add_prop(d, kFigCaptureStreamProperty_FormatIndex, kFigCapturePropertyType_Number,
                 kFigCapturePropertyReadWriteStatus_ReadWrite);
        add_prop(d, kFigCaptureStreamProperty_FormatDescription,
                 kFigCapturePropertyType_FormatDescription, kFigCapturePropertyReadWriteStatus_ReadOnly);
        add_prop(d, kFigCaptureStreamProperty_BufferQueue, kFigCapturePropertyType_BufferQueue,
                 kFigCapturePropertyReadWriteStatus_ReadOnly);
        add_prop(d, kFigCaptureStreamProperty_StillImageBufferQueue,
                 kFigCapturePropertyType_BufferQueue, kFigCapturePropertyReadWriteStatus_ReadOnly);
        add_prop(d, kFigCaptureStreamProperty_StillImageCaptureNow,
                 kFigCapturePropertyType_Unused, kFigCapturePropertyReadWriteStatus_WriteOnly);
        add_prop(d, kFigCaptureStreamProperty_MinimumFrameRate, kFigCapturePropertyType_Number,
                 kFigCapturePropertyReadWriteStatus_ReadWrite);
        add_prop(d, kFigCaptureStreamProperty_MaximumFrameRate, kFigCapturePropertyType_Number,
                 kFigCapturePropertyReadWriteStatus_ReadWrite);
        add_prop(d, kFigCaptureStreamProperty_AlternateOutputSizeLimits,
                 kFigCapturePropertyType_Collection, kFigCapturePropertyReadWriteStatus_ReadOnly);
        add_prop(d, kFigCaptureStreamProperty_AlternateOutputSize,
                 kFigCapturePropertyType_Collection, kFigCapturePropertyReadWriteStatus_ReadWrite);
        *v = d;
    } else if (CFEqual(key, kFigCaptureStreamProperty_PortType)) {
        *v = CFRetain(s->front ? kFigCapturePortType_FrontFacingCamera : kFigCapturePortType_Camera);
    } else if (CFEqual(key, kFigCaptureStreamProperty_SupportedFormatsArray)) {
        *v = CFRetain(s->supported);
    } else if (CFEqual(key, kFigCaptureStreamProperty_FormatIndex)) {
        *v = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &s->index);
    } else if (CFEqual(key, kFigCaptureStreamProperty_FormatDescription)) {
        CFTypeRef d = CFArrayGetValueAtIndex(s->supported, s->index);

        *v = CFRetain(CFDictionaryGetValue(d, kFigSupportedFormat_FormatDescription));
    } else if (CFEqual(key, kFigCaptureStreamProperty_BufferQueue)) {
        *v = CFRetain(s->queue);
    } else if (CFEqual(key, kFigCaptureStreamProperty_AlternateOutputSizeLimits)) {
        /*
         * Frames smaller than the format, made here (by the host), so the
         * photo preview (852x640 of 2592x1936) never needs the M2 scaler,
         * which the emulator doesn't model.
         */
        CFMutableDictionaryRef d = new_dict();
        int32_t lim[4] = { 64, 0, 48, 0 };       /* asked before the format is set */

        for (int i = 0; i < s->nformats; i++) {
            lim[1] = s->formats[i].w > lim[1] ? s->formats[i].w : lim[1];
            lim[3] = s->formats[i].h > lim[3] ? s->formats[i].h : lim[3];
        }
        CFStringRef keys[4] = {
            kFigCaptureStreamPropertyValue_OutputWidthMinimum,
            kFigCaptureStreamPropertyValue_OutputWidthMaximum,
            kFigCaptureStreamPropertyValue_OutputHeightMinimum,
            kFigCaptureStreamPropertyValue_OutputHeightMaximum,
        };

        for (int i = 0; i < 4; i++) {
            CFTypeRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &lim[i]);

            CFDictionarySetValue(d, keys[i], n);
            CFRelease(n);
        }
        *v = d;
    } else if (CFEqual(key, kVTCompressionPropertyKey_ColorPrimaries)) {
        /* what the frames are: Rec. 709 primaries and transfer, 601 matrix */
        *v = CFRetain(kCVImageBufferColorPrimaries_ITU_R_709_2);
    } else if (CFEqual(key, kVTCompressionPropertyKey_TransferFunction)) {
        *v = CFRetain(kCVImageBufferTransferFunction_ITU_R_709_2);
    } else if (CFEqual(key, kVTCompressionPropertyKey_YCbCrMatrix)) {
        *v = CFRetain(kCVImageBufferYCbCrMatrix_ITU_R_601_4);
    } else if (CFEqual(key, kFigCaptureStreamProperty_StillImageBufferQueue)) {
        *v = CFRetain(s->still_queue);
    } else if (CFEqual(key, kFigCaptureStreamProperty_MinimumFrameRate) ||
               CFEqual(key, kFigCaptureStreamProperty_MaximumFrameRate)) {
        float fps = s->formats[s->index].maxfps;

        *v = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat32Type, &fps);
    }
    dlogf("emucam: %s stream copy %s%s\n", s->front ? "front" : "back",
         keyname(key, name, sizeof(name)), *v ? "" : " (not available)");
    return *v ? 0 : ERR_NOT_AVAILABLE;
}

static OSStatus stream_set(const void *obj, CFStringRef key, CFTypeRef value)
{
    Stream *s = CMBaseObjectGetDerivedStorage(obj);
    char name[128], desc[160] = "";
    CFTypeRef d = debug && value ? CFCopyDescription(value) : NULL;

    if (d) {
        keyname(d, desc, sizeof(desc));
        CFRelease(d);
    }
    dlogf("emucam: %s stream set %s = %.120s\n", s->front ? "front" : "back",
         keyname(key, name, sizeof(name)), desc);
    if (CFEqual(key, kFigCaptureStreamProperty_FormatIndex) && value) {
        int32_t i = 0;

        CFNumberGetValue(value, kCFNumberSInt32Type, &i);
        if (i >= 0 && i < s->nformats) {
            s->index = i;
        }
    } else if (CFEqual(key, kFigCaptureStreamProperty_StillImageCaptureNow)) {
        s->still_pending = 1;
    } else if (CFEqual(key, kFigCaptureStreamProperty_AlternateOutputSize)) {
        int32_t w = 0, h = 0;
        CFTypeRef n;

        if (value && (n = CFDictionaryGetValue(value, kFigCaptureStreamPropertyValue_OutputWidth))) {
            CFNumberGetValue(n, kCFNumberSInt32Type, &w);
        }
        if (value && (n = CFDictionaryGetValue(value, kFigCaptureStreamPropertyValue_OutputHeight))) {
            CFNumberGetValue(n, kCFNumberSInt32Type, &h);
        }
        s->alt_w = w > 0 && h > 0 ? (w + 1) & ~1 : 0;
        s->alt_h = w > 0 && h > 0 ? (h + 1) & ~1 : 0;
    }
    return 0;
}

static OSStatus stream_invalidate(const void *obj)
{
    Stream *s = CMBaseObjectGetDerivedStorage(obj);

    s->running = 0;
    return 0;
}

static void stream_finalize(const void *obj)
{
    Stream *s = CMBaseObjectGetDerivedStorage(obj);

    s->running = 0;
    if (s->timer) {
        dispatch_source_cancel(s->timer);
        dispatch_release(s->timer);
    }
    if (s->pool) {
        CVPixelBufferPoolRelease(s->pool);
    }
    if (s->fd) {
        CFRelease(s->fd);
    }
    if (s->supported) {
        CFRelease(s->supported);
    }
    if (s->queue) {
        CFRelease(s->queue);
    }
    if (s->still_queue) {
        CFRelease(s->still_queue);
    }
}

static void do_start(void *ctx)
{
    Stream *s = ctx;
    int fps = s->formats[s->index].maxfps;

    if (s->running) {
        return;
    }
    s->running = 1;
    if (!s->timer) {
        s->timer = dispatch_source_create(_dispatch_source_type_timer, 0, 0, s->dq);
        dispatch_set_context(s->timer, s);
        dispatch_source_set_event_handler_f(s->timer, tick);
        dispatch_source_set_timer(s->timer, dispatch_time(0, 0),
                                  1000000000ull / fps, 1000000);
        dispatch_resume(s->timer);
    } else {
        dispatch_source_set_timer(s->timer, dispatch_time(0, 0),
                                  1000000000ull / fps, 1000000);
    }
}

static void do_stop(void *ctx)
{
    Stream *s = ctx;

    s->running = 0;
    if (s->timer) {
        dispatch_source_set_timer(s->timer, ~0ull, ~0ull, 0);
    }
}

static OSStatus stream_start(const void *obj)
{
    Stream *s = CMBaseObjectGetDerivedStorage(obj);
    const Format *f = &s->formats[s->index];

    logf("emucam: %s stream start, format %d (%dx%d @%d) in %s\n",
         s->front ? "front" : "back", s->index, f->w, f->h, f->maxfps, getprogname());
    dispatch_sync_f(s->dq, s, do_start);
    return 0;
}

static OSStatus stream_stop(const void *obj)
{
    Stream *s = CMBaseObjectGetDerivedStorage(obj);

    logf("emucam: %s stream stop\n", s->front ? "front" : "back");
    dispatch_sync_f(s->dq, s, do_stop);
    return 0;
}

/* CMBaseClass: version, storage size, equal, invalidate, finalize,
   copyDebugDescription, copyProperty, setProperty, (notificationBarrier) */
static const struct {
    uintptr_t version, size;
    void *equal, *invalidate, *finalize, *debug, *copy, *set, *barrier;
} stream_base = { 1, sizeof(Stream), NULL, (void *)stream_invalidate,
                  (void *)stream_finalize, NULL, (void *)stream_copy, (void *)stream_set, NULL };
static const struct { uintptr_t version; void *start, *stop; } stream_class = {
    1, (void *)stream_start, (void *)stream_stop };
static const struct { void *reserved; const void *base, *derived; } stream_vtable = {
    NULL, &stream_base, &stream_class };

static void *stream_create(int front)
{
    void *obj = NULL;
    Stream *s;
    const Format *fl = front ? front_formats : back_formats;
    int n = front ? NFORMATS(front_formats) : NFORMATS(back_formats);

    if (CMDerivedObjectCreate(kCFAllocatorDefault, &stream_vtable,
                              FigCaptureStreamGetClassID(), &obj)) {
        return NULL;
    }
    s = CMBaseObjectGetDerivedStorage(obj);
    s->self = obj;
    s->front = front;
    s->formats = fl;
    s->nformats = n;
    s->index = 2;                       /* 640x480 '420v' */
    s->dq = dispatch_queue_create(front ? "emucam.front" : "emucam.back", NULL);
    CMBufferQueueCreate(kCFAllocatorDefault, 0,
                        CMBufferQueueGetCallbacksForUnsortedSampleBuffers(), &s->queue);
    CMBufferQueueCreate(kCFAllocatorDefault, 0,
                        CMBufferQueueGetCallbacksForUnsortedSampleBuffers(), &s->still_queue);
    s->supported = CFArrayCreateMutable(kCFAllocatorDefault, 0, kCFTypeArrayCallBacks);
    for (int i = 0; i < n; i++) {
        CFMutableDictionaryRef d = new_dict();
        CMFormatDescriptionRef fd = NULL;
        float maxfps = fl[i].maxfps, minfps = 1;
        CFTypeRef num;

        CMVideoFormatDescriptionCreate(kCFAllocatorDefault, fl[i].pixfmt, fl[i].w, fl[i].h,
                                       NULL, &fd);
        CFDictionarySetValue(d, kFigSupportedFormat_FormatDescription, fd);
        CFRelease(fd);
        num = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat32Type, &maxfps);
        CFDictionarySetValue(d, kFigSupportedFormat_VideoMaxFrameRate, num);
        CFRelease(num);
        num = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat32Type, &minfps);
        CFDictionarySetValue(d, kFigSupportedFormat_VideoMinFrameRate, num);
        CFRelease(num);
        CFDictionarySetValue(d, kFigSupportedFormat_VideoIsBinned,
                             fl[i].binned ? kCFBooleanTrue : kCFBooleanFalse);
        CFArrayAppendValue(s->supported, d);
        CFRelease(d);
    }
    return obj;
}

/* ---- device ---- */

static OSStatus device_copy(const void *obj, CFStringRef key, CFAllocatorRef a, void *out)
{
    Device *d = CMBaseObjectGetDerivedStorage(obj);
    CFTypeRef *v = out;
    char name[128];

    *v = NULL;
    if (CFEqual(key, kFigCaptureProperty_SupportedPropertiesDictionary)) {
        CFMutableDictionaryRef p = new_dict();

        add_prop(p, kFigCaptureDeviceProperty_Clock, kFigCapturePropertyType_Clock,
                 kFigCapturePropertyReadWriteStatus_ReadOnly);
        add_prop(p, kFigCaptureDeviceProperty_StreamArray, kFigCapturePropertyType_Collection,
                 kFigCapturePropertyReadWriteStatus_ReadOnly);
        *v = p;
    } else if (CFEqual(key, kFigCaptureDeviceProperty_Clock)) {
        *v = CFRetain(CMClockGetHostTimeClock());
    } else if (CFEqual(key, kFigCaptureDeviceProperty_StreamArray)) {
        *v = CFRetain(d->streams);
    }
    dlogf("emucam: device copy %s%s\n", keyname(key, name, sizeof(name)),
         *v ? "" : " (not available)");
    return *v ? 0 : ERR_NOT_AVAILABLE;
}

static OSStatus device_set(const void *obj, CFStringRef key, CFTypeRef value)
{
    char name[128];

    dlogf("emucam: device set %s\n", keyname(key, name, sizeof(name)));
    return 0;
}

static OSStatus device_invalidate(const void *obj)
{
    return 0;
}

static void device_finalize(const void *obj)
{
    Device *d = CMBaseObjectGetDerivedStorage(obj);

    if (d->streams) {
        CFRelease(d->streams);
    }
}

static const struct {
    uintptr_t version, size;
    void *equal, *invalidate, *finalize, *debug, *copy, *set, *barrier;
} device_base = { 1, sizeof(Device), NULL, (void *)device_invalidate,
                  (void *)device_finalize, NULL, (void *)device_copy, (void *)device_set, NULL };
static const struct { uintptr_t version; } device_class = { 1 };
static const struct { void *reserved; const void *base, *derived; } device_vtable = {
    NULL, &device_base, &device_class };

OSStatus emucam_H3ISPCaptureDeviceCreate(CFAllocatorRef alloc, CFTypeRef options, void **out)
{

    void *obj = NULL, *back, *front;
    Device *d;

    debug = emu_query(EMU_Q_CAMERA) == 2;
    logf("emucam: creating the cameras in %s\n", getprogname());
    if (CMDerivedObjectCreate(alloc, &device_vtable, FigCaptureDeviceGetClassID(), &obj)) {
        return -1;
    }
    d = CMBaseObjectGetDerivedStorage(obj);
    d->streams = CFArrayCreateMutable(kCFAllocatorDefault, 0, kCFTypeArrayCallBacks);
    back = stream_create(0);
    front = stream_create(1);
    if (back) {
        CFArrayAppendValue(d->streams, back);
        CFRelease(back);
    }
    if (front) {
        CFArrayAppendValue(d->streams, front);
        CFRelease(front);
    }
    *out = obj;
    return 0;
}
