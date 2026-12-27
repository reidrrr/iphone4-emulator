/*
 * libemuvxd: the iPhone 4's video decoder, forwarded to the host.
 *
 * VideoToolbox's decoder plugins for this device (MP4VH2, H264H2 in
 * /System/Library/VideoDecoders) decode through eight functions of the
 * private AppleVXD375Framework, which drive the vxd block the emulator
 * doesn't model. libemuload interposes them and, when the host decodes
 * video (EMU_Q_VIDEO), calls these instead: served from the host (hostfs)
 * like libemugl, so they can change without rebuilding the system image.
 *
 * How the plugins use the API (from their code):
 *   OpenConnection(&conn); SetParameter(conn, 1, &callback);
 *   SetParameter(conn, 2, refcon) (their state; +4 holds the stream's
 *   format description); InitializeDecoder(conn, {codec (1 MPEG-4,
 *   2 H.264), width, height, ...}); SetParameter(conn, 3, pool) (the
 *   session's pixel buffer pool, '420v');
 *   per frame: GetParameter(conn, 7, {buffer, size}) (an input buffer of
 *   that size), then DecodeFrame(conn, {buffer, size, slot}); the picture
 *   comes back through callback(refcon, slot, pixelBuffer, status).
 * Here decoding is synchronous: the callback runs, for each picture ready,
 * before DecodeFrame returns.
 */
#include <stddef.h>
#include <stdint.h>
#include "emu.h"

typedef const void *CFTypeRef;
typedef const void *CFStringRef;
typedef const void *CFDictionaryRef;
typedef const void *CFDataRef;
typedef long CFIndex;
typedef void *CVPixelBufferRef;
typedef void *CVPixelBufferPoolRef;

extern const CFStringRef kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms;
CFTypeRef CMFormatDescriptionGetExtension(const void *fd, CFStringRef key);
CFTypeRef CFDictionaryGetValue(CFDictionaryRef d, const void *key);
CFStringRef CFStringCreateWithCString(const void *alloc, const char *s,
                                      uint32_t enc);
unsigned long CFGetTypeID(CFTypeRef t);
unsigned long CFDataGetTypeID(void);
unsigned long CFArrayGetTypeID(void);
CFIndex CFArrayGetCount(CFTypeRef a);
CFTypeRef CFArrayGetValueAtIndex(CFTypeRef a, CFIndex i);
const uint8_t *CFDataGetBytePtr(CFDataRef d);
CFIndex CFDataGetLength(CFDataRef d);
void CFRelease(CFTypeRef t);
int CVPixelBufferPoolCreatePixelBuffer(const void *alloc, CVPixelBufferPoolRef pool,
                                       CVPixelBufferRef *out);
int CVPixelBufferLockBaseAddress(CVPixelBufferRef pb, uint64_t flags);
int CVPixelBufferUnlockBaseAddress(CVPixelBufferRef pb, uint64_t flags);
void *CVPixelBufferGetBaseAddressOfPlane(CVPixelBufferRef pb, size_t plane);
size_t CVPixelBufferGetBytesPerRowOfPlane(CVPixelBufferRef pb, size_t plane);
size_t CVPixelBufferGetWidth(CVPixelBufferRef pb);
size_t CVPixelBufferGetHeight(CVPixelBufferRef pb);
void CVPixelBufferRelease(CVPixelBufferRef pb);
void *calloc(size_t n, size_t size);
void *realloc(void *p, size_t n);
void free(void *p);
int snprintf(char *str, size_t size, const char *format, ...);

enum {
    EMU_VXD_OPEN = 0x20,
    EMU_VXD_INIT,
    EMU_VXD_DECODE,
    EMU_VXD_OUTPUT,
    EMU_VXD_CLOSE,
};

typedef void (*VxdCallback)(void *refcon, uint8_t slot, CVPixelBufferRef pb,
                            int status);

typedef struct {
    uint32_t host;
    VxdCallback cb;
    void *refcon;
    CVPixelBufferPoolRef pool;
    uint8_t *in;                    /* input buffer (GetParameter 7) */
    uint32_t in_size;
    uint32_t frames;
} Vxd;

typedef struct {
    uint8_t *data;
    uint32_t size, slot;
} VxdFrame;

static void vlog(const char *fmt, uint32_t a, uint32_t b, uint32_t c)
{
    char buf[160];

    if (emu_query(EMU_Q_GL_DEBUG)) {
        snprintf(buf, sizeof(buf), fmt, a, b, c);
        emu_log(buf);
    }
}

int vxd_CheckPlatform(void)
{
    return 1;
}

