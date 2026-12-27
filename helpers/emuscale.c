/*
 * libemuscale: the M2 scaler (AppleM2ScalerCSC), done by the host.
 *
 * VideoToolbox's pixel transfer and image rotation sessions (scaling,
 * color conversion, rotation: the camera preview, thumbnails, ...) run on
 * the A4's M2 scaler through IOSurface.framework's
 *
 *   IOSurfaceAcceleratorTransferSurface(accel, src, dst, options, 0, 0, 0)
 *       the whole of src into the whole of dst;
 *   IOSurfaceAcceleratorBlitSurface(accel, src, sx, sy, sw, sh, 0, 0,
 *       dst, dx, dy, dw, dh, 0, 0, options, 0, 0, 0)
 *       a rectangle of src into a rectangle of dst.
 *
 * The emulator has no M2 scaler (its driver starts, and a request then
 * waits forever), so libemuload interposes both and, when the host offers
 * it (EMU_Q_SCALE), calls these, which hand both surfaces' planes to the
 * host in one call (EMU_SCALE). The last three arguments of each are an
 * optional completion: callback(refcon1, result, refcon2), which the
 * scaler's driver calls once the work is done (Celestial scales the
 * camera's preview that way). It is called here too, afterwards and in
 * order, from a queue of its own: never from inside the call, where the
 * caller may hold locks the callback takes. options may hold a Transform: 1 and 2 flip,
 * 8, 0x10, 0x20 rotate by 90, 180, 270 degrees (VTImageRotationSession).
 * Served from the host like libemugl.
 */
#include <stddef.h>
#include <stdint.h>
#include "emu.h"

typedef const void *CFTypeRef;
typedef const void *IOSurfaceRef;

uint32_t IOSurfaceLock(IOSurfaceRef, uint32_t options, uint32_t *seed);
uint32_t IOSurfaceUnlock(IOSurfaceRef, uint32_t options, uint32_t *seed);
size_t IOSurfaceGetPlaneCount(IOSurfaceRef);
void *IOSurfaceGetBaseAddress(IOSurfaceRef);
void *IOSurfaceGetBaseAddressOfPlane(IOSurfaceRef, size_t);
size_t IOSurfaceGetBytesPerRow(IOSurfaceRef);
size_t IOSurfaceGetBytesPerRowOfPlane(IOSurfaceRef, size_t);
size_t IOSurfaceGetWidth(IOSurfaceRef);
size_t IOSurfaceGetHeight(IOSurfaceRef);
uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef);
CFTypeRef CFDictionaryGetValue(CFTypeRef, const void *);
uint8_t CFNumberGetValue(CFTypeRef, long type, void *value);
CFTypeRef CFStringCreateWithCString(CFTypeRef, const char *, uint32_t);
int snprintf(char *, size_t, const char *, ...);
const char *getprogname(void);
void *malloc(size_t);
void free(void *);
typedef struct dispatch_queue_s *dispatch_queue_t;
dispatch_queue_t dispatch_queue_create(const char *, void *);
void dispatch_async_f(dispatch_queue_t, void *, void (*)(void *));
uint64_t mach_absolute_time(void);

enum { EMU_SCALE = 0x28 };

#define kIOSurfaceLockReadOnly  1
#define kIOReturnUnsupported    0xe00002c7

/* one surface as the host sees it (s5l8930x hw/arm/emuscale.c) */
typedef struct {
    uint32_t format, width, height, planes;
    uint32_t va[3], bpr[3];
    uint32_t x, y, w, h;                /* the rectangle */
} ScaleSurface;

typedef struct {
    ScaleSurface src, dst;
    uint32_t transform;
} ScaleRequest;

static void describe(ScaleSurface *s, IOSurfaceRef surf, uint32_t x, uint32_t y,
                     uint32_t w, uint32_t h)
{
    size_t n = IOSurfaceGetPlaneCount(surf);

    s->format = IOSurfaceGetPixelFormat(surf);
    s->width = IOSurfaceGetWidth(surf);
    s->height = IOSurfaceGetHeight(surf);
    s->planes = n ? n : 1;
    if (s->planes > 3) {
        s->planes = 3;
    }
    for (uint32_t i = 0; i < s->planes; i++) {
        s->va[i] = (uint32_t)(uintptr_t)(n ? IOSurfaceGetBaseAddressOfPlane(surf, i)
                                           : IOSurfaceGetBaseAddress(surf));
        s->bpr[i] = n ? IOSurfaceGetBytesPerRowOfPlane(surf, i)
                      : IOSurfaceGetBytesPerRow(surf);
    }
    s->x = x;
    s->y = y;
    s->w = w ? w : s->width;
    s->h = h ? h : s->height;
}

