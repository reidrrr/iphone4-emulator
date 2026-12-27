/*
 * libemuload: injected into every process (DYLD_INSERT_LIBRARIES from
 * /etc/launchd.conf and backboardd's plist, set by tools/mksystem.sh). It
 * stays small and fixed; the GL forwarding itself lives in libemugl.dylib,
 * which this fetches from the host (hostfs service) the first time a
 * process asks for the GL engine, so it can change without rebuilding the
 * system image.
 *
 * When the host has GL forwarding on (machine property gl=on):
 *   - backboardd gets CA_ENABLE_OGL=1, so QuartzCore takes its OpenGL ES
 *     path, as on the real phone, instead of the software compositor;
 *   - EAGL (OpenGLES.framework) finds its GL engine by dlsym-ing the gli*
 *     entry points of GLEngine.bundle. dlsym is interposed so those names
 *     resolve to libemugl, which forwards GL to the host GPU; so apps' own
 *     OpenGL ES works too.
 * With it off, nothing changes (the software compositor stays).
 */
#include <stddef.h>
#include "emu.h"

void *dlopen(const char *path, int mode);
void *dlsym(void *handle, const char *symbol);
char *dlerror(void);
int setenv(const char *name, const char *value, int overwrite);
int getpid(void);
int snprintf(char *str, size_t size, const char *format, ...);
int open(const char *path, int flags, ...);
long write(int fd, const void *buf, size_t n);
int close(int fd);
int rename(const char *from, const char *to);
int unlink(const char *path);
void *malloc(size_t n);
void free(void *p);
char *strstr(const char *h, const char *n);
char *getenv(const char *name);
const char *getprogname(void);
int strcmp(const char *a, const char *b);

#define O_WRONLY 0x0001
#define O_CREAT  0x0200
#define O_TRUNC  0x0400
#define RTLD_NOW 0x2

static int gl_on, tried;
static char inject[96];
static void *injected;              /* the process's inject-*.dylib */
static void *emugl;
static void *(*emugl_lookup)(const char *name);

static void logf1(const char *fmt, const char *s)
{
    char buf[256];

    snprintf(buf, sizeof(buf), fmt, s);
    emu_log(buf);
}

/*
 * Copy a library from the host (hostfs) into the guest and load it: through
 * the process's own temporary directory ($TMPDIR, which sandboxed apps may
 * write), removed again once loaded.
 */
static void *load_host(const char *name)
{
    const char *dir = getenv("TMPDIR");
    uint32_t size = emu_file_size(name), got;
    char path[256];
    void *buf, *h;
    int fd;

    if (size == ~0u) {
        logf1("emuload: no %s on the host\n", name);
        return NULL;
    }
    buf = malloc(size);
    got = emu_file_read(name, 0, buf, size);
    snprintf(path, sizeof(path), "%s/%d.%s",
             dir && dir[0] ? dir : "/private/var/tmp", getpid(), name);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (fd < 0 || got != size || write(fd, buf, size) != (long)size) {
        logf1("emuload: cannot write %s\n", path);
        if (fd >= 0) {
            close(fd);
        }
        free(buf);
        return NULL;
    }
    close(fd);
    free(buf);
    h = dlopen(path, RTLD_NOW);
    unlink(path);
    if (!h) {
        logf1("emuload: dlopen: %s\n", dlerror());
    }
    return h;
}

static void load_emugl(void)
{
    if (tried || !gl_on) {
        return;
    }
    tried = 1;
    emugl = load_host("libemugl.dylib");
    if (emugl) {
        emugl_lookup = (void *(*)(const char *))dlsym(emugl, "emugl_lookup");
        logf1("emuload: libemugl loaded in %s\n", getprogname());
    }
}

/*
 * The JPEG unit. The emulator doesn't model it, so the device tree hides it
 * (tools/run.sh) and AppleJPEGDriver never starts. Celestial's JPEG code,
 * which assumes the unit (the phone always has one), needs two changes,
 * made to its code in each process as it loads:
 *
 * - __initalizeService (run once, under pthread_once) looks the service up
 *   and, finding none, asks __internalCheckSupportsDCTDownScaling, which
 *   runs the same pthread_once again and waits on itself forever. That
 *   call is skipped (two NOPs): with no unit, DCT scaling is unsupported,
 *   the default.
 * - FigAspenCreateJPEGFromCVPixelBuffer (the camera's photos) gives up
 *   when the unit can't be opened; when the unit fails to encode, it
 *   encodes in software. The branch for the first now goes to the second.
 *   A 5 MP photo then takes about 2 s, as on the phone.
 */