int vxd_OpenConnection(Vxd **out)
{
    Vxd *v = calloc(1, sizeof(*v));

    v->host = emu_call6(EMU_VXD_OPEN, 0, 0, 0, 0, 0);
    if (!v->host) {
        free(v);
        return -1;
    }
    *out = v;
    return 0;
}

int vxd_CloseConnection(Vxd *v)
{
    emu_call6(EMU_VXD_CLOSE, v->host, 0, 0, 0, 0);
    free(v->in);
    free(v);
    return 0;
}

int vxd_SetParameter(Vxd *v, uint32_t id, void *value)
{
    switch (id) {
    case 1:                             /* the display callback */
        v->cb = *(VxdCallback *)value;
        break;
    case 2:                             /* its refcon: the plugin's state */
        v->refcon = value;
        break;
    case 3:                             /* the session's pixel buffer pool */
        v->pool = value;
        break;
    }
    return 0;
}

int vxd_GetParameter(Vxd *v, uint32_t id, void *out)
{
    switch (id) {
    case 7: {                           /* an input buffer: {ptr, size} */
        struct { uint8_t *ptr; uint32_t size; } *b = out;

        if (b->size > v->in_size) {
            v->in = realloc(v->in, b->size);
            v->in_size = b->size;
        }
        b->ptr = v->in;
        break;
    }
    case 8:                             /* a capability flag: none */
        *(uint32_t *)out = 0;
        break;
    }
    return 0;
}

/* the stream's configuration atom (esds, avcC) from the plugin's state */
static CFDataRef config_atom(Vxd *v, const char *name)
{
    const void *fd = v->refcon ? *(const void **)((char *)v->refcon + 4) : NULL;
    CFDictionaryRef atoms = fd ? CMFormatDescriptionGetExtension(fd,
        kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms) : NULL;
    CFStringRef key;
    CFTypeRef atom;

    if (!atoms) {
        return NULL;
    }
    key = CFStringCreateWithCString(NULL, name, 0x08000100);
    atom = CFDictionaryGetValue(atoms, key);
    CFRelease(key);
    if (atom && CFGetTypeID(atom) == CFArrayGetTypeID()) {
        atom = CFArrayGetCount(atom) ? CFArrayGetValueAtIndex(atom, 0) : NULL;
    }
    return atom && CFGetTypeID(atom) == CFDataGetTypeID() ? atom : NULL;
}

int vxd_InitializeDecoder(Vxd *v, const uint32_t *p)
{
    CFDataRef cfg = config_atom(v, p[0] == 2 ? "avcC" : "esds");

    vlog("emuvxd: codec %u, %ux%u\n", p[0], p[1], p[2]);
    return emu_call7(EMU_VXD_INIT, v->host, p[0], p[1], p[2],
                     cfg ? (uint32_t)(uintptr_t)CFDataGetBytePtr(cfg) : 0,
                     cfg ? CFDataGetLength(cfg) : 0) ? -1 : 0;
}

int vxd_TerminateDecoder(Vxd *v)
{
    return 0;
}

int vxd_DecodeFrame(Vxd *v, VxdFrame *f)
{
    uint32_t r = emu_call6(EMU_VXD_DECODE, v->host,
                           (uint32_t)(uintptr_t)f->data, f->size, f->slot, 0);

    if (++v->frames <= 2) {
        vlog("emuvxd: frame %u (%u bytes): %u\n", v->frames, f->size, r);
    }
    /*
     * Each ready picture, tagged with the slot of the frame it is (B-frames
     * come back in decoding order, not the order sent).
     */
    while (!r && v->cb && v->pool) {
        CVPixelBufferRef pb = NULL;
        uint32_t slot;

        if (CVPixelBufferPoolCreatePixelBuffer(NULL, v->pool, &pb) || !pb) {
            break;
        }
        CVPixelBufferLockBaseAddress(pb, 0);
        slot = emu_call7(EMU_VXD_OUTPUT, v->host,
            (uint32_t)(uintptr_t)CVPixelBufferGetBaseAddressOfPlane(pb, 0),
            CVPixelBufferGetBytesPerRowOfPlane(pb, 0),
            (uint32_t)(uintptr_t)CVPixelBufferGetBaseAddressOfPlane(pb, 1),
            CVPixelBufferGetBytesPerRowOfPlane(pb, 1),
            CVPixelBufferGetWidth(pb) | CVPixelBufferGetHeight(pb) << 16);
        CVPixelBufferUnlockBaseAddress(pb, 0);
        if (slot == ~0u) {
            CVPixelBufferRelease(pb);
            break;
        }
        v->cb(v->refcon, slot, pb, 0);
        CVPixelBufferRelease(pb);
    }
    return 0;
}