static uint32_t transform_of(CFTypeRef options)
{
    static CFTypeRef key;
    CFTypeRef v;
    int32_t t = 0;

    if (!options) {
        return 0;
    }
    if (!key) {
        key = CFStringCreateWithCString(NULL, "Transform", 0x08000100);
    }
    v = CFDictionaryGetValue(options, key);
    if (v) {
        CFNumberGetValue(v, 9 /* kCFNumberIntType */, &t);
    }
    return t;
}

static uint32_t scale(IOSurfaceRef src, uint32_t sx, uint32_t sy, uint32_t sw,
                      uint32_t sh, IOSurfaceRef dst, uint32_t dx, uint32_t dy,
                      uint32_t dw, uint32_t dh, CFTypeRef options)
{
    ScaleRequest q;
    uint32_t seed, r;

    if (!src || !dst) {
        return kIOReturnUnsupported;
    }
    IOSurfaceLock(src, kIOSurfaceLockReadOnly, &seed);
    IOSurfaceLock(dst, 0, &seed);
    describe(&q.src, src, sx, sy, sw, sh);
    describe(&q.dst, dst, dx, dy, dw, dh);
    q.transform = transform_of(options);
    {
        static int calls;
        uint64_t t0 = mach_absolute_time();

        r = emu_call6(EMU_SCALE, (uint32_t)(uintptr_t)&q, sizeof(q), 0, 0, 0);
        static uint32_t seen[16][6];
        uint32_t sig[6] = { q.src.format, q.src.w << 16 | q.src.h, q.dst.format,
                            q.dst.w << 16 | q.dst.h, q.transform, r };
        int fresh = 1;

        for (int i = 0; i < 16; i++) {
            if (!memcmp(seen[i], sig, sizeof(sig))) {
                fresh = 0;
            }
        }
        if (fresh) {
            memcpy(seen[calls % 16], sig, sizeof(sig));
        }
        static int debug = -1;

        if (debug < 0) {
            debug = emu_query(EMU_Q_SCALE) == 2;  /* SCALE_DEBUG=1 on the host */
        }
        if (debug && fresh) {
            char m[300];

            snprintf(m, sizeof(m), "emuscale: %s: %.4s %ux%u (%u,%u bpr %u) -> %.4s %ux%u "
                     "(%u,%u of %ux%u, bpr %u), transform %#x: %s in %u us\n", getprogname(),
                     (char *)&(uint32_t){ __builtin_bswap32(q.src.format) }, q.src.w, q.src.h,
                     q.src.x, q.src.y, q.src.bpr[0],
                     (char *)&(uint32_t){ __builtin_bswap32(q.dst.format) }, q.dst.w, q.dst.h,
                     q.dst.x, q.dst.y, q.dst.width, q.dst.height, q.dst.bpr[0],
                     q.transform,
                     r ? "unsupported" : "done",
                     (unsigned)((mach_absolute_time() - t0) / 24));
            emu_log(m);
        }
    }
    IOSurfaceUnlock(dst, 0, &seed);
    IOSurfaceUnlock(src, kIOSurfaceLockReadOnly, &seed);
    return r ? kIOReturnUnsupported : 0;
}

typedef void (*Completion)(void *refcon1, uint32_t result, void *refcon2);

typedef struct {
    Completion fn;
    void *refcon1, *refcon2;
    uint32_t result;
} Done;

static void call_done(void *ctx)
{
    Done *d = ctx;

    d->fn(d->refcon1, d->result, d->refcon2);
    free(d);
}

/* the work is done: the completion, if there is one, follows */
static uint32_t complete(uint32_t r, void *fn, void *refcon1, void *refcon2)
{
    static dispatch_queue_t q;
    Done *d;

    if (!fn) {
        return r;
    }
    if (!q) {
        q = dispatch_queue_create("emuscale.completions", NULL);
    }
    d = malloc(sizeof(*d));
    d->fn = (Completion)fn;
    d->refcon1 = refcon1;
    d->refcon2 = refcon2;
    d->result = r;
    dispatch_async_f(q, d, call_done);
    return r;
}

uint32_t emuscale_TransferSurface(void *accel, IOSurfaceRef src, IOSurfaceRef dst,
                                  CFTypeRef options, void *a4, void *a5, void *a6)
{
    return complete(scale(src, 0, 0, 0, 0, dst, 0, 0, 0, 0, options), a4, a5, a6);
}

uint32_t emuscale_BlitSurface(void *accel, IOSurfaceRef src, uint32_t sx, uint32_t sy,
                              uint32_t sw, uint32_t sh, uint32_t z0, uint32_t z1,
                              IOSurfaceRef dst, uint32_t dx, uint32_t dy, uint32_t dw,
                              uint32_t dh, uint32_t z2, uint32_t z3, CFTypeRef options,
                              void *a16, void *a17, void *a18)
{
    return complete(scale(src, sx, sy, sw, sh, dst, dx, dy, dw, dh, options),
                    a16, a17, a18);
}