void _dyld_register_func_for_add_image(void (*fn)(const void *mh, long slide));
int vm_protect(unsigned task, uintptr_t addr, size_t size, int set_max, int prot);
extern unsigned mach_task_self_;
void sys_icache_invalidate(void *start, size_t len);

#define CELESTIAL_HEADER    0x33d7e000      /* unslid, iOS 6.1.3 10B329 */

/* replace @len bytes at unslid @addr of Celestial (at @mh), if as expected */
static void celestial_patch(const void *mh, uint32_t addr, const uint8_t *expect,
                            const uint8_t *bytes, size_t len)
{
    uint8_t *p = (uint8_t *)mh + (addr - CELESTIAL_HEADER);
    uintptr_t page = (uintptr_t)p & ~0xfffu;

    if (!memcmp(p, bytes, len)) {
        return;                         /* done already */
    }
    if (memcmp(p, expect, len) != 0) {
        logf1("emuload: Celestial not as expected in %s: JPEG may fail\n",
              getprogname());
        return;
    }
    if (vm_protect(mach_task_self_, page, 0x1000, 0, 0x1 | 0x2 | 0x10) != 0) {
        logf1("emuload: can't patch Celestial in %s: JPEG may fail\n",
              getprogname());               /* READ | WRITE | COPY */
        return;
    }
    memcpy(p, bytes, len);
    vm_protect(mach_task_self_, page, 0x1000, 0, 0x1 | 0x4);   /* READ | EXECUTE */
    sys_icache_invalidate(p, len);
}

static void jpeg_patch(const void *mh, long slide)
{
    /* in __initalizeService: bl __internalCheckSupportsDCTDownScaling */
    static const uint8_t dct_was[4] = { 0x00, 0xf0, 0x61, 0xf9 };
    static const uint8_t dct_now[4] = { 0x00, 0xbf, 0x00, 0xbf };   /* nop; nop */
    /* in FigAspenCreateJPEGFromCVPixelBuffer: cmp r5, #0 (the connection) */
    static const uint8_t open_was[4] = { 0x00, 0x2d, 0x59, 0xd0 };  /* beq give up */
    static const uint8_t open_now[4] = { 0x00, 0x2d, 0x48, 0xd0 };  /* beq software */

    if ((uintptr_t)mh != CELESTIAL_HEADER + (uintptr_t)slide) {
        return;
    }
    celestial_patch(mh, 0x33d9ea7a, dct_was, dct_now, 4);
    celestial_patch(mh, 0x33d9e136, open_was, open_now, 4);
}

__attribute__((constructor))
static void emuload_init(void)
{
    if (emu_query(EMU_Q_VERSION) != 1) {
        return;
    }
    gl_on = emu_query(EMU_Q_GL);
    _dyld_register_func_for_add_image(jpeg_patch);
    if (gl_on && !strcmp(getprogname(), "backboardd")) {
        setenv("CA_ENABLE_OGL", "1", 1);
        load_emugl();
    }
    /* development: helpers/inject-<process>.dylib is loaded into <process> */
    snprintf(inject, sizeof(inject), "inject-%s.dylib", getprogname());
    if (emu_file_size(inject) != ~0u && (injected = load_host(inject))) {
        logf1("emuload: %s loaded\n", inject);
    }
}

/*
 * The cameras. Celestial dlsyms H3ISPCaptureDeviceCreate from the ISP's
 * camera plugin; with the host providing cameras (EMU_Q_CAMERA) that is
 * libemucam's (helpers/emucam.c, fetched from the host on first use).
 */
static void *camera_create(void)
{
    static void *emucam;
    static int cam_tried;

    if (!cam_tried) {
        cam_tried = 1;
        if (emu_query(EMU_Q_CAMERA)) {
            emucam = load_host("libemucam.dylib");
            logf1(emucam ? "emuload: libemucam loaded in %s\n" :
                           "emuload: no libemucam in %s\n", getprogname());
        }
    }
    return emucam ? dlsym(emucam, "emucam_H3ISPCaptureDeviceCreate") : NULL;
}

/*
 * The video encoder. VideoToolbox dlsyms H264H2EncoderRegister from the
 * A4's H.264 encoder plugin, which drives hardware the emulator doesn't
 * model; with the host encoding (EMU_Q_VENC) it gets libemuvenc's
 * (helpers/emuvenc.c, fetched from the host), which registers an encoder
 * that does it on the host.
 */
static void *venc_register(void)
{
    static void *emuvenc;
    static int venc_tried;

    if (!venc_tried) {
        venc_tried = 1;
        if (emu_query(EMU_Q_VENC)) {
            emuvenc = load_host("libemuvenc.dylib");
            logf1(emuvenc ? "emuload: libemuvenc loaded in %s\n" :
                            "emuload: no libemuvenc in %s\n", getprogname());
        }
    }
    return emuvenc ? dlsym(emuvenc, "emuvenc_H264H2EncoderRegister") : NULL;
}

/* EAGL's engine lookups: gli* names from GLEngine.bundle; the cameras; the
   video encoder. NULL: not ours, use the real dlsym. */
__attribute__((noinline))
static void *emuload_dlsym_ours(const char *symbol)
{
    void *p;

    if (symbol && !strcmp(symbol, "H3ISPCaptureDeviceCreate") &&
        (p = camera_create())) {
        return p;
    }
    if (symbol && !strcmp(symbol, "H264H2EncoderRegister") && (p = venc_register())) {
        return p;
    }
    if (gl_on && symbol && symbol[0] == 'g' && symbol[1] == 'l' &&
        symbol[2] == 'i') {
        load_emugl();
        p = emugl_lookup ? emugl_lookup(symbol) : NULL;
        logf1(p ? "emuload: dlsym %s -> libemugl\n" :
                  "emuload: dlsym %s (not provided)\n", symbol);
        if (p) {
            return p;
        }
    }
    return NULL;
}

/*
 * dlsym and dlopen look at who called them: dlsym(RTLD_NEXT or RTLD_SELF,
 * ...) searches from the caller's image, and dlopen resolves @loader_path
 * and @rpath against it. dyld takes the caller from the return address, so
 * these wrappers must reach the real functions by a tail call (the app's
 * return address still in lr), never a call of their own: with a call,
 * the caller is libemuload, and dlsym(RTLD_NEXT, ...) from an app finds
 * only what loaded after libemuload. (Bad Piggies hooks AudioOutputUnitStop
 * that way, got NULL, and crashed on launch: FINDINGS-34.) musttail makes
 * the compiler refuse to build anything else.
 */
static void *emuload_dlsym(void *handle, const char *symbol)
{
    void *p = emuload_dlsym_ours(symbol);

    if (p) {
        return p;
    }
    __attribute__((musttail)) return dlsym(handle, symbol);
}

__attribute__((noinline))
static void emuload_dlopen_log(const char *path)
{
    if (gl_on && path && (strstr(path, "GL") || strstr(path, "OpenGLES"))) {
        logf1("emuload: dlopen %s\n", path);
    }
}

static void *emuload_dlopen(const char *path, int mode)
{
    emuload_dlopen_log(path);
    __attribute__((musttail)) return dlopen(path, mode);
}

/*
 * EAGL's share groups hold libGFXShared state created from the GL driver
 * plugin named in the pixel format; with GL forwarded there is no driver,
 * so the state is just a token identifying the share group to the host.
 */
/*
 * Weak: most processes load neither GFXShared nor IOMobileFramebuffer, and
 * an interposer whose original is missing is then simply not applied
 * (a strong reference would stop the process from launching).
 */
#define WEAK __attribute__((weak_import))
WEAK void *gfxCreateSharedState(void **plugin, int n, int compute);
WEAK void gfxRetainSharedStateAndHash(void *state, int x);
WEAK void gfxReleaseSharedStateAndHash(void *state, int x);

/*
 * Each interposed function below goes to libemugl's version when it has
 * one (emugl_lookup), so behaviour can change without rebuilding the
 * system image; otherwise to the original.
 */
#define OVERRIDE(name) \
    (gl_on && emugl_lookup ? emugl_lookup(#name) : NULL)

static void *emuload_gfx_create(void **plugin, int n, int compute)
{
    void *(*f)(void **, int, int) = OVERRIDE(gfxCreateSharedState);

    return f ? f(plugin, n, compute) : gfxCreateSharedState(plugin, n, compute);
}

static void emuload_gfx_retain(void *state, int x)
{
    void (*f)(void *, int) = OVERRIDE(gfxRetainSharedStateAndHash);

    if (f) {
        f(state, x);
    } else {
        gfxRetainSharedStateAndHash(state, x);
    }
}

static void emuload_gfx_release(void *state, int x)
{
    void (*f)(void *, int) = OVERRIDE(gfxReleaseSharedStateAndHash);

    if (f) {
        f(state, x);
    } else {
        gfxReleaseSharedStateAndHash(state, x);
    }
}

/*
 * The display swap. With GL forwarded, the GPU's drawing reaches guest
 * memory only when libemugl writes it back, which it does here, just before
 * EAGL signals the swap on QuartzCore's own framebuffer connection. The
 * original is passed along: libemugl's own calls would come back here.
 */
typedef const void *IOMobileFramebufferRef;
WEAK int IOMobileFramebufferSwapSignal(IOMobileFramebufferRef fb,
                                       uint32_t swap, uint32_t layer,
                                       uint32_t x);

/* four register arguments passed through untouched (fb, swap, layer, ?) */
static int emuload_swap_signal(IOMobileFramebufferRef fb, uint32_t swap,
                               uint32_t layer, uint32_t x)
{
    int (*f)(IOMobileFramebufferRef, uint32_t, uint32_t, uint32_t, void *) =
        OVERRIDE(IOMobileFramebufferSwapSignal);

    return f ? f(fb, swap, layer, x, (void *)IOMobileFramebufferSwapSignal)
             : IOMobileFramebufferSwapSignal(fb, swap, layer, x);
}

/*
 * Code signatures of apps being installed: installd asks libmis. The
 * process's injected library decides if it has a hook for it
 * (helpers/appsync.c as inject-installd.dylib), else libmis does.
 */
typedef const void *CFTypeRef;
WEAK int MISValidateSignatureAndCopyInfo(CFTypeRef path, CFTypeRef options,
                                         CFTypeRef *info);

static int emuload_mis_validate(CFTypeRef path, CFTypeRef options,
                                CFTypeRef *info)
{
    int (*f)(CFTypeRef, CFTypeRef, CFTypeRef *, void *) = injected ?
        dlsym(injected, "emuhook_MISValidateSignatureAndCopyInfo") : NULL;

    return f ? f(path, options, info, (void *)MISValidateSignatureAndCopyInfo)
             : MISValidateSignatureAndCopyInfo(path, options, info);
}

/*
 * The video decoder. VideoToolbox's decoder plugins for this device
 * decode through AppleVXD375Framework, which drives hardware the emulator
 * doesn't have. When the host decodes video (EMU_Q_VIDEO), libemuvxd.dylib
 * (helpers/emuvxd.c, fetched from the host on first use) takes those
 * calls. The framework is weak-linked (Makefile) so that it is loaded, and
 * its functions interposable, in every process: the plugins that call it
 * are only loaded later.
 */
WEAK int AppleVXD375CheckPlatform(void);
WEAK int AppleVXD375OpenConnection(void *out);
WEAK int AppleVXD375CloseConnection(void *conn);
WEAK int AppleVXD375InitializeDecoder(void *conn, void *params);
WEAK int AppleVXD375TerminateDecoder(void *conn);
WEAK int AppleVXD375DecodeFrame(void *conn, void *frame);
WEAK int AppleVXD375GetParameter(void *conn, uint32_t id, void *out);
WEAK int AppleVXD375SetParameter(void *conn, uint32_t id, void *value);

static void *emuvxd;
static int vxd_tried;

/* libemuvxd's vxd_<name>, or NULL to use the original */
static void *vxd_fn(const char *name)
{
    char sym[48];

    if (!vxd_tried) {
        vxd_tried = 1;
        if (emu_query(EMU_Q_VIDEO)) {
            emuvxd = load_host("libemuvxd.dylib");
            logf1(emuvxd ? "emuload: libemuvxd loaded in %s\n" :
                           "emuload: no libemuvxd in %s\n", getprogname());
        }
    }
    if (!emuvxd) {
        return NULL;
    }
    snprintf(sym, sizeof(sym), "vxd_%s", name);
    return dlsym(emuvxd, sym);
}

#define VXD(ret, name, params, args)                                        \
    static ret emuload_vxd_##name params                                    \
    {                                                                       \
        ret (*f) params = vxd_fn(#name);                                    \
        return f ? f args : AppleVXD375##name args;                         \
    }
VXD(int, CheckPlatform, (void), ())
VXD(int, OpenConnection, (void *out), (out))
VXD(int, CloseConnection, (void *conn), (conn))
VXD(int, InitializeDecoder, (void *conn, void *params), (conn, params))
VXD(int, TerminateDecoder, (void *conn), (conn))
VXD(int, DecodeFrame, (void *conn, void *frame), (conn, frame))
VXD(int, GetParameter, (void *conn, uint32_t id, void *out), (conn, id, out))
VXD(int, SetParameter, (void *conn, uint32_t id, void *value), (conn, id, value))

/*
 * The M2 scaler. VideoToolbox scales, converts and rotates images on it
 * through these two IOSurface.framework calls; the emulator has no scaler
 * (a request waits forever), so when the host does the work (EMU_Q_SCALE)
 * libemuscale.dylib (helpers/emuscale.c, fetched on first use) takes them.
 */
WEAK uint32_t IOSurfaceAcceleratorTransferSurface(void *accel, const void *src,
    const void *dst, const void *options, void *a4, void *a5, void *a6);
WEAK uint32_t IOSurfaceAcceleratorBlitSurface(void *accel, const void *src,
    uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh, uint32_t z0, uint32_t z1,
    const void *dst, uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh,
    uint32_t z2, uint32_t z3, const void *options, void *a16, void *a17, void *a18);

static void *scale_fn(const char *name)
{
    static void *emuscale;
    static int scale_tried;
    char sym[48];

    if (!scale_tried) {
        scale_tried = 1;
        if (emu_query(EMU_Q_SCALE)) {
            emuscale = load_host("libemuscale.dylib");
            logf1(emuscale ? "emuload: libemuscale loaded in %s\n" :
                             "emuload: no libemuscale in %s\n", getprogname());
        }
    }
    if (!emuscale) {
        return NULL;
    }
    snprintf(sym, sizeof(sym), "emuscale_%s", name);
    return dlsym(emuscale, sym);
}

static uint32_t emuload_transfer_surface(void *accel, const void *src, const void *dst,
                                         const void *options, void *a4, void *a5, void *a6)
{
    uint32_t (*f)(void *, const void *, const void *, const void *, void *, void *,
                  void *) = scale_fn("TransferSurface");

    return (f ? f : IOSurfaceAcceleratorTransferSurface)(accel, src, dst, options,
                                                          a4, a5, a6);
}

static uint32_t emuload_blit_surface(void *accel, const void *src, uint32_t sx,
    uint32_t sy, uint32_t sw, uint32_t sh, uint32_t z0, uint32_t z1, const void *dst,
    uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh, uint32_t z2, uint32_t z3,
    const void *options, void *a16, void *a17, void *a18)
{
    uint32_t (*f)(void *, const void *, uint32_t, uint32_t, uint32_t, uint32_t,
                  uint32_t, uint32_t, const void *, uint32_t, uint32_t, uint32_t,
                  uint32_t, uint32_t, uint32_t, const void *, void *, void *,
                  void *) = scale_fn("BlitSurface");

    return (f ? f : IOSurfaceAcceleratorBlitSurface)(accel, src, sx, sy, sw, sh, z0,
        z1, dst, dx, dy, dw, dh, z2, z3, options, a16, a17, a18);
}

__attribute__((used, section("__DATA,__interpose")))
static const struct { const void *replacement, *original; } interposers[] = {
    { (const void *)emuload_dlsym, (const void *)dlsym },
    { (const void *)emuload_dlopen, (const void *)dlopen },
    { (const void *)emuload_gfx_create, (const void *)gfxCreateSharedState },
    { (const void *)emuload_gfx_retain, (const void *)gfxRetainSharedStateAndHash },
    { (const void *)emuload_gfx_release, (const void *)gfxReleaseSharedStateAndHash },
    { (const void *)emuload_swap_signal, (const void *)IOMobileFramebufferSwapSignal },
    { (const void *)emuload_mis_validate, (const void *)MISValidateSignatureAndCopyInfo },
#define VXD_TUPLE(name) \
    { (const void *)emuload_vxd_##name, (const void *)AppleVXD375##name },
    VXD_TUPLE(CheckPlatform) VXD_TUPLE(OpenConnection)
    VXD_TUPLE(CloseConnection) VXD_TUPLE(InitializeDecoder)
    VXD_TUPLE(TerminateDecoder) VXD_TUPLE(DecodeFrame)
    VXD_TUPLE(GetParameter) VXD_TUPLE(SetParameter)
    { (const void *)emuload_transfer_surface, (const void *)IOSurfaceAcceleratorTransferSurface },
    { (const void *)emuload_blit_surface, (const void *)IOSurfaceAcceleratorBlitSurface },
};
