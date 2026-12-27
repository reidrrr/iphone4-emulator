/*
 * GL forwarding: the guest's OpenGL ES runs on the host GPU through ANGLE
 * (OpenGL ES on Metal). The guest side is helpers/emugl.c: EAGL's GL engine
 * replaced by thunks that pass each dispatch slot, r0-r3 and the stack
 * pointer here (hypercall EMU_GL_CALL). Slot signatures come from
 * emugl-gen.inc (tools/gen_emugl.py); all-scalar functions are called
 * directly, pointer-taking ones by the handlers below, which read and write
 * guest memory. See docs/notes/FINDINGS-26-gpu-path.md.
 *
 * Surfaces: QuartzCore renders into IOSurfaces bound to textures
 * (texImageIOSurface) and swaps them to the display. Such a texture is
 * recorded with the surface's physical pages. It is uploaded from guest
 * memory when those pages were written (QEMU's VGA dirty log) and, once
 * the GPU drew into it, written back to guest memory on glFlush/glFinish,
 * so the display pipe (which scans guest memory) shows it unchanged.
 *
 * Everything runs synchronously on the vCPU thread, which owns the EGL
 * contexts.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <mach-o/dyld.h>
#include "qemu/timer.h"
#include <dlfcn.h>
#include "qemu/error-report.h"
#include "exec/cpu-common.h"
#include "system/memory.h"
#include "system/physmem.h"
#include "hw/core/cpu.h"
#include "target/arm/cpu.h"
#include "accel/tcg/probe.h"
#include "exec/tlb-flags.h"
#include "accel/tcg/cpu-mmu-index.h"
#include "target/arm/internals.h"
#include "hw/arm/emugl.h"
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

/* ------------------------------------------------------------------ */
/* GL and EGL, loaded from ANGLE at run time                          */

typedef uint32_t GLenum, GLuint, GLbitfield;
typedef int32_t GLint, GLsizei;
typedef void *EGLDisplay, *EGLConfig, *EGLContext, *EGLSurface;
typedef int32_t EGLint;

static void *lib_egl, *lib_gles;
static EGLDisplay egl_dpy;
static EGLConfig egl_cfg;
static EGLSurface egl_pbuf;
static EGLContext (*p_eglCreateContext)(EGLDisplay, EGLConfig, EGLContext,
                                        const EGLint *);
static int (*p_eglDestroyContext)(EGLDisplay, EGLContext);
static int (*p_eglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
static void *(*p_eglCreateImageKHR)(EGLDisplay, EGLContext, EGLint, void *,
                                    const EGLint *);
static int (*p_eglDestroyImageKHR)(EGLDisplay, void *);

#define GL_FN(ret, name, args) static ret (*p_##name) args;
#define GL_FUNCS \
    GL_FN(void, glGetIntegerv, (GLenum, GLint *)) \
    GL_FN(void, glBindTexture, (GLenum, GLuint)) \
    GL_FN(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, \
                               GLenum, GLenum, const void *)) \
    GL_FN(void, glTexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, \
                                  GLsizei, GLenum, GLenum, const void *)) \
    GL_FN(void, glGenFramebuffers, (GLsizei, GLuint *)) \
    GL_FN(void, glBindFramebuffer, (GLenum, GLuint)) \
    GL_FN(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, \
                                         GLint)) \
    GL_FN(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, \
                               GLenum, void *)) \
    GL_FN(void, glPixelStorei, (GLenum, GLint)) \
    GL_FN(void, glGenBuffers, (GLsizei, GLuint *)) \
    GL_FN(void, glBindBuffer, (GLenum, GLuint)) \
    GL_FN(void, glBufferData, (GLenum, intptr_t, const void *, GLenum)) \
    GL_FN(void, glVertexAttribPointer, (GLuint, GLint, GLenum, uint8_t, \
                                        GLsizei, const void *)) \
    GL_FN(void, glFlush, (void)) \
    GL_FN(void, glFramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint)) \
    GL_FN(void, glRenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei)) \
    GL_FN(void, glBindRenderbuffer, (GLenum, GLuint)) \
    GL_FN(void, glUseProgram, (GLuint)) \
    GL_FN(uint8_t, glIsShader, (GLuint)) \
    GL_FN(void, glDeleteShader, (GLuint)) \
    GL_FN(void, glDeleteProgram, (GLuint)) \
    GL_FN(void *, glMapBufferRange, (GLenum, intptr_t, intptr_t, GLbitfield)) \
    GL_FN(uint8_t, glUnmapBuffer, (GLenum)) \
    GL_FN(void *, glFenceSync, (GLenum, GLbitfield)) \
    GL_FN(GLenum, glClientWaitSync, (void *, GLbitfield, uint64_t)) \
    GL_FN(void, glDeleteSync, (void *)) \
    GL_FN(void, glDeleteBuffers, (GLsizei, const GLuint *)) \
    GL_FN(GLenum, glGetError, (void)) \
    GL_FN(void, glGenTextures, (GLsizei, GLuint *)) \
    GL_FN(void, glDeleteTextures, (GLsizei, const GLuint *)) \
    GL_FN(void, glTexParameteri, (GLenum, GLenum, GLint)) \
    GL_FN(void, glGenRenderbuffers, (GLsizei, GLuint *)) \
    GL_FN(void, glDeleteRenderbuffers, (GLsizei, const GLuint *)) \
    GL_FN(void, glDeleteFramebuffers, (GLsizei, const GLuint *)) \
    GL_FN(void, glBlitFramebuffer, (GLint, GLint, GLint, GLint, GLint, GLint, \
                                    GLint, GLint, GLbitfield, GLenum)) \
    GL_FN(void, glBlitFramebufferNV, (GLint, GLint, GLint, GLint, GLint, GLint, \
                                      GLint, GLint, GLbitfield, GLenum)) \
    GL_FN(void, glCopyTexSubImage2D, (GLenum, GLint, GLint, GLint, GLint, GLint, \
                                      GLsizei, GLsizei)) \
    GL_FN(const char *, glGetString, (GLenum)) \
    GL_FN(void, glEnable, (GLenum)) \
    GL_FN(void, glDisable, (GLenum)) \
    GL_FN(void, glEGLImageTargetTexture2DOES, (GLenum, void *)) \
    GL_FN(void, glEGLImageTargetRenderbufferStorageOES, (GLenum, void *))
GL_FUNCS
#undef GL_FN

static void *fn_of[EMUGL_MAX_SLOTS];     /* host function per slot */

/* ------------------------------------------------------------------ */
/* Contexts, share groups, surfaces                                   */

#define EMUGL_TEX_FAST 4096

typedef struct EmuglShare {
    uint32_t key;               /* guest GLIShared pointer */
    EGLContext first;
    EGLContext disp;            /* the display's reader (main loop thread) */
    GLuint disp_fbo;
    struct EmuglCtx *aux;       /* ES 3, for what ES 1.1 can't set (tex_level) */
    struct EmuglSurf *surf_by_tex[EMUGL_TEX_FAST]; /* O(1) surface lookup by tex id */
    /*
     * Element buffers' contents (GByteArray, keyed by buffer name), as the
     * app uploaded them: a draw from one with vertex arrays in app memory
     * needs the highest index to know how much of the arrays to copy.
     */
    GHashTable *indices;
} EmuglShare;

typedef struct EmuglAttrib {
    uint32_t ptr;               /* guest pointer, or buffer offset */
    GLint size;
    GLenum type;
    uint8_t norm;
    GLsizei stride;
    bool enabled;
    GLuint buffer;              /* array buffer bound at pointer time */
} EmuglAttrib;

/*
 * Vertex arrays: ES 2's generic attributes 0-15, then ES 1.1's fixed ones
 * (glVertexPointer and friends; texture coordinates per client unit).
 */
#define EMUGL_GENERIC 16
enum {
    EMUGL_A_VERTEX = EMUGL_GENERIC,
    EMUGL_A_NORMAL,
    EMUGL_A_COLOR,
    EMUGL_A_POINTSIZE,
    EMUGL_A_TEXCOORD,                   /* + client texture unit */
};
#define EMUGL_UNITS 8
#define EMUGL_ATTRIBS (EMUGL_A_TEXCOORD + EMUGL_UNITS)

typedef struct EmuglCtx {
    uint32_t id;
    int api;                    /* 4 ES1, 8 ES2 */
    EGLContext egl;
    EmuglShare *share;
    GLuint array_buffer, element_buffer, draw_fbo, guest_read_fbo;
    struct EmuglSurf *draw_surf;/* cached color attachment surface of draw_fbo */
    GLuint active_unit, tex2d[EMUGL_UNITS];
    uint32_t surf_units_mask;   /* bit u set iff tex2d[u] is an EmuglSurf */
    uint32_t client_attr_mask;  /* bit i set iff attr[i] is client-side active */
    EmuglAttrib attr[EMUGL_ATTRIBS];
    /*
     * Vertex array objects (OES_vertex_array_object) hold the element
     * buffer binding and the attribute arrays: element_buffer and attr[]
     * above are the bound one's, and the others' are kept here (EmuglVao,
     * keyed by name + 1).
     */
    GLuint vao;
    GHashTable *vaos;
    GLuint client_unit;         /* glClientActiveTexture (ES 1.1) */
    GLuint stream_vbo, stream_ibo;
    GLint unpack_align;         /* guest's UNPACK_ALIGNMENT */
    GLint unpack_row_bytes;     /* APPLE_row_bytes: source row pitch, or 0 */
    GLuint read_fbo;            /* for write-backs */
    struct EmuglSurf *view;     /* EAGL drawable: renderbuffer + IOSurface */
    bool unflushed;             /* drew into a surface since its last flush */
    bool scissor_enabled;       /* GL_SCISSOR_TEST state (for in-ctx blit) */
    int8_t in_ctx_blit;         /* -1 untested, 0 use blitter, 1 glBlitFramebufferNV */
    GLuint view_read_fbo;       /* FBO in this ctx with v->rb attached */
    GLuint view_read_fbo_rb;
    /* zero-copy presents: the view renderbuffer's storage (view_storage) */
    void *rb_img, *rb_mtl;      /* image (of a Metal texture), storage of
                                   renderbuffer rb_img_of */
    GLuint rb_img_of, rb_img_w, rb_img_h;
    GLuint blit_rb, blit_fbo;   /* a texture of it and a framebuffer, in
                                   the blitter context */
    /* a frame presented before Core Animation had a buffer for it (stash) */
    void *stash_img, *stash_mtl;/* shared EGLImage for in-ctx stash */
    GLuint stash_tex, stash_fbo;/* in the blitter context */
    GLuint stash_c_tex, stash_c_fbo; /* in this context */
    GLuint stash_w, stash_h;
    bool stashed;
    bool stash_unflushed;       /* copied in this ctx, not yet flushed for blitter */
    /* reusable host scratch buffers to avoid per-call malloc/free */
    uint8_t *scratch, *vbuf_scratch;
    uint32_t scratch_cap, vbuf_cap;
} EmuglCtx;

typedef struct EmuglVao {
    GLuint element_buffer;
    uint32_t client_attr_mask;
    EmuglAttrib attr[EMUGL_ATTRIBS];
} EmuglVao;

static inline void attr_update_mask(EmuglCtx *c, int i)
{
    EmuglAttrib *a = &c->attr[i];

    if (a->enabled && !a->buffer && a->ptr) {
        c->client_attr_mask |= (1u << i);
    } else {
        c->client_attr_mask &= ~(1u << i);
    }
}

static inline void *ctx_scratch(EmuglCtx *c, uint32_t len)
{
    uint32_t need = len ? len : 1;

    if (unlikely(need > c->scratch_cap)) {
        uint32_t ncap = MAX(need, 65536u);

        c->scratch = g_realloc(c->scratch, ncap);
        c->scratch_cap = ncap;
    }
    return c->scratch;
}

static inline void *ctx_vbuf_scratch(EmuglCtx *c, uint32_t len)
{
    uint32_t need = len ? len : 1;

    if (unlikely(need > c->vbuf_cap)) {
        uint32_t ncap = MAX(need, 65536u);

        c->vbuf_scratch = g_realloc(c->vbuf_scratch, ncap);
        c->vbuf_cap = ncap;
    }
    return c->vbuf_scratch;
}

/* bind vertex array object @vao: the tracked state goes with it */
static void vao_switch(EmuglCtx *c, GLuint vao)
{
    EmuglVao *save, *load;

    if (!c->vaos) {
        c->vaos = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL,
                                        g_free);
    }
    save = g_hash_table_lookup(c->vaos, GUINT_TO_POINTER(c->vao + 1));
    if (!save) {
        save = g_new0(EmuglVao, 1);
        g_hash_table_insert(c->vaos, GUINT_TO_POINTER(c->vao + 1), save);
    }
    save->element_buffer = c->element_buffer;
    save->client_attr_mask = c->client_attr_mask;
    memcpy(save->attr, c->attr, sizeof(c->attr));
    load = g_hash_table_lookup(c->vaos, GUINT_TO_POINTER(vao + 1));
    if (load) {
        c->element_buffer = load->element_buffer;
        c->client_attr_mask = load->client_attr_mask;
        memcpy(c->attr, load->attr, sizeof(c->attr));
    } else {                            /* new: GL's initial state */
        c->element_buffer = 0;
        c->client_attr_mask = 0;
        memset(c->attr, 0, sizeof(c->attr));
    }
    c->vao = vao;
}

typedef struct EmuglSurf {
    EmuglShare *share;
    GLuint tex;
    uint32_t w, h, stride, fourcc;
    uint32_t npages, pages_cap;
    ram_addr_t *pages;          /* ram address of each page */
    uint32_t first_off;         /* offset of the data in the first page */
    uint32_t va;                /* where, in the process that bound it */
    uint64_t space;             /* that process (emugl_space) */
    /*
     * Draws into it (vCPU thread), how many a readback is queued for (in
     * pbo, done when fence signals), and how many guest memory holds.
     *
     * Surfaces on the display are read back by the display thread, but
     * never straight from the texture: ANGLE would wait for every GPU use
     * of it, including commands the vCPU has recorded but not submitted,
     * and the vCPU can't submit while the display thread holds the BQL.
     * So at each swap the vCPU queues a copy into a pixel buffer, adds a
     * fence and submits both; the display waits only on that.
     */
    uint32_t drawn, queued, synced;
    GLuint pbo;
    void *fence;
    uint32_t drawn_by;          /* context that drew it last */
    bool scanout;               /* shown by the display: read back there */
    bool guest_stale;           /* direct PBO scanout skipped surf_write */
    GLuint rb;                  /* a renderbuffer (EAGL view), not a texture */
    void *image;                /* shares an app's frames (EmuglImage) */
    struct EmuglSurf *next;
} EmuglSurf;

#define EMUGL_MAX_CTX 64

static EmuglCtx *ctxs[EMUGL_MAX_CTX];
static EmuglShare *shares[EMUGL_MAX_CTX];
static EmuglSurf *surfs;
/*
 * The display (main loop thread) reads scanned-out surfaces back itself;
 * this guards the surface list, surfaces' pages and the contexts table
 * against the vCPU thread changing them meanwhile.
 */
static QemuMutex emugl_lock;
static EGLSurface egl_pbuf_disp;
static EmuglShare *disp_cur;
static EmuglSurf *disp_last_surf;
static const void *disp_last_ds;
static uint32_t disp_last_synced;
static int disp_last_rotation;
static bool emugl_pace_on;

static inline bool surf_dirty(EmuglSurf *s)
{
    return qatomic_read(&s->drawn) != s->synced;
}
static EmuglCtx *cur;
static MemoryRegion *emugl_ram;
static hwaddr emugl_ram_base;
int emugl_debug;    /* EMUGL_DEBUG / gl-debug: 1 surfaces, 2 calls, 3 + errors */
static unsigned long logged_slots[(EMUGL_MAX_SLOTS + 63) / 64];

static inline float emugl_f(uint32_t w)
{
    float f;

    memcpy(&f, &w, 4);
    return f;
}

static inline G_GNUC_UNUSED uint32_t emugl_u(float f)
{
    uint32_t w;

    memcpy(&w, &f, 4);
    return w;
}

typedef struct EmuglSlot {
    const char *name;
    const char *kinds;
    int nwords;
} EmuglSlot;

#include "emugl-gen.inc"

static void make_current(EmuglCtx *c)
{
    if (cur != c) {
        p_eglMakeCurrent(egl_dpy, egl_pbuf, egl_pbuf, c ? c->egl : NULL);
        cur = c;
    }
}

/* ------------------------------------------------------------------ */
/* Loading ANGLE                                                       */

static void emugl_init_slot_meta(void);

static void *load_sym(void *lib, const char *name)
{
    return lib ? dlsym(lib, name) : NULL;
}

bool emugl_init(MemoryRegion *ram, hwaddr ram_base)
{
    const char *dir = getenv("EMUGL_ANGLE");
    g_autofree char *egl_path = NULL, *gles_path = NULL;
    EGLDisplay (*get_display)(EGLint, void *, const EGLint *);
    int (*initialize)(EGLDisplay, EGLint *, EGLint *);
    int (*choose)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
    EGLSurface (*pbuffer)(EGLDisplay, EGLConfig, const EGLint *);
    static const EGLint platform[] = { 0x3203, 0x3489, 0x3038 }; /* Metal */
    static const EGLint cfg_attr[] = {
        0x3033, 0x0001,                     /* SURFACE_TYPE: PBUFFER */
        0x3040, 0x0001 | 0x0004 | 0x0040,   /* ES1 | ES2 | ES3 */
        0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8,
        0x3025, 24, 0x3026, 8,              /* depth, stencil */
        0x3038 };
    static const EGLint pb_attr[] = { 0x3057, 1, 0x3056, 1, 0x3038 };
    EGLint major, minor, n;
    int i;

    emugl_debug = getenv("EMUGL_DEBUG") ? atoi(getenv("EMUGL_DEBUG")) : 0;
    if (!dir) {
        error_report("emugl: set EMUGL_ANGLE to the directory that holds "
                     "ANGLE's libEGL.dylib and libGLESv2.dylib");
        return false;
    }
    egl_path = g_build_filename(dir, "libEGL.dylib", NULL);
    gles_path = g_build_filename(dir, "libGLESv2.dylib", NULL);
    lib_egl = dlopen(egl_path, RTLD_NOW | RTLD_LOCAL);
    lib_gles = dlopen(gles_path, RTLD_NOW | RTLD_LOCAL);
    if (!lib_egl || !lib_gles) {
        error_report("emugl: cannot load ANGLE from %s (EMUGL_ANGLE): %s",
                     dir, dlerror());
        return false;
    }
    get_display = load_sym(lib_egl, "eglGetPlatformDisplayEXT");
    initialize = load_sym(lib_egl, "eglInitialize");
    choose = load_sym(lib_egl, "eglChooseConfig");
    pbuffer = load_sym(lib_egl, "eglCreatePbufferSurface");
    p_eglCreateContext = load_sym(lib_egl, "eglCreateContext");
    p_eglDestroyContext = load_sym(lib_egl, "eglDestroyContext");
    p_eglMakeCurrent = load_sym(lib_egl, "eglMakeCurrent");
    p_eglCreateImageKHR = load_sym(lib_egl, "eglCreateImageKHR");
    p_eglDestroyImageKHR = load_sym(lib_egl, "eglDestroyImageKHR");
    egl_dpy = get_display(0x3202, NULL, platform);
    if (!egl_dpy || !initialize(egl_dpy, &major, &minor) ||
        !choose(egl_dpy, cfg_attr, &egl_cfg, 1, &n) || n < 1) {
        error_report("emugl: EGL initialisation failed");
        return false;
    }
    egl_pbuf = pbuffer(egl_dpy, egl_cfg, pb_attr);
    egl_pbuf_disp = pbuffer(egl_dpy, egl_cfg, pb_attr);
    qemu_mutex_init(&emugl_lock);
#define GL_FN(ret, name, args) p_##name = load_sym(lib_gles, #name);
    GL_FUNCS
#undef GL_FN
    for (i = 0; i < EMUGL_NSLOTS; i++) {
        const char *name = emugl_slots[i].name;

        if (name) {
            fn_of[i] = load_sym(lib_gles, name);
            if (!fn_of[i]) {        /* glFooAPPLE -> glFoo, ANGLE's names */
                g_autofree char *base = g_strdup(name);
                char *sfx = g_strrstr(base, "APPLE");

                if (sfx && !sfx[5]) {
                    *sfx = 0;
                    fn_of[i] = load_sym(lib_gles, base);
                }
            }
        }
    }
    emugl_init_slot_meta();
    emugl_pace_on = getenv("PACE_TRACE") != NULL;
    emugl_ram = ram;
    emugl_ram_base = ram_base;
    memory_region_set_log(ram, true, DIRTY_MEMORY_VGA);
    info_report("emugl: ANGLE EGL %d.%d on Metal (%s)", major, minor, dir);
    return true;
}

/* ------------------------------------------------------------------ */
/* Guest memory for handlers                                          */

typedef struct EmuglCall {
    CPUARMState *env;
    uintptr_t ra;
    uint32_t *fault;            /* set: output not writable yet (retry) */
    uint32_t slot;
    uint32_t w[16];             /* argument words: r1-r3, then stack */
    uint32_t ret;
} EmuglCall;

static void *gread(EmuglCall *c, uint32_t va, uint32_t len)
{
    void *buf = g_malloc(len ? len : 1);

    if (va && len) {
        arm_guest_read(c->env, va, buf, len, c->ra);
    }
    return buf;
}

/*
 * Outputs are checked before any GL call runs: if one is not writable yet,
 * the call returns with *fault set and the guest repeats it after touching
 * the page (see arm_guest_writable), so no GL call ever runs twice.
 */
static bool gcheck(EmuglCall *c, uint32_t va, uint32_t len)
{
    return !va || !len || arm_guest_writable(c->env, va, len, c->ra, c->fault);
}

#define OUT(va, len) do { if (!gcheck(call, (va), (len))) return true; } while (0)

static void gwrite(EmuglCall *c, uint32_t va, const void *buf, uint32_t len)
{
    if (va && len) {
        arm_guest_write(c->env, va, buf, len, c->ra);
    }
}

static char *gstr(EmuglCall *c, uint32_t va, uint32_t max)
{
    GString *s = g_string_new(NULL);
    char ch;

    while (va && s->len < max) {
        arm_guest_read(c->env, va++, &ch, 1, c->ra);
        if (!ch) {
            break;
        }
        g_string_append_c(s, ch);
    }
    return g_string_free(s, false);
}

/* Fast NUL-terminated guest string copy into a caller-provided stack buffer. */
static void gstr_buf(EmuglCall *c, uint32_t va, char *out, uint32_t max)
{
    int mmu_idx;
    uint32_t done = 0;

    if (!va || !max) {
        out[0] = 0;
        return;
    }
    mmu_idx = arm_cpu_mmu_index(env_cpu(c->env), false);
    while (done < max) {
        uint32_t chunk = MIN(max - done, 4096u - (va & 0xfffu));
        const char *host = probe_access(c->env, va, 1, MMU_DATA_LOAD,
                                        mmu_idx, c->ra);
        if (likely(host)) {
            const char *nul = memchr(host, 0, chunk);
            if (nul) {
                uint32_t n = (uint32_t)(nul - host);
                memcpy(out + done, host, n);
                out[done + n] = 0;
                return;
            }
            memcpy(out + done, host, chunk);
            done += chunk;
            va += chunk;
        } else {
            char ch = 0;
            arm_guest_read(c->env, va++, &ch, 1, c->ra);
            if (!ch) {
                break;
            }
            out[done++] = ch;
        }
    }
    out[done] = 0;
}

/* ------------------------------------------------------------------ */
/* Surfaces                                                            */

static inline EmuglSurf *surf_find(EmuglShare *sh, GLuint tex)
{
    EmuglSurf *s;

    if (likely(tex < EMUGL_TEX_FAST)) {
        return sh->surf_by_tex[tex];
    }
    for (s = surfs; s; s = s->next) {
        if (s->share == sh && s->tex == tex) {
            return s;
        }
    }
    return NULL;
}

/* textures deleted: they no longer stand for surfaces */
static void surf_forget(EmuglShare *sh, const GLuint *tex, uint32_t n)
{
    EmuglSurf **p, *s;
    bool any_surf = false;

    for (uint32_t i = 0; i < n; i++) {
        GLuint t = tex[i];

        if (t && (t >= EMUGL_TEX_FAST || sh->surf_by_tex[t])) {
            any_surf = true;
            break;
        }
    }
    if (!any_surf) {
        return;
    }
    qemu_mutex_lock(&emugl_lock);
    for (p = &surfs; (s = *p);) {
        bool gone = false;

        for (uint32_t i = 0; i < n && s->share == sh; i++) {
            gone |= s->tex == tex[i];
        }
        if (gone) {
            *p = s->next;
            if (s->tex < EMUGL_TEX_FAST && sh->surf_by_tex[s->tex] == s) {
                sh->surf_by_tex[s->tex] = NULL;
            }
            if (disp_last_surf == s) {
                disp_last_surf = NULL;
            }
            for (int k = 1; k < EMUGL_MAX_CTX; k++) {
                if (ctxs[k] && ctxs[k]->share == sh && ctxs[k]->draw_surf == s) {
                    ctxs[k]->draw_surf = NULL;
                }
            }
            if (s->pbo) {               /* a context of @sh is current */
                p_glDeleteBuffers(1, &s->pbo);
            }
            if (s->fence) {
                p_glDeleteSync(s->fence);
            }
            g_free(s->pages);
            g_free(s);
        } else {
            p = &s->next;
        }
    }
    qemu_mutex_unlock(&emugl_lock);
}

static uint32_t surf_bpp(uint32_t fourcc)
{
    switch (fourcc) {
    case 0x42475241:            /* 'BGRA' */
    case 0x52474241:            /* 'RGBA' */
        return 4;
    case 0x4c353635:            /* 'L565' */
    case 0x4c353535:            /* 'L555' */
    case 0x34343434:            /* '4444' */
    case 0x4c413038:            /* 'LA08': a video frame's CbCr plane */
    case 0x52473038:            /* 'RG08': the same, as RG */
        return 2;
    case 0x4c303038:            /* 'L008' */
    case 0x41303038:            /* 'A008' */
        return 1;
    }
    return 4;
}

/* host address of byte off of a surface (its pages are in guest RAM) */
static uint8_t *surf_ptr(EmuglSurf *s, uint32_t pg, uint32_t po)
{
    return (uint8_t *)memory_region_get_ram_ptr(emugl_ram) +
           (s->pages[pg] - memory_region_get_ram_addr(emugl_ram)) + po;
}

/*
 * Copy between the surface and tightly packed pixels, directly in guest RAM:
 * writing this way leaves the dirty log alone (clearing it again costs a
 * walk of the TLB per page), and the only readers are the guest and the
 * display, neither of which caches it.
 */
static void surf_copy(EmuglSurf *s, uint8_t *px, bool to_guest)
{
    uint32_t row = s->w * surf_bpp(s->fourcc), y;

    for (y = 0; y < s->h; y++) {
        uint32_t off = s->first_off + y * s->stride, done = 0;

        while (done < row) {
            uint32_t pg = (off + done) / 4096, po = (off + done) % 4096;
            uint32_t n = MIN(row - done, 4096 - po);

            if (pg < s->npages) {
                if (to_guest) {
                    memcpy(surf_ptr(s, pg, po), px + y * row + done, n);
                } else {
                    memcpy(px + y * row + done, surf_ptr(s, pg, po), n);
                }
            }
            done += n;
        }
    }
}

static uint8_t *surf_read(EmuglSurf *s)
{
    uint8_t *out = g_malloc(s->w * surf_bpp(s->fourcc) * s->h);

    surf_copy(s, out, false);
    return out;
}

static void surf_write(EmuglSurf *s, uint8_t *px)
{
    surf_copy(s, px, true);
}

static void surf_formats(uint32_t fourcc, GLenum *ifmt, GLenum *fmt,
                         GLenum *type)
{
    switch (fourcc) {
    case 0x4c353635:            /* 'L565' */
        *ifmt = *fmt = 0x1907;  /* GL_RGB */
        *type = 0x8363;         /* UNSIGNED_SHORT_5_6_5 */
        return;
    case 0x52474241:            /* 'RGBA' */
        *ifmt = *fmt = 0x1908;
        *type = 0x1401;
        return;
    case 0x4c303038:            /* 'L008' */
        *ifmt = *fmt = 0x1909;  /* GL_LUMINANCE */
        *type = 0x1401;
        return;
    case 0x41303038:            /* 'A008' */
        *ifmt = *fmt = 0x1906;  /* GL_ALPHA */
        *type = 0x1401;
        return;
    case 0x4c413038:            /* 'LA08' */
        *ifmt = *fmt = 0x190A;  /* GL_LUMINANCE_ALPHA */
        *type = 0x1401;
        return;
    case 0x52473038:            /* 'RG08' */
        *ifmt = *fmt = 0x8227;  /* GL_RG_EXT */
        *type = 0x1401;
        return;
    default:                    /* 'BGRA' */
        *ifmt = *fmt = 0x80E1;  /* GL_BGRA_EXT */
        *type = 0x1401;
    }
}

/*
 * 16-bit pixels ANGLE takes no type for, as 32-bit BGRA: x1555 / 1555 with
 * blue lowest ('L555' IOSurfaces, GL's UNSIGNED_SHORT_1_5_5_5_REV with
 * BGRA) and 4444 with blue lowest (UNSIGNED_SHORT_4_4_4_4_REV). Photos keeps
 * its thumbnails as 'L555': read as BGRA, two pixels made one, and the
 * Camera Roll grid showed each row squeezed in twice, in magenta and green.
 */
static uint8_t *expand16(const uint8_t *src, size_t n, bool r4444, bool alpha)
{
    uint8_t *out = g_malloc(n * 4);

    for (size_t i = 0; i < n; i++) {
        uint32_t v = src[2 * i] | src[2 * i + 1] << 8;
        uint8_t *o = out + 4 * i;

        if (r4444) {
            o[0] = (v & 15) * 17;
            o[1] = (v >> 4 & 15) * 17;
            o[2] = (v >> 8 & 15) * 17;
            o[3] = (v >> 12 & 15) * 17;
        } else {
            o[0] = (v & 31) << 3 | (v & 31) >> 2;
            o[1] = (v >> 5 & 31) << 3 | (v >> 5 & 31) >> 2;
            o[2] = (v >> 10 & 31) << 3 | (v >> 10 & 31) >> 2;
            o[3] = !alpha || (v & 0x8000) ? 255 : 0;
        }
    }
    return out;
}

static void surf_upload(EmuglSurf *s, GLenum target)
{
    g_autofree uint8_t *px = surf_read(s);
    GLenum ifmt, fmt, type;
    GLint prev;

    surf_formats(s->fourcc, &ifmt, &fmt, &type);
    if (s->fourcc == 0x4c353535) {          /* 'L555': as BGRA */
        uint8_t *wide = expand16(px, (size_t)s->w * s->h, false, false);

        g_free(px);
        px = wide;
    }
    p_glGetIntegerv(0x8069, &prev);         /* TEXTURE_BINDING_2D */
    p_glBindTexture(target, s->tex);
    p_glPixelStorei(0x0CF5, 1);             /* UNPACK_ALIGNMENT */
    p_glTexImage2D(target, 0, ifmt, s->w, s->h, 0, fmt, type, px);
    p_glPixelStorei(0x0CF5, 4);
    p_glBindTexture(target, prev);
}

static CPUARMState *emugl_env;   /* of the hypercall being handled */

/* the calling process's address space, as its translation table base */
static uint64_t emugl_space(CPUARMState *env)
{
    return env->cp15.ttbr0_ns * 31 + env->cp15.ttbr0_s;
}

/*
 * Has the surface's memory moved? The pages were found when the texture
 * was bound, but the guest can take them away later: under memory pressure
 * the kernel empties purgeable memory (Core Animation's image caches) and
 * reuses the pages, and the process maps fresh ones when it redraws. Uploading
 * from the old pages then shows another process's data. Looks the pages up
 * again (without faulting) when the binding process is the one running.
 * Returns false if they can't be checked now or some aren't mapped.
 */
/*
 * Fast direct ARMv7 short-descriptor stage-1 page-table walk in host DRAM.
 * Translates contiguous virtual pages [va0, va0 + npages * 4096) for
 * MMU_DATA_LOAD without calling probe_access_full() or polluting the TCG TLB.
 * On any unmapped, faulting, section/supersection, non-DRAM, or non-v7 page,
 * stops at *done_out so the caller falls back to probe_access_full().
 */
static bool emugl_walk_pages_v7(CPUARMState *env, uint32_t va0,
                                uint32_t npages, ram_addr_t *pages,
                                uint32_t *done_out, bool check_only,
                                uint32_t dbg_tex)
{
    const uint8_t *ram_ptr;
    ram_addr_t ram_addr;
    uint64_t ram_size, sctlr, tcr;
    uint32_t dacr, ttbr0, ttbr1, t1_mask, t0_base, t1_base, i = 0;
    int el, reg_el, maskshift;
    bool is_sec, is_user, afe;

    if (!arm_feature(env, ARM_FEATURE_V7) || is_a64(env) ||
        arm_feature(env, ARM_FEATURE_M) || arm_feature(env, ARM_FEATURE_EL2)) {
        *done_out = 0;
        return false;
    }
    el = arm_current_el(env);
    is_sec = (el == 3) || (arm_feature(env, ARM_FEATURE_EL3) &&
                           !(env->cp15.scr_el3 & SCR_NS));
    reg_el = is_sec ? 3 : 1;
    sctlr = env->cp15.sctlr_el[reg_el];
    tcr = env->cp15.tcr_el[reg_el];
    if (!(sctlr & SCTLR_M) || (sctlr & SCTLR_EE) || (tcr & TTBCR_EAE)) {
        *done_out = 0;
        return false;
    }

    dacr = (uint32_t)(is_sec ? env->cp15.dacr_s : env->cp15.dacr_ns);
    ttbr0 = (uint32_t)env->cp15.ttbr0_el[reg_el];
    ttbr1 = (uint32_t)env->cp15.ttbr1_el[reg_el];
    maskshift = (int)(tcr & 7u);
    t1_mask = ~(((uint32_t)0xffffffffu) >> maskshift);
    t0_base = ttbr0 & ~((uint32_t)0x3fffu >> maskshift);
    t1_base = ttbr1 & 0xffffc000u;
    afe = (sctlr & SCTLR_AFE) != 0;
    is_user = (el == 0);

    ram_ptr = memory_region_get_ram_ptr(emugl_ram);
    ram_addr = memory_region_get_ram_addr(emugl_ram);
    ram_size = memory_region_size(emugl_ram);

    while (i < npages) {
        uint32_t va = va0 + i * 4096u;
        uint32_t l1_pa, l1, dom, dom_prot, l2_base, l2_idx, run;
        const uint32_t *l2_tbl;

        if (va & t1_mask) {
            if (tcr & TTBCR_PD1) {
                break;
            }
            l1_pa = t1_base | ((va >> 18) & 0x3ffcu);
        } else {
            if (tcr & TTBCR_PD0) {
                break;
            }
            l1_pa = t0_base | ((va >> 18) & 0x3ffcu);
        }
        if (l1_pa < emugl_ram_base || l1_pa - emugl_ram_base + 4 > ram_size) {
            break;
        }
        l1 = ldl_le_p(ram_ptr + (l1_pa - emugl_ram_base));
        if ((l1 & 3u) != 1u) {
            break;                      /* fault or section: fall back */
        }
        dom = (l1 >> 5) & 0xfu;
        dom_prot = (dacr >> (dom * 2)) & 3u;
        if (dom_prot == 0 || dom_prot == 2) {
            break;
        }
        l2_base = l1 & 0xfffffc00u;
        if (l2_base < emugl_ram_base ||
            l2_base - emugl_ram_base + 1024 > ram_size) {
            break;
        }
        l2_tbl = (const uint32_t *)(ram_ptr + (l2_base - emugl_ram_base));
        l2_idx = (va >> 12) & 0xffu;
        run = MIN(npages - i, 256u - l2_idx);
        for (uint32_t k = 0; k < run; k++) {
            uint32_t l2 = le32_to_cpu(l2_tbl[l2_idx + k]);
            uint32_t pa;
            ram_addr_t page;

            if (!(l2 & 2u)) {
                goto fallback;          /* unmapped or 64 KB large page */
            }
            if (dom_prot == 1u) {
                if (afe && !(l2 & (1u << 4))) {
                    goto fallback;
                }
                if (is_user) {
                    if (!(l2 & (1u << 5))) {
                        goto fallback;
                    }
                } else {
                    if (!(l2 & (3u << 4))) {
                        goto fallback;
                    }
                }
            }
            pa = l2 & 0xfffff000u;
            if (pa < emugl_ram_base || pa - emugl_ram_base >= ram_size) {
                goto fallback;
            }
            page = ram_addr + (pa - emugl_ram_base);
            if (check_only) {
                if (page != pages[i]) {
                    if (emugl_debug) {
                        fprintf(stderr, "emugl: texture %u: page %u moved\n",
                                dbg_tex, i);
                    }
                    pages[i] = page;
                }
            } else {
                pages[i] = page;
            }
            i++;
        }
    }

fallback:
    *done_out = i;
    return i == npages;
}

static bool surf_remap(EmuglSurf *s)
{
    CPUARMState *env = emugl_env;
    int mmu_idx;
    uint32_t i = 0;
    ram_addr_t ram;
    uint64_t size;

    if (!env || !s->va || emugl_space(env) != s->space) {
        return true;            /* not ours to check: trust the pages */
    }
    if (emugl_walk_pages_v7(env, s->va & ~0xfffu, s->npages, s->pages, &i,
                            true, s->tex)) {
        return true;
    }
    mmu_idx = cpu_mmu_index(env_cpu(env), false);
    ram = memory_region_get_ram_addr(emugl_ram);
    size = memory_region_size(emugl_ram);
    for (; i < s->npages; i++) {
        uint32_t va = (s->va & ~0xfffu) + i * 4096;
        CPUTLBEntryFull *full;
        ram_addr_t page;
        hwaddr pa;
        void *host;

        if (probe_access_full(env, va, 1, MMU_DATA_LOAD, mmu_idx, true,
                              &host, &full, 0) & TLB_INVALID_MASK) {
            return false;       /* purged and not redrawn yet */
        }
        pa = full->phys_addr & ~(hwaddr)0xfff;
        if (!host || pa < emugl_ram_base || pa - emugl_ram_base >= size) {
            return false;
        }
        page = ram + (pa - emugl_ram_base);
        if (page != s->pages[i]) {
            if (emugl_debug) {
                fprintf(stderr, "emugl: texture %u: page %u moved\n",
                        s->tex, i);
            }
            s->pages[i] = page;
        }
    }
    return true;
}

/*
 * Zero-copy app frames. An app draws into its EAGL view's renderbuffer; on
 * the phone, presenting hands the IOSurface behind it to the render server
 * (backboardd), which composites it as a texture. Copying the frame into
 * guest memory at each present and uploading it again in backboardd costs
 * a GPU readback, two CPU copies and a frame of latency. Instead:
 *
 * - the view's renderbuffer gets its storage from an image (an EGLImage,
 *   which GL share groups can share) that the blitter can read;
 * - each IOSurface an app presents into gets an image too, and present
 *   blits the renderbuffer into it (flipped: the IOSurface's first row is
 *   the top);
 * - backboardd's texture for that IOSurface is bound to the same image
 *   rather than uploaded from memory (surf_link, at bind or first use).
 *
 * Guest memory no longer holds app frames; nothing there reads them.
 * IOSurfaces are matched by the RAM address of their first byte. The
 * blits run in a context of their own (ES 3, for flipped blits; app
 * contexts may be ES 1). EMUGL_ZEROCOPY=0 goes back to copying.
 */
typedef struct EmuglImage {
    ram_addr_t key;             /* the IOSurface's first byte */
    uint32_t w, h;
    void *img, *mtl;            /* EGLImage of Metal texture mtl */
    GLuint tex, fbo;            /* it, in the blitter */
    EmuglCtx *c_owner;          /* app context owning c_tex/c_fbo */
    GLuint c_tex, c_fbo;        /* it, in c_owner (for in-ctx blit) */
    uint32_t ctx;               /* the app context presenting into it */
    struct EmuglImage *next;
} EmuglImage;

static EmuglImage *images;
static EmuglCtx blitter;        /* only .egl is used */
static int zerocopy = -1;

/*
 * The images' storage: Metal textures, on ANGLE's device (the system's),
 * made through the Objective-C runtime. ANGLE makes images of these
 * (EGL_ANGLE_metal_texture_client_buffer) but not of GL textures or
 * renderbuffers.
 */
extern void *objc_getClass(const char *name);
extern void *sel_registerName(const char *name);
extern void objc_msgSend(void);
extern void *objc_autoreleasePoolPush(void);
extern void objc_autoreleasePoolPop(void *pool);
static void *mtl_device;

static void *mtl_texture_new(uint32_t w, uint32_t h)
{
    void *pool, *desc, *tex;

    if (!mtl_device) {
        void *lib = dlopen("/System/Library/Frameworks/Metal.framework/Metal",
                           RTLD_NOW);
        void *(*create)(void) = lib ? dlsym(lib, "MTLCreateSystemDefaultDevice")
                                    : NULL;

        mtl_device = create ? create() : NULL;
        if (!mtl_device) {
            return NULL;
        }
    }
    pool = objc_autoreleasePoolPush();
    desc = ((void *(*)(void *, void *, unsigned long, unsigned long,
                       unsigned long, bool))objc_msgSend)(
        objc_getClass("MTLTextureDescriptor"),
        sel_registerName("texture2DDescriptorWithPixelFormat:width:height:"
                         "mipmapped:"),
        70 /* RGBA8Unorm */, w, h, false);
    ((void (*)(void *, void *, unsigned long))objc_msgSend)(
        desc, sel_registerName("setUsage:"), 1 | 4);   /* read, target */
    ((void (*)(void *, void *, unsigned long))objc_msgSend)(
        desc, sel_registerName("setStorageMode:"), 2); /* private */
    tex = ((void *(*)(void *, void *, void *))objc_msgSend)(
        mtl_device, sel_registerName("newTextureWithDescriptor:"), desc);
    objc_autoreleasePoolPop(pool);
    return tex;
}

static void mtl_release(void *obj)
{
    if (obj) {
        ((void (*)(void *, void *))objc_msgSend)(obj,
                                                 sel_registerName("release"));
    }
}

static bool zerocopy_ready(void)
{
    if (zerocopy < 0) {
        static const EGLint attr[] = { 0x3098, 3, 0x3038 };

        zerocopy = !(getenv("EMUGL_ZEROCOPY") &&
                     !strcmp(getenv("EMUGL_ZEROCOPY"), "0")) &&
                   p_eglCreateImageKHR && p_glEGLImageTargetTexture2DOES &&
                   p_glEGLImageTargetRenderbufferStorageOES &&
                   p_glBlitFramebuffer;
        if (zerocopy) {
            blitter.egl = p_eglCreateContext(egl_dpy, egl_cfg, NULL, attr);
            zerocopy = blitter.egl != NULL;
        }
        info_report("emugl: zero-copy app frames %s", zerocopy ? "on" : "off");
    }
    return zerocopy > 0;
}

/*
 * A w x h image, and a texture and framebuffer of it in the blitter (left
 * current). NULL if ANGLE won't: zero-copy goes off.
 */
static void *image_new(uint32_t w, uint32_t h, void **mtl, GLuint *tex,
                       GLuint *fbo)
{
    static const EGLint attr[] = { 0x3038 };
    void *img;

    *mtl = mtl_texture_new(w, h);
    img = *mtl ? p_eglCreateImageKHR(egl_dpy, NULL, 0x34A7 /* METAL_TEXTURE */,
                                     *mtl, attr) : NULL;
    if (!img) {
        EGLint (*get_error)(void) = load_sym(lib_egl, "eglGetError");

        error_report_once("emugl: cannot make an image of a Metal texture "
                          "(%p, EGL error %#x): zero-copy off", *mtl,
                          get_error ? get_error() : 0);
        mtl_release(*mtl);
        *mtl = NULL;
        zerocopy = 0;
        return NULL;
    }
    make_current(&blitter);
    p_glGenTextures(1, tex);
    p_glBindTexture(0x0DE1, *tex);
    p_glEGLImageTargetTexture2DOES(0x0DE1, img);
    p_glTexParameteri(0x0DE1, 0x2801, 0x2601);    /* MIN_FILTER: LINEAR */
    p_glBindTexture(0x0DE1, 0);
    p_glGenFramebuffers(1, fbo);
    p_glBindFramebuffer(0x8D40, *fbo);
    p_glFramebufferTexture2D(0x8D40, 0x8CE0, 0x0DE1, *tex, 0);
    p_glBindFramebuffer(0x8D40, 0);
    return img;
}

static void image_release(void *img, void *mtl, GLuint tex, GLuint fbo)
{
    make_current(&blitter);
    p_glDeleteFramebuffers(1, &fbo);
    p_glDeleteTextures(1, &tex);
    p_eglDestroyImageKHR(egl_dpy, img);     /* textures bound keep it */
    mtl_release(mtl);
}

static EmuglImage *image_find(ram_addr_t key, uint32_t w, uint32_t h)
{
    EmuglImage *im;

    for (im = images; im; im = im->next) {
        if (im->key == key && im->w == w && im->h == h) {
            return im;
        }
    }
    return NULL;
}

static inline void ctx_restore_fbos(EmuglCtx *c)
{
    if (c->draw_fbo == c->guest_read_fbo) {
        p_glBindFramebuffer(0x8D40, c->draw_fbo);
    } else {
        p_glBindFramebuffer(0x8CA9, c->draw_fbo);
        p_glBindFramebuffer(0x8CA8, c->guest_read_fbo);
    }
}

static bool ctx_alive(EmuglCtx *c)
{
    return c && c->id < EMUGL_MAX_CTX && ctxs[c->id] == c;
}

static void image_drop_ctx_objects(EmuglImage *im)
{
    if (im->c_owner && (im->c_fbo || im->c_tex)) {
        if (ctx_alive(im->c_owner)) {
            make_current(im->c_owner);
            if (im->c_fbo) {
                p_glDeleteFramebuffers(1, &im->c_fbo);
            }
            if (im->c_tex) {
                p_glDeleteTextures(1, &im->c_tex);
            }
        }
        im->c_owner = NULL;
        im->c_fbo = im->c_tex = 0;
    }
}

static bool image_bind_ctx(EmuglImage *im, EmuglCtx *c)
{
    if (im->c_owner == c && im->c_fbo) {
        return true;
    }
    if (im->c_owner && im->c_owner != c) {
        image_drop_ctx_objects(im);
        make_current(c);
    }
    p_glGenTextures(1, &im->c_tex);
    p_glBindTexture(0x0DE1, im->c_tex);
    p_glEGLImageTargetTexture2DOES(0x0DE1, im->img);
    p_glTexParameteri(0x0DE1, 0x2801, 0x2601);    /* MIN_FILTER: LINEAR */
    p_glBindTexture(0x0DE1, c->tex2d[c->active_unit]);
    p_glGenFramebuffers(1, &im->c_fbo);
    p_glBindFramebuffer(0x8D40, im->c_fbo);
    p_glFramebufferTexture2D(0x8D40, 0x8CE0, 0x0DE1, im->c_tex, 0);
    ctx_restore_fbos(c);
    im->c_owner = c;
    return true;
}

static void image_free(EmuglImage *im)
{
    image_drop_ctx_objects(im);
    image_release(im->img, im->mtl, im->tex, im->fbo);
    g_free(im);
}

/* the images an app context presented into (it is going away) */
static void image_drop_ctx(uint32_t ctx)
{
    EmuglImage **p = &images;

    while (*p) {
        EmuglImage *im = *p;

        if (im->ctx == ctx) {
            *p = im->next;
            image_free(im);
        } else {
            p = &im->next;
        }
    }
}

/* the image for an IOSurface an app presents into, made if need be */
static EmuglImage *image_get(ram_addr_t key, uint32_t w, uint32_t h,
                             uint32_t ctx)
{
    EmuglImage *im = image_find(key, w, h), **p;

    if (im) {
        im->ctx = ctx;
        return im;
    }
    for (p = &images; *p; p = &(*p)->next) {   /* same memory, other size */
        if ((*p)->key == key) {
            im = *p;
            *p = im->next;
            image_free(im);
            break;
        }
    }
    im = g_new0(EmuglImage, 1);
    im->img = image_new(w, h, &im->mtl, &im->tex, &im->fbo);
    if (!im->img) {
        g_free(im);
        return NULL;
    }
    im->key = key;
    im->w = w;
    im->h = h;
    im->ctx = ctx;
    im->next = images;
    images = im;
    if (emugl_debug) {
        fprintf(stderr, "emugl: image for IOSurface at ram %#" PRIx64
                " %ux%u (context %u)\n", (uint64_t)key, w, h, ctx);
    }
    return im;
}

static void view_stash_drop(EmuglCtx *c)
{
    if (c->stash_c_fbo || c->stash_c_tex) {
        if (ctx_alive(c)) {
            make_current(c);
            if (c->stash_c_fbo) {
                p_glDeleteFramebuffers(1, &c->stash_c_fbo);
            }
            if (c->stash_c_tex) {
                p_glDeleteTextures(1, &c->stash_c_tex);
            }
        }
        c->stash_c_fbo = c->stash_c_tex = 0;
    }
    if (c->stash_img) {
        image_release(c->stash_img, c->stash_mtl, c->stash_tex, c->stash_fbo);
        c->stash_img = c->stash_mtl = NULL;
        c->stash_tex = c->stash_fbo = 0;
    } else if (c->stash_fbo) {
        make_current(&blitter);
        p_glDeleteFramebuffers(1, &c->stash_fbo);
        p_glDeleteTextures(1, &c->stash_tex);
        c->stash_fbo = c->stash_tex = 0;
    }
    c->stash_w = c->stash_h = 0;
    c->stashed = false;
    c->stash_unflushed = false;
}

/* forget the storage given to @c's view renderbuffer (view_storage) */
static void view_image_drop(EmuglCtx *c)
{
    if (!c->rb_img) {
        return;
    }
    view_stash_drop(c);
    image_release(c->rb_img, c->rb_mtl, c->blit_rb, c->blit_fbo);
    c->rb_img = c->rb_mtl = NULL;
    c->rb_img_of = c->blit_fbo = c->blit_rb = 0;
    c->view_read_fbo_rb = 0;
}

/*
 * Storage for @c's view renderbuffer @rb that the blitter can read: an
 * image. Leaves @c current. False: give it ordinary storage.
 */
static bool view_storage(EmuglCtx *c, GLuint rb, uint32_t w, uint32_t h)
{
    GLint prev;

    if (!zerocopy_ready()) {
        return false;
    }
    view_image_drop(c);
    c->rb_img = image_new(w, h, &c->rb_mtl, &c->blit_rb, &c->blit_fbo);
    make_current(c);
    if (!c->rb_img) {
        return false;
    }
    while (p_glGetError()) {
    }
    p_glGetIntegerv(0x8CA7, &prev);             /* RENDERBUFFER_BINDING */
    p_glBindRenderbuffer(0x8D41, rb);
    p_glEGLImageTargetRenderbufferStorageOES(0x8D41, c->rb_img);
    p_glBindRenderbuffer(0x8D41, prev);
    if (p_glGetError() != 0) {
        error_report_once("emugl: cannot give a renderbuffer an image's "
                          "storage: zero-copy off");
        view_image_drop(c);
        make_current(c);
        zerocopy = 0;
        return false;
    }
    c->rb_img_of = rb;
    c->rb_img_w = w;
    c->rb_img_h = h;
    return true;
}

static bool view_shared(EmuglCtx *c, EmuglSurf *v)
{
    return zerocopy > 0 && c->rb_img && c->rb_img_of == v->rb &&
           c->rb_img_w == v->w && c->rb_img_h == v->h;
}

static bool check_in_ctx_blit(EmuglCtx *c)
{
    if (unlikely(c->in_ctx_blit < 0)) {
        const char *exts = (c->api != 4 && p_glBlitFramebufferNV && p_glGetString)
                           ? p_glGetString(0x1F03) : NULL;

        c->in_ctx_blit = (exts && strstr(exts, "GL_NV_framebuffer_blit")) ? 1 : 0;
        if (emugl_debug) {
            fprintf(stderr, "emugl: context %u in-context blit: %s\n",
                    c->id, c->in_ctx_blit ? "on" : "off");
        }
    }
    return c->in_ctx_blit > 0;
}

static void ctx_ensure_view_read_fbo(EmuglCtx *c, GLuint rb)
{
    if (unlikely(!c->view_read_fbo)) {
        p_glGenFramebuffers(1, &c->view_read_fbo);
    }
    if (unlikely(c->view_read_fbo_rb != rb)) {
        p_glBindFramebuffer(0x8D40, c->view_read_fbo);
        p_glFramebufferRenderbuffer(0x8D40, 0x8CE0, 0x8D41, rb);
        ctx_restore_fbos(c);
        c->view_read_fbo_rb = rb;
    }
}

/*
 * Present @c's view without copying: false to fall back to copying. From
 * the stash (view_stash): the frame kept for this buffer.
 *
 * When @c supports GL_NV_framebuffer_blit (ES 2.0 on ANGLE Metal), the
 * flipped blit runs directly inside @c with zero eglMakeCurrent switch
 * (avoiding ANGLE's onUnMakeCurrent -> MTLCommandBuffer waitUntilScheduled
 * stall). ES 1.1 falls back to the ES 3 blitter context.
 */
static bool view_present_shared(EmuglCtx *c, EmuglSurf *v, bool stash)
{
    EmuglImage *im;

    if (!view_shared(c, v) ||
        (stash && (!c->stashed || c->stash_w != v->w || c->stash_h != v->h))) {
        return false;
    }
    im = image_get(v->pages[0] + v->first_off, v->w, v->h, c->id);
    if (!im) {
        return false;
    }
    make_current(c);
    if (check_in_ctx_blit(c) && (!stash || c->stash_c_fbo) &&
        image_bind_ctx(im, c)) {
        GLuint read_fbo;

        if (!stash) {
            ctx_ensure_view_read_fbo(c, v->rb);
            read_fbo = c->view_read_fbo;
        } else {
            read_fbo = c->stash_c_fbo;
        }
        if (c->scissor_enabled) {
            p_glDisable(0x0C11);
        }
        p_glBindFramebuffer(0x8CA8, read_fbo);      /* READ */
        p_glBindFramebuffer(0x8CA9, im->c_fbo);     /* DRAW */
        p_glBlitFramebufferNV(0, 0, v->w, v->h, 0, v->h, v->w, 0,
                              0x4000, 0x2600);      /* COLOR, NEAREST */
        ctx_restore_fbos(c);
        if (c->scissor_enabled) {
            p_glEnable(0x0C11);
        }
        p_glFlush();                    /* before backboardd samples it */
        c->stash_unflushed = false;
        if (stash) {
            c->stashed = false;
        }
        return true;
    }
    if (!stash || c->stash_unflushed) {
        p_glFlush();                    /* the frame/stash, before the blit */
        c->stash_unflushed = false;
    }
    make_current(&blitter);
    p_glBindFramebuffer(0x8CA8, stash ? c->stash_fbo : c->blit_fbo);  /* READ */
    p_glBindFramebuffer(0x8CA9, im->fbo);          /* DRAW */
    p_glBlitFramebuffer(0, 0, v->w, v->h, 0, v->h, v->w, 0,
                        0x4000, 0x2600);           /* COLOR, NEAREST */
    p_glFlush();                        /* before backboardd samples it */
    if (stash) {
        c->stashed = false;
    }
    return true;
}

/*
 * The app presented, but Core Animation has no buffer free for the frame
 * yet (it hands one back when the render server composites the previous
 * frame). Keep a copy of the frame directly inside @c (avoiding an
 * eglMakeCurrent switch and Metal waitUntilScheduled stall) so the app
 * keeps drawing uninterrupted; helpers/emugl.c presents the copy when a
 * buffer arrives (EMUGL_OP_PRESENT with a1 set). FINDINGS-32.
 */
static bool view_stash(EmuglCtx *c)
{
    EmuglSurf *v = c->view;

    if (!v || !view_shared(c, v)) {
        return false;
    }
    make_current(c);
    if (unlikely(!c->stash_img || c->stash_w != v->w || c->stash_h != v->h)) {
        view_stash_drop(c);
        c->stash_img = image_new(v->w, v->h, &c->stash_mtl,
                                 &c->stash_tex, &c->stash_fbo);
        make_current(c);
        if (!c->stash_img) {
            return false;
        }
        p_glGenTextures(1, &c->stash_c_tex);
        p_glBindTexture(0x0DE1, c->stash_c_tex);
        p_glEGLImageTargetTexture2DOES(0x0DE1, c->stash_img);
        p_glTexParameteri(0x0DE1, 0x2801, 0x2600);    /* MIN_FILTER: NEAREST */
        p_glBindTexture(0x0DE1, c->tex2d[c->active_unit]);
        if (check_in_ctx_blit(c)) {
            p_glGenFramebuffers(1, &c->stash_c_fbo);
            p_glBindFramebuffer(0x8D40, c->stash_c_fbo);
            p_glFramebufferTexture2D(0x8D40, 0x8CE0, 0x0DE1, c->stash_c_tex, 0);
            ctx_restore_fbos(c);
        }
        c->stash_w = v->w;
        c->stash_h = v->h;
    }
    ctx_ensure_view_read_fbo(c, v->rb);
    if (c->stash_c_fbo) {
        if (c->scissor_enabled) {
            p_glDisable(0x0C11);
        }
        p_glBindFramebuffer(0x8CA8, c->view_read_fbo);  /* READ */
        p_glBindFramebuffer(0x8CA9, c->stash_c_fbo);    /* DRAW */
        p_glBlitFramebufferNV(0, 0, v->w, v->h, 0, 0, v->w, v->h,
                              0x4000, 0x2600);          /* COLOR, NEAREST */
        ctx_restore_fbos(c);
        if (c->scissor_enabled) {
            p_glEnable(0x0C11);
        }
    } else {
        /* ES 1.1: copy upright in-context with glCopyTexSubImage2D (no ctx switch) */
        p_glBindFramebuffer(0x8D40, c->view_read_fbo);
        p_glBindTexture(0x0DE1, c->stash_c_tex);
        p_glCopyTexSubImage2D(0x0DE1, 0, 0, 0, 0, 0, v->w, v->h);
        p_glBindTexture(0x0DE1, c->tex2d[c->active_unit]);
        ctx_restore_fbos(c);
    }
    c->stashed = true;
    c->stash_unflushed = true;
    return true;
}

/* bind the texture @s to the image of its IOSurface, if an app has one */
static bool surf_link(EmuglSurf *s)
{
    EmuglImage *im;
    GLint prev;

    if (s->image || !s->npages || zerocopy <= 0) {
        return s->image != NULL;
    }
    im = image_find(s->pages[0] + s->first_off, s->w, s->h);
    if (!im) {
        return false;
    }
    p_glGetIntegerv(0x8069, &prev);     /* TEXTURE_BINDING_2D */
    p_glBindTexture(0x0DE1, s->tex);
    p_glEGLImageTargetTexture2DOES(0x0DE1, im->img);
    p_glBindTexture(0x0DE1, prev);
    s->image = im->img;
    if (emugl_debug) {
        fprintf(stderr, "emugl: texture %u shares an app's frames\n", s->tex);
    }
    return true;
}

/* upload if the guest wrote the surface since we last looked */
static void surf_refresh(EmuglSurf *s)
{
    if (surf_dirty(s) || surf_link(s)) {
        return;                 /* the GPU's copy is the newer one */
    }
    if (physical_memory_test_and_clear_dirty_pages(s->pages, s->npages,
                                                   DIRTY_MEMORY_VGA) &&
        surf_remap(s)) {
        /* pages it moved to are current as of now */
        physical_memory_test_and_clear_dirty_pages(s->pages, s->npages,
                                                   DIRTY_MEMORY_VGA);
        surf_upload(s, 0x0DE1);
    }
}

/* GPU pixels to guest memory, with a context of the surface's share group
 * current and @fbo one of that context's framebuffers (created if 0) */
static void surf_writeback(EmuglSurf *s, GLuint *fbo, uint32_t drawn)
{
    uint32_t bpp = surf_bpp(s->fourcc);
    g_autofree uint8_t *px = NULL;
    GLint prev_fbo;

    if (drawn == s->synced) {
        return;
    }
    px = g_malloc(s->w * s->h * 4);
    if (!*fbo) {
        p_glGenFramebuffers(1, fbo);
    }
    p_glGetIntegerv(0x8CA6, &prev_fbo);     /* FRAMEBUFFER_BINDING */
    p_glBindFramebuffer(0x8D40, *fbo);
    if (s->rb) {
        p_glFramebufferRenderbuffer(0x8D40, 0x8CE0, 0x8D41, s->rb);
    } else {
        p_glFramebufferTexture2D(0x8D40, 0x8CE0, 0x0DE1, s->tex, 0);
    }
    p_glPixelStorei(0x0D05, 1);             /* PACK_ALIGNMENT */
    if (bpp == 4) {
        p_glReadPixels(0, 0, s->w, s->h,
                       s->fourcc == 0x52474241 ? 0x1908 : 0x80E1, 0x1401, px);
    } else {
        p_glReadPixels(0, 0, s->w, s->h, 0x1907, 0x8363, px);
    }
    p_glPixelStorei(0x0D05, 4);
    p_glBindFramebuffer(0x8D40, prev_fbo);
    if (s->rb) {
        /*
         * An EAGL drawable: GL's first row is the bottom, the IOSurface's
         * the top (EAGL marks these renderbuffers inverted, 0x399).
         */
        uint32_t row = s->w * bpp, y;
        g_autofree uint8_t *t = g_malloc(row);

        for (y = 0; y < s->h / 2; y++) {
            uint8_t *a = px + y * row, *b = px + (s->h - 1 - y) * row;

            memcpy(t, a, row);
            memcpy(a, b, row);
            memcpy(b, t, row);
        }
    }
    surf_write(s, px);
    s->synced = drawn;
    s->guest_stale = false;
    if (emugl_debug) {
        fprintf(stderr, "emugl: write back texture %u (%ux%u), first pixel %08x\n",
                s->tex, s->w, s->h, *(uint32_t *)px);
    }
}

/* queue a copy of @s's pixels into its pixel buffer (emugl_lock held) */
static void queue_readback(EmuglSurf *s, EmuglCtx *c)
{
    uint32_t size = s->w * s->h * 4;
    GLint prev_fbo;

    if (s->queued == s->drawn || surf_bpp(s->fourcc) != 4) {
        return;
    }
    if (!c->read_fbo) {
        p_glGenFramebuffers(1, &c->read_fbo);
    }
    if (!s->pbo) {
        p_glGenBuffers(1, &s->pbo);
        p_glBindBuffer(0x88EB, s->pbo);             /* PIXEL_PACK_BUFFER */
        p_glBufferData(0x88EB, size, NULL, 0x88E1); /* STREAM_READ */
    }
    p_glGetIntegerv(0x8CA6, &prev_fbo);
    p_glBindFramebuffer(0x8D40, c->read_fbo);
    p_glFramebufferTexture2D(0x8D40, 0x8CE0, 0x0DE1, s->tex, 0);
    p_glBindBuffer(0x88EB, s->pbo);
    p_glPixelStorei(0x0D05, 1);
    p_glReadPixels(0, 0, s->w, s->h,
                   s->fourcc == 0x52474241 ? 0x1908 : 0x80E1, 0x1401, NULL);
    p_glPixelStorei(0x0D05, 4);
    p_glBindBuffer(0x88EB, 0);
    p_glBindFramebuffer(0x8D40, prev_fbo);
    if (s->fence) {
        p_glDeleteSync(s->fence);
    }
    s->fence = p_glFenceSync(0x9117, 0);            /* GPU_COMMANDS_COMPLETE */
    s->queued = s->drawn;
}

/*
 * Guest memory of the surfaces @c's share group drew, for other readers.
 * Surfaces on the display are left to it (emugl_display_sync): their pixels
 * are only needed when the display next scans out, and reading back there
 * keeps the GPU wait and the copy off the vCPU.
 */
static void flush_share(EmuglCtx *c)
{
    EmuglSurf *s;

    make_current(c);
    qemu_mutex_lock(&emugl_lock);
    for (s = surfs; s; s = s->next) {
        if (s->share != c->share) {
            continue;
        }
        if (s->scanout) {
            queue_readback(s, c);
        } else {
            surf_writeback(s, &c->read_fbo, s->drawn);
        }
    }
    qemu_mutex_unlock(&emugl_lock);
    p_glFlush();            /* submit the drawing and the queued copies */
    c->unflushed = false;
}

static EmuglSurf *fbo_color_surf_lookup(EmuglShare *sh, GLuint fbo);

static inline void mark_drawn(EmuglCtx *c)
{
    EmuglSurf *s = c->draw_surf;

    if (unlikely(s)) {
        qatomic_inc(&s->drawn);
        s->drawn_by = c->id;
        c->unflushed = true;
    }
}

/* ------------------------------------------------------------------ */
/* Framebuffer attachments, for the above                             */

typedef struct { EmuglShare *sh; GLuint fbo, tex; } FboAttach;
static GArray *fbo_attach;

static EmuglSurf *fbo_color_surf_lookup(EmuglShare *sh, GLuint fbo)
{
    guint i;

    if (!fbo_attach || !fbo) {
        return NULL;
    }
    for (i = 0; i < fbo_attach->len; i++) {
        FboAttach *a = &g_array_index(fbo_attach, FboAttach, i);

        if (a->sh == sh && a->fbo == fbo) {
            return a->tex ? surf_find(sh, a->tex) : NULL;
        }
    }
    return NULL;
}

static void fbo_set_color(EmuglCtx *c, GLuint fbo, GLuint tex)
{
    FboAttach n = { c->share, fbo, tex };
    EmuglSurf *s = tex ? surf_find(c->share, tex) : NULL;
    guint i;
    bool found = false;

    if (!fbo_attach) {
        fbo_attach = g_array_new(false, false, sizeof(FboAttach));
    }
    for (i = 0; i < fbo_attach->len; i++) {
        FboAttach *a = &g_array_index(fbo_attach, FboAttach, i);

        if (a->sh == c->share && a->fbo == fbo) {
            a->tex = tex;
            found = true;
            break;
        }
    }
    if (!found) {
        g_array_append_val(fbo_attach, n);
    }
    for (int k = 1; k < EMUGL_MAX_CTX; k++) {
        if (ctxs[k] && ctxs[k]->share == c->share && ctxs[k]->draw_fbo == fbo) {
            ctxs[k]->draw_surf = s;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Client-side vertex arrays                                          */

static uint32_t type_size(GLenum type)
{
    switch (type) {
    case 0x1400: case 0x1401: return 1;     /* BYTE, UNSIGNED_BYTE */
    case 0x1402: case 0x1403: return 2;     /* SHORT, UNSIGNED_SHORT */
    case 0x140B: return 2;                  /* HALF_FLOAT */
    default: return 4;                      /* FLOAT, FIXED, INT */
    }
}

/* copy client arrays [first, first + count) into the stream buffer */
/* point the host's array @i at @off in the bound buffer */
static void attrib_pointer(EmuglCtx *c, int i, EmuglAttrib *a, uintptr_t off)
{
    void *p = (void *)off;

    switch (i) {
    case EMUGL_A_VERTEX:
        ((void (*)(GLint, GLenum, GLsizei, const void *))fn_of[334])
            (a->size, a->type, a->stride, p);
        break;
    case EMUGL_A_NORMAL:
        ((void (*)(GLenum, GLsizei, const void *))fn_of[188])
            (a->type, a->stride, p);
        break;
    case EMUGL_A_COLOR:
        ((void (*)(GLint, GLenum, GLsizei, const void *))fn_of[51])
            (a->size, a->type, a->stride, p);
        break;
    case EMUGL_A_POINTSIZE:
        ((void (*)(GLenum, GLsizei, const void *))fn_of[885])
            (a->type, a->stride, p);
        break;
    default:
        if (i >= EMUGL_A_TEXCOORD) {
            void (*active)(GLenum) = fn_of[341];

            active(0x84C0 + i - EMUGL_A_TEXCOORD);
            ((void (*)(GLint, GLenum, GLsizei, const void *))fn_of[289])
                (a->size, a->type, a->stride, p);
            active(0x84C0 + c->client_unit);
        } else {
            p_glVertexAttribPointer(i, a->size, a->type, a->norm, a->stride, p);
        }
    }
}

/*
 * Client-side arrays (guest memory) for vertices [0, first + count): copied
 * into a stream buffer and the host's arrays pointed there.
 */
/*
 * How much of [va, va + len) the app can read, from va: stops at the first
 * page it can't (unmapped or no access), without raising the fault.
 */
static uint32_t readable(CPUARMState *env, uint32_t va, uint32_t len)
{
    int mmu_idx = cpu_mmu_index(env_cpu(env), false);
    uint32_t page = va & ~0xfffu, end = va + len;

    for (; page < end && page >= (va & ~0xfffu); page += 4096) {
        CPUTLBEntryFull *full;
        void *host;

        if (probe_access_full(env, page, 1, MMU_DATA_LOAD, mmu_idx, true,
                              &host, &full, 0) & TLB_INVALID_MASK) {
            return page > va ? page - va : 0;
        }
    }
    return len;
}

/*
 * Copy the enabled vertex arrays that live in app memory, vertices
 * [0, first + count), into a stream buffer and point the attributes there.
 * guess: the count is only a bound (the indices are unknown), so each array
 * is cut short at the end of what the app can read rather than faulting.
 */
static void stream_arrays_bounded(EmuglCall *call, EmuglCtx *c, uint32_t first,
                                  uint32_t count, bool guess)
{
    uint32_t mask = c->client_attr_mask, active = 0, total = 0;
    uint32_t off[EMUGL_ATTRIBS], len[EMUGL_ATTRIBS];
    uint8_t stack_buf[4096];
    uint8_t *buf;
    uint32_t m;

    count += first;
    if (!mask || !count) {
        return;
    }
    m = mask;
    while (m) {
        uint32_t i = ctz32(m);
        EmuglAttrib *a = &c->attr[i];
        uint32_t esz = a->size * type_size(a->type);
        uint32_t stride = a->stride ? a->stride : esz;
        uint32_t l = (count - 1) * stride + esz;

        m &= m - 1;
        if (guess) {
            l = readable(call->env, a->ptr, l);
            if (!l) {
                continue;
            }
        }
        len[i] = l;
        off[i] = total;
        total += (l + 15) & ~15u;
        active |= 1u << i;
    }
    if (!total) {
        return;
    }
    buf = total <= sizeof(stack_buf) ? stack_buf : ctx_vbuf_scratch(c, total);
    m = active;
    while (m) {
        uint32_t i = ctz32(m);

        m &= m - 1;
        arm_guest_read(call->env, c->attr[i].ptr, buf + off[i], len[i],
                       call->ra);
    }
    if (unlikely(!c->stream_vbo)) {
        p_glGenBuffers(1, &c->stream_vbo);
    }
    p_glBindBuffer(0x8892, c->stream_vbo);         /* ARRAY_BUFFER */
    p_glBufferData(0x8892, total, buf, 0x88E0);     /* STREAM_DRAW */
    m = active;
    while (m) {
        uint32_t i = ctz32(m);

        m &= m - 1;
        attrib_pointer(c, i, &c->attr[i], off[i]);
    }
    p_glBindBuffer(0x8892, c->array_buffer);
}

static inline void stream_arrays(EmuglCall *call, EmuglCtx *c, uint32_t first,
                                 uint32_t count)
{
    if (unlikely(c->client_attr_mask)) {
        stream_arrays_bounded(call, c, first, count, false);
    }
}

/* any enabled vertex array in app memory? */
static inline bool client_arrays(EmuglCtx *c)
{
    return c->client_attr_mask != 0;
}

/* keep what the app puts in its element buffers (EmuglShare.indices) */
static void indices_update(EmuglCtx *c, GLenum target, uint32_t offset,
                           uint32_t size, const void *data, bool whole)
{
    GByteArray *b;

    if (target != 0x8893 || !c->element_buffer) {
        return;
    }
    if (!c->share->indices) {
        c->share->indices = g_hash_table_new_full(NULL, NULL, NULL,
                                                  (GDestroyNotify)g_byte_array_unref);
    }
    if (whole) {
        if (size > (16u << 20)) {         /* not kept: draws fall back */
            g_hash_table_remove(c->share->indices, GUINT_TO_POINTER(c->element_buffer));
            return;
        }
        b = g_byte_array_sized_new(size);
        g_byte_array_set_size(b, size);
        if (data) {
            memcpy(b->data, data, size);
        } else {
            memset(b->data, 0, size);
        }
        g_hash_table_insert(c->share->indices, GUINT_TO_POINTER(c->element_buffer), b);
        return;
    }
    b = g_hash_table_lookup(c->share->indices, GUINT_TO_POINTER(c->element_buffer));
    if (b && offset <= b->len && size <= b->len - offset) {
        memcpy(b->data + offset, data, size);
    }
}

/* refresh any surface texture bound to a unit before drawing */
static inline void refresh_bound(EmuglCtx *c)
{
    uint32_t mask = c->surf_units_mask;

    while (unlikely(mask)) {
        uint32_t u = ctz32(mask);
        EmuglSurf *s;

        mask &= mask - 1;
        s = c->tex2d[u] ? surf_find(c->share, c->tex2d[u]) : NULL;
        if (s) {
            surf_refresh(s);
        } else {
            c->surf_units_mask &= ~(1u << u);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Precomputed O(1) slot dispatch metadata (zero strcmp on hot path)  */

enum {
    EMUGL_SPECIAL_NONE = 0,
    EMUGL_SPECIAL_FENCE,
    EMUGL_SPECIAL_TEX_PARAM,
    EMUGL_SPECIAL_PROG_UNIFORM,
    EMUGL_SPECIAL_DELETE_PROGRAM,
    EMUGL_SPECIAL_PIXEL_STOREI,
};

enum {
    EMUGL_TB_NONE = 0,
    EMUGL_TB_DRAW_ARRAYS,
};

enum {
    EMUGL_TA_NONE = 0,
    EMUGL_TA_BIND_BUFFER,
    EMUGL_TA_BIND_VAO,
    EMUGL_TA_BIND_FBO,
    EMUGL_TA_FBO_TEX2D,
    EMUGL_TA_ACTIVE_TEX,
    EMUGL_TA_BIND_TEX,
    EMUGL_TA_ENABLE_CLIENT_STATE,
    EMUGL_TA_DISABLE_CLIENT_STATE,
    EMUGL_TA_CLIENT_ACTIVE_TEX,
    EMUGL_TA_ENABLE_VAA,
    EMUGL_TA_DISABLE_VAA,
    EMUGL_TA_ENABLE,
    EMUGL_TA_DISABLE,
    EMUGL_TA_MARK_DRAWN,
    EMUGL_TA_FLUSH,
};

enum {
    EMUGL_MAN_NONE = 0,
    EMUGL_MAN_GEN,
    EMUGL_MAN_DELETE,
    EMUGL_MAN_DELETE_TEX,
    EMUGL_MAN_DELETE_BUF,
    EMUGL_MAN_DELETE_FBO,
    EMUGL_MAN_DELETE_VAO,
    EMUGL_MAN_GET_V,
    EMUGL_MAN_UNIFORM_V,
    EMUGL_MAN_UNIFORM_MAT_V,
    EMUGL_MAN_VERTEX_ATTRIB_FV,
    EMUGL_MAN_SHADER_SOURCE,
    EMUGL_MAN_GET_OBJ_IV,
    EMUGL_MAN_GET_FBO_ATTACH_IV,
    EMUGL_MAN_GET_LOG,
    EMUGL_MAN_GET_LOC,
    EMUGL_MAN_BIND_ATTRIB_LOC,
    EMUGL_MAN_GET_ACTIVE,
    EMUGL_MAN_GET_PREC_FMT,
    EMUGL_MAN_TEX_IMAGE_2D,
    EMUGL_MAN_TEX_SUB_IMAGE_2D,
    EMUGL_MAN_COMPRESSED_TEX_2D,
    EMUGL_MAN_TEX_PARAM_V,
    EMUGL_MAN_BUFFER_DATA,
    EMUGL_MAN_BUFFER_SUB_DATA,
    EMUGL_MAN_VERTEX_ATTRIB_PTR,
    EMUGL_MAN_ES1_ARRAY_PTR,
    EMUGL_MAN_DRAW_ELEMENTS,
    EMUGL_MAN_READ_PIXELS,
    EMUGL_MAN_DISCARD_FBO,
    EMUGL_MAN_DEBUG_NOP,
    EMUGL_MAN_ES1_VECTOR,
};

enum {
    EMUGL_ES1_MATRIX = 1,
    EMUGL_ES1_CLIP_PLANE,
    EMUGL_ES1_DRAW_TEX,
    EMUGL_ES1_LIGHT_MODEL,
    EMUGL_ES1_FOG,
    EMUGL_ES1_LIGHT,
    EMUGL_ES1_MATERIAL,
    EMUGL_ES1_TEX_ENV,
    EMUGL_ES1_TEX_PARAM,
    EMUGL_ES1_POINT_PARAM,
    EMUGL_ES1_GET_FIXEDV,
};

typedef struct EmuglSlotMeta {
    uint8_t nwords;
    uint8_t special;
    uint8_t special_param;          /* TEX_PARAM flags: 1=vec, 2=float, 4=0x28FF */
    uint8_t track_before;
    uint8_t track_after;
    uint8_t manual;
    uint8_t param;                  /* comp / esz / array kind / es1 kind */
    uint8_t es1_nargs;              /* 1..3 | (is_get << 7) */
    uint8_t is_scalar;
    uint16_t prog_uniform_slot;     /* target glUniform* slot for glProgramUniform* */
} EmuglSlotMeta;

static EmuglSlotMeta slot_meta[EMUGL_NSLOTS];

static uint8_t es1_classify(const char *name)
{
    if (strstr(name, "Matrix"))         return EMUGL_ES1_MATRIX;
    if (strstr(name, "ClipPlane"))      return EMUGL_ES1_CLIP_PLANE;
    if (strstr(name, "DrawTex"))        return EMUGL_ES1_DRAW_TEX;
    if (strstr(name, "LightModel"))     return EMUGL_ES1_LIGHT_MODEL;
    if (strstr(name, "Fog"))            return EMUGL_ES1_FOG;
    if (strstr(name, "Light"))          return EMUGL_ES1_LIGHT;
    if (strstr(name, "Material"))       return EMUGL_ES1_MATERIAL;
    if (strstr(name, "TexEnv"))         return EMUGL_ES1_TEX_ENV;
    if (strstr(name, "TexParameter"))   return EMUGL_ES1_TEX_PARAM;
    if (strstr(name, "PointParameter")) return EMUGL_ES1_POINT_PARAM;
    if (!strcmp(name, "glGetFixedv"))   return EMUGL_ES1_GET_FIXEDV;
    return 0;
}

static void emugl_init_slot_meta(void)
{
    for (int i = 0; i < EMUGL_NSLOTS; i++) {
        const EmuglSlot *sl = &emugl_slots[i];
        EmuglSlotMeta *m = &slot_meta[i];
        const char *name = sl->name;
        const char *kinds = sl->kinds;

        m->nwords = name ? MIN(sl->nwords, 16) : 3;
        if (i >= 463 && i <= 470) {
            m->special = EMUGL_SPECIAL_FENCE;
            continue;
        }
        if (!name) {
            continue;
        }
        m->is_scalar = kinds && !strchr(kinds, 'p');

        /* Special hooks */
        if (g_str_has_prefix(name, "glProgramUniform")) {
            g_autofree char *base = g_strdup_printf(
                "glUniform%s", name + strlen("glProgramUniform"));

            m->special = EMUGL_SPECIAL_PROG_UNIFORM;
            if (g_str_has_suffix(base, "EXT")) {
                base[strlen(base) - 3] = 0;
            }
            for (int t = 0; t < EMUGL_NSLOTS; t++) {
                if (emugl_slots[t].name && !strcmp(emugl_slots[t].name, base)) {
                    if (fn_of[t]) {
                        m->prog_uniform_slot = t;
                    }
                    break;
                }
            }
        } else if (!strcmp(name, "glDeleteProgram")) {
            m->special = EMUGL_SPECIAL_DELETE_PROGRAM;
        } else if (!strcmp(name, "glPixelStorei")) {
            m->special = EMUGL_SPECIAL_PIXEL_STOREI;
        } else if (g_str_has_prefix(name, "glTexParameter")) {
            m->special = EMUGL_SPECIAL_TEX_PARAM;
            if (g_str_has_suffix(name, "v")) {
                m->special_param |= 1;
            }
            if (!strcmp(name, "glTexParameterf") || !strcmp(name, "glTexParameterfv")) {
                m->special_param |= 2;
            }
            if (!strcmp(name, "glTexParameteri") || !strcmp(name, "glTexParameterf")) {
                m->special_param |= 4;
            }
        }

        /* track_before */
        if (!strcmp(name, "glDrawArrays")) {
            m->track_before = EMUGL_TB_DRAW_ARRAYS;
        }

        /* track_after */
        if (!strcmp(name, "glBindBuffer")) {
            m->track_after = EMUGL_TA_BIND_BUFFER;
        } else if (!strcmp(name, "glBindVertexArrayOES") || !strcmp(name, "glBindVertexArray")) {
            m->track_after = EMUGL_TA_BIND_VAO;
        } else if (!strcmp(name, "glBindFramebuffer")) {
            m->track_after = EMUGL_TA_BIND_FBO;
        } else if (!strcmp(name, "glFramebufferTexture2D")) {
            m->track_after = EMUGL_TA_FBO_TEX2D;
        } else if (!strcmp(name, "glActiveTexture")) {
            m->track_after = EMUGL_TA_ACTIVE_TEX;
        } else if (!strcmp(name, "glBindTexture")) {
            m->track_after = EMUGL_TA_BIND_TEX;
        } else if (!strcmp(name, "glEnableClientState")) {
            m->track_after = EMUGL_TA_ENABLE_CLIENT_STATE;
        } else if (!strcmp(name, "glDisableClientState")) {
            m->track_after = EMUGL_TA_DISABLE_CLIENT_STATE;
        } else if (!strcmp(name, "glClientActiveTexture")) {
            m->track_after = EMUGL_TA_CLIENT_ACTIVE_TEX;
        } else if (!strcmp(name, "glEnableVertexAttribArray")) {
            m->track_after = EMUGL_TA_ENABLE_VAA;
        } else if (!strcmp(name, "glDisableVertexAttribArray")) {
            m->track_after = EMUGL_TA_DISABLE_VAA;
        } else if (!strcmp(name, "glEnable")) {
            m->track_after = EMUGL_TA_ENABLE;
        } else if (!strcmp(name, "glDisable")) {
            m->track_after = EMUGL_TA_DISABLE;
        } else if (!strcmp(name, "glDrawArrays") || !strcmp(name, "glClear")) {
            m->track_after = EMUGL_TA_MARK_DRAWN;
        } else if (!strcmp(name, "glFlush") || !strcmp(name, "glFinish")) {
            m->track_after = EMUGL_TA_FLUSH;
        }

        if (m->is_scalar) {
            continue;
        }

        /* Pointer-taking manual dispatch classification */
        if (g_str_has_prefix(name, "glGen") && !strcmp(kinds, "ip")) {
            m->manual = EMUGL_MAN_GEN;
        } else if (g_str_has_prefix(name, "glDelete") && !strcmp(kinds, "ip")) {
            if (!strcmp(name, "glDeleteTextures")) {
                m->manual = EMUGL_MAN_DELETE_TEX;
            } else if (g_str_has_prefix(name, "glDeleteBuffers")) {
                m->manual = EMUGL_MAN_DELETE_BUF;
            } else if (g_str_has_prefix(name, "glDeleteFramebuffers")) {
                m->manual = EMUGL_MAN_DELETE_FBO;
            } else if (g_str_has_prefix(name, "glDeleteVertexArrays")) {
                m->manual = EMUGL_MAN_DELETE_VAO;
            } else {
                m->manual = EMUGL_MAN_DELETE;
            }
        } else if (!strcmp(name, "glGetIntegerv") || !strcmp(name, "glGetFloatv") ||
                   !strcmp(name, "glGetBooleanv")) {
            m->manual = EMUGL_MAN_GET_V;
            m->param = name[5] == 'B' ? 1 : 4;
        } else if (g_str_has_prefix(name, "glUniform") && g_str_has_suffix(name, "v")) {
            int comp = name[strlen(name) - 3] - '0';
            if (strstr(name, "Matrix")) {
                m->manual = EMUGL_MAN_UNIFORM_MAT_V;
                m->param = comp * comp;
            } else {
                m->manual = EMUGL_MAN_UNIFORM_V;
                m->param = comp;
            }
        } else if (g_str_has_prefix(name, "glVertexAttrib") && name[14] >= '1' &&
                   name[14] <= '4' && g_str_has_suffix(name, "fv")) {
            m->manual = EMUGL_MAN_VERTEX_ATTRIB_FV;
            m->param = name[14] - '0';
        } else if (!strcmp(name, "glShaderSource")) {
            m->manual = EMUGL_MAN_SHADER_SOURCE;
        } else if (!strcmp(name, "glGetShaderiv") || !strcmp(name, "glGetProgramiv") ||
                   !strcmp(name, "glGetBufferParameteriv") ||
                   !strcmp(name, "glGetRenderbufferParameteriv") ||
                   !strcmp(name, "glGetTexParameteriv") ||
                   !strcmp(name, "glGetTexParameterfv") ||
                   !strcmp(name, "glGetVertexAttribiv") ||
                   !strcmp(name, "glGetVertexAttribfv") ||
                   !strcmp(name, "glGetUniformiv") || !strcmp(name, "glGetUniformfv")) {
            m->manual = EMUGL_MAN_GET_OBJ_IV;
        } else if (!strcmp(name, "glGetFramebufferAttachmentParameteriv")) {
            m->manual = EMUGL_MAN_GET_FBO_ATTACH_IV;
        } else if (!strcmp(name, "glGetShaderInfoLog") ||
                   !strcmp(name, "glGetProgramInfoLog") ||
                   !strcmp(name, "glGetShaderSource")) {
            m->manual = EMUGL_MAN_GET_LOG;
        } else if (!strcmp(name, "glGetUniformLocation") ||
                   !strcmp(name, "glGetAttribLocation")) {
            m->manual = EMUGL_MAN_GET_LOC;
        } else if (!strcmp(name, "glBindAttribLocation")) {
            m->manual = EMUGL_MAN_BIND_ATTRIB_LOC;
        } else if (!strcmp(name, "glGetActiveUniform") ||
                   !strcmp(name, "glGetActiveAttrib")) {
            m->manual = EMUGL_MAN_GET_ACTIVE;
        } else if (!strcmp(name, "glGetShaderPrecisionFormat")) {
            m->manual = EMUGL_MAN_GET_PREC_FMT;
        } else if (!strcmp(name, "glTexImage2D")) {
            m->manual = EMUGL_MAN_TEX_IMAGE_2D;
        } else if (!strcmp(name, "glTexSubImage2D")) {
            m->manual = EMUGL_MAN_TEX_SUB_IMAGE_2D;
        } else if (!strcmp(name, "glCompressedTexImage2D")) {
            m->manual = EMUGL_MAN_COMPRESSED_TEX_2D;
        } else if (!strcmp(name, "glTexParameteriv") || !strcmp(name, "glTexParameterfv")) {
            m->manual = EMUGL_MAN_TEX_PARAM_V;
        } else if (!strcmp(name, "glBufferData")) {
            m->manual = EMUGL_MAN_BUFFER_DATA;
        } else if (!strcmp(name, "glBufferSubData")) {
            m->manual = EMUGL_MAN_BUFFER_SUB_DATA;
        } else if (!strcmp(name, "glVertexAttribPointer")) {
            m->manual = EMUGL_MAN_VERTEX_ATTRIB_PTR;
        } else if (!strcmp(name, "glVertexPointer") || !strcmp(name, "glColorPointer") ||
                   !strcmp(name, "glTexCoordPointer") || !strcmp(name, "glNormalPointer") ||
                   !strcmp(name, "glPointSizePointerOES")) {
            m->manual = EMUGL_MAN_ES1_ARRAY_PTR;
            m->param = name[2] == 'V' ? 0 : name[2] == 'C' ? 1 :
                       name[2] == 'N' ? 2 : name[2] == 'P' ? 3 : 4;
        } else if (!strcmp(name, "glDrawElements")) {
            m->manual = EMUGL_MAN_DRAW_ELEMENTS;
        } else if (!strcmp(name, "glReadPixels")) {
            m->manual = EMUGL_MAN_READ_PIXELS;
        } else if (!strcmp(name, "glDiscardFramebufferEXT")) {
            m->manual = EMUGL_MAN_DISCARD_FBO;
        } else if (!strcmp(name, "glLabelObjectEXT") ||
                   !strcmp(name, "glInsertEventMarkerEXT") ||
                   !strcmp(name, "glPushGroupMarkerEXT") ||
                   !strcmp(name, "glGetObjectLabelEXT")) {
            m->manual = EMUGL_MAN_DEBUG_NOP;
        } else if (kinds) {
            uint32_t nargs = strlen(kinds);
            uint8_t k;

            if (nargs >= 1 && nargs <= 3 && kinds[nargs - 1] == 'p' &&
                strchr(kinds, 'p') == kinds + nargs - 1 &&
                (k = es1_classify(name)) != 0) {
                m->manual = EMUGL_MAN_ES1_VECTOR;
                m->param = k;
                m->es1_nargs = nargs | (g_str_has_prefix(name, "glGet") ? 0x80 : 0);
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Pointer-taking functions                                           */

#define W(i) (call->w[i])
#define FN(t) ((t)fn_of[call->slot])

/* number of values glGet* writes for pname */
static uint32_t get_count(GLenum pname)
{
    switch (pname) {
    case 0x0BA2: case 0x0C10: case 0x0C22: case 0x0C23:  /* VIEWPORT, SCISSOR_BOX, COLOR_CLEAR_VALUE, COLOR_WRITEMASK */
    case 0x8005:                                           /* BLEND_COLOR */
        return 4;
    case 0x0D3A: case 0x846D: case 0x846E: case 0x0B70:   /* MAX_VIEWPORT_DIMS, ALIASED_*_RANGE, DEPTH_RANGE */
        return 2;
    case 0x0BA6: case 0x0BA7: case 0x0BA8:                 /* ES1 matrices */
        return 16;
    case 0x86A3:                                           /* COMPRESSED_TEXTURE_FORMATS */
        return 32;
    }
    return 1;
}

static uint32_t es1_count_kind(uint8_t kind, GLenum pname)
{
    switch (kind) {
    case EMUGL_ES1_MATRIX:      return 16;
    case EMUGL_ES1_CLIP_PLANE:  return 4;
    case EMUGL_ES1_DRAW_TEX:    return 5;
    case EMUGL_ES1_LIGHT_MODEL: return pname == 0x0B53 ? 4 : 1;
    case EMUGL_ES1_FOG:         return pname == 0x0B66 ? 4 : 1;
    case EMUGL_ES1_LIGHT:       return (pname >= 0x1200 && pname <= 0x1203) ? 4 :
                                       pname == 0x1204 ? 3 : 1;
    case EMUGL_ES1_MATERIAL:    return pname == 0x1601 ? 1 : 4;
    case EMUGL_ES1_TEX_ENV:     return pname == 0x2201 ? 4 : 1;
    case EMUGL_ES1_TEX_PARAM:   return (pname == 0x1004 || pname == 0x8B9D) ? 4 : 1;
    case EMUGL_ES1_POINT_PARAM: return pname == 0x8129 ? 3 : 1;
    case EMUGL_ES1_GET_FIXEDV:  return get_count(pname);
    default:                    return 0;
    }
}

static bool call_manual(EmuglCall *call, EmuglCtx *c, const EmuglSlotMeta *m)
{
    void *fn = fn_of[call->slot];

    if (unlikely(!fn || !m->manual)) {
        return false;
    }
    switch (m->manual) {
    case EMUGL_MAN_UNIFORM_V: {
        uint32_t cnt = MIN(W(1), 1024u);
        uint32_t bytes = cnt * m->param * 4u;
        uint32_t sbuf[64];
        void *v = bytes <= sizeof(sbuf) ? (void *)sbuf : ctx_scratch(c, bytes);

        if (W(2) && bytes) {
            arm_guest_read(call->env, W(2), v, bytes, call->ra);
        }
        FN(void (*)(GLint, GLsizei, const void *))(W(0), cnt, v);
        return true;
    }
    case EMUGL_MAN_UNIFORM_MAT_V: {
        uint32_t cnt = MIN(W(1), 1024u);
        uint32_t bytes = cnt * m->param * 4u;
        uint32_t sbuf[64];
        void *v = bytes <= sizeof(sbuf) ? (void *)sbuf : ctx_scratch(c, bytes);

        if (W(3) && bytes) {
            arm_guest_read(call->env, W(3), v, bytes, call->ra);
        }
        FN(void (*)(GLint, GLsizei, uint8_t, const void *))(W(0), cnt, W(2), v);
        return true;
    }
    case EMUGL_MAN_DRAW_ELEMENTS: {
        GLsizei count = W(1);
        GLenum type = W(2);
        uint32_t isz = type == 0x1401 ? 1 : type == 0x1403 ? 2 : 4;
        uint32_t hi = 0, i;

        if (count <= 0) {
            return true;
        }
        refresh_bound(c);
        if (!c->element_buffer) {
            uint32_t bytes = (uint32_t)count * isz;
            uint8_t sidx[2048];
            uint8_t *idx = bytes <= sizeof(sidx) ? sidx : ctx_scratch(c, bytes);

            if (W(3) && bytes) {
                arm_guest_read(call->env, W(3), idx, bytes, call->ra);
            }
            if (unlikely(c->client_attr_mask)) {
                if (isz == 2) {
                    const uint16_t *p16 = (const uint16_t *)idx;
                    for (i = 0; i < (uint32_t)count; i++) {
                        if (p16[i] > hi) {
                            hi = p16[i];
                        }
                    }
                } else if (isz == 1) {
                    for (i = 0; i < (uint32_t)count; i++) {
                        if (idx[i] > hi) {
                            hi = idx[i];
                        }
                    }
                } else {
                    const uint32_t *p32 = (const uint32_t *)idx;
                    for (i = 0; i < (uint32_t)count; i++) {
                        if (p32[i] > hi) {
                            hi = p32[i];
                        }
                    }
                }
                stream_arrays_bounded(call, c, 0, hi + 1, false);
            }
            if (unlikely(!c->stream_ibo)) {
                p_glGenBuffers(1, &c->stream_ibo);
            }
            p_glBindBuffer(0x8893, c->stream_ibo);
            p_glBufferData(0x8893, bytes, idx, 0x88E0);
            FN(void (*)(GLenum, GLsizei, GLenum, const void *))(W(0), count, type, NULL);
            p_glBindBuffer(0x8893, 0);
        } else {
            if (unlikely(client_arrays(c))) {
                GByteArray *b = c->share->indices ? g_hash_table_lookup(
                    c->share->indices, GUINT_TO_POINTER(c->element_buffer)) : NULL;
                uint32_t off = W(3);

                if (b && off <= b->len && (uint64_t)count * isz <= b->len - off) {
                    const uint8_t *p = b->data + off;

                    for (i = 0; i < (uint32_t)count; i++) {
                        uint32_t v = isz == 1 ? p[i] : isz == 2 ?
                                     ((const uint16_t *)p)[i] : ((const uint32_t *)p)[i];
                        hi = MAX(hi, v);
                    }
                    stream_arrays_bounded(call, c, 0, hi + 1, false);
                } else {
                    stream_arrays_bounded(call, c, 0, 65536, true);
                }
            }
            FN(void (*)(GLenum, GLsizei, GLenum, const void *))
                (W(0), count, type, (void *)(uintptr_t)W(3));
        }
        mark_drawn(c);
        return true;
    }
    case EMUGL_MAN_VERTEX_ATTRIB_PTR: {
        uint32_t i = W(0);

        if (i < EMUGL_GENERIC) {
            EmuglAttrib *a = &c->attr[i];

            a->size = W(1);
            a->type = W(2);
            a->norm = W(3);
            a->stride = W(4);
            a->ptr = W(5);
            a->buffer = c->array_buffer;
            attr_update_mask(c, i);
        }
        if (c->array_buffer) {
            FN(void (*)(GLuint, GLint, GLenum, uint8_t, GLsizei, const void *))
                (W(0), W(1), W(2), W(3), W(4), (void *)(uintptr_t)W(5));
        }
        return true;
    }
    case EMUGL_MAN_ES1_ARRAY_PTR: {
        int i = m->param == 0 ? EMUGL_A_VERTEX :
                m->param == 1 ? EMUGL_A_COLOR :
                m->param == 2 ? EMUGL_A_NORMAL :
                m->param == 3 ? EMUGL_A_POINTSIZE :
                EMUGL_A_TEXCOORD + c->client_unit;
        bool sized = m->param != 2 && m->param != 3;
        EmuglAttrib *a = &c->attr[i];

        a->size = sized ? W(0) : i == EMUGL_A_NORMAL ? 3 : 1;
        a->type = sized ? W(1) : W(0);
        a->stride = sized ? W(2) : W(1);
        a->ptr = sized ? W(3) : W(2);
        a->norm = 0;
        a->buffer = c->array_buffer;
        attr_update_mask(c, i);
        if (c->array_buffer) {
            attrib_pointer(c, i, a, a->ptr);
        }
        return true;
    }
    case EMUGL_MAN_VERTEX_ATTRIB_FV: {
        uint32_t v[4] = { 0 };

        if (W(1)) {
            arm_guest_read(call->env, W(1), v, m->param * 4u, call->ra);
        }
        FN(void (*)(GLuint, const void *))(W(0), v);
        return true;
    }
    case EMUGL_MAN_DISCARD_FBO: {
        uint32_t n = MIN(W(1), 8u);
        uint32_t v[8] = { 0 };

        if (W(2) && n) {
            arm_guest_read(call->env, W(2), v, n * 4u, call->ra);
        }
        FN(void (*)(GLenum, GLsizei, const void *))(W(0), n, v);
        return true;
    }
    case EMUGL_MAN_BUFFER_DATA: {
        uint32_t size = MIN(W(1), 256u << 20);
        void *d = NULL;

        if (W(2) && size) {
            d = ctx_scratch(c, size);
            arm_guest_read(call->env, W(2), d, size, call->ra);
        }
        FN(void (*)(GLenum, intptr_t, const void *, GLenum))(W(0), size, d, W(3));
        indices_update(c, W(0), 0, size, d, true);
        return true;
    }
    case EMUGL_MAN_BUFFER_SUB_DATA: {
        uint32_t size = MIN(W(2), 256u << 20);
        void *d = ctx_scratch(c, size);

        if (W(3) && size) {
            arm_guest_read(call->env, W(3), d, size, call->ra);
        }
        FN(void (*)(GLenum, intptr_t, intptr_t, const void *))(W(0), W(1), size, d);
        indices_update(c, W(0), W(1), size, d, false);
        return true;
    }
    case EMUGL_MAN_ES1_VECTOR: {
        uint32_t nargs = m->es1_nargs & 0x7f;
        bool get = (m->es1_nargs & 0x80) != 0;
        uint32_t n = es1_count_kind(m->param, nargs >= 2 ? W(nargs - 2) : 0);
        uint32_t va = W(nargs - 1);
        uint32_t v[32] = { 0 };

        if (!n) {
            return false;
        }
        if (get) {
            OUT(va, n * 4);
        } else if (va) {
            arm_guest_read(call->env, va, v, n * 4, call->ra);
        }
        switch (nargs) {
        case 1:
            ((void (*)(void *))fn)(v);
            break;
        case 2:
            ((void (*)(GLenum, void *))fn)(W(0), v);
            break;
        default:
            ((void (*)(GLenum, GLenum, void *))fn)(W(0), W(1), v);
        }
        if (get) {
            gwrite(call, va, v, n * 4);
        }
        return true;
    }
    case EMUGL_MAN_GEN: {
        uint32_t n = MIN(W(0), 4096u);
        GLuint sv[64];
        GLuint *v = n <= 64 ? sv : ctx_scratch(c, (n + 1) * 4u);

        OUT(W(1), n * 4);
        memset(v, 0, n * 4u);
        FN(void (*)(GLsizei, GLuint *))(n, v);
        gwrite(call, W(1), v, n * 4);
        return true;
    }
    case EMUGL_MAN_DELETE:
    case EMUGL_MAN_DELETE_TEX:
    case EMUGL_MAN_DELETE_BUF:
    case EMUGL_MAN_DELETE_FBO:
    case EMUGL_MAN_DELETE_VAO: {
        uint32_t n = MIN(W(0), 4096u);
        GLuint sv[64];
        GLuint *v = n <= 64 ? sv : ctx_scratch(c, (n + 1) * 4u);

        if (W(1) && n) {
            arm_guest_read(call->env, W(1), v, n * 4u, call->ra);
        }
        FN(void (*)(GLsizei, const GLuint *))(n, v);
        if (m->manual == EMUGL_MAN_DELETE_TEX) {
            for (uint32_t i = 0; i < n; i++) {
                if (!v[i]) {
                    continue;
                }
                for (uint32_t u = 0; u < EMUGL_UNITS; u++) {
                    if (c->tex2d[u] == v[i]) {
                        c->tex2d[u] = 0;
                        c->surf_units_mask &= ~(1u << u);
                    }
                }
            }
            surf_forget(c->share, v, n);
        } else if (m->manual == EMUGL_MAN_DELETE_BUF) {
            for (uint32_t i = 0; i < n; i++) {
                if (!v[i]) {
                    continue;
                }
                if (c->array_buffer == v[i]) {
                    c->array_buffer = 0;
                }
                if (c->element_buffer == v[i]) {
                    c->element_buffer = 0;
                }
                if (c->share->indices) {
                    g_hash_table_remove(c->share->indices, GUINT_TO_POINTER(v[i]));
                }
            }
        } else if (m->manual == EMUGL_MAN_DELETE_FBO) {
            for (uint32_t i = 0; i < n; i++) {
                if (!v[i]) {
                    continue;
                }
                if (c->draw_fbo == v[i]) {
                    c->draw_fbo = 0;
                    c->draw_surf = NULL;
                }
                if (c->guest_read_fbo == v[i]) {
                    c->guest_read_fbo = 0;
                }
            }
        } else if (m->manual == EMUGL_MAN_DELETE_VAO) {
            for (uint32_t i = 0; i < n; i++) {
                if (!v[i]) {
                    continue;
                }
                if (v[i] == c->vao) {
                    vao_switch(c, 0);   /* deleting the bound one unbinds it */
                }
                if (c->vaos) {
                    g_hash_table_remove(c->vaos, GUINT_TO_POINTER(v[i] + 1));
                }
            }
        }
        return true;
    }
    case EMUGL_MAN_GET_V: {
        uint32_t n = get_count(W(0));
        uint32_t esz = m->param;
        uint8_t v[64 * 4] = { 0 };

        OUT(W(1), n * esz);
        FN(void (*)(GLenum, void *))(W(0), v);
        gwrite(call, W(1), v, n * esz);
        return true;
    }
    case EMUGL_MAN_TEX_PARAM_V: {
        uint32_t v[4] = { 0 };
        uint32_t bytes = (W(1) == 0x1004 || W(1) == 0x8B9D) ? 16u : 4u;

        if (W(2)) {
            arm_guest_read(call->env, W(2), v, bytes, call->ra);
        }
        FN(void (*)(GLenum, GLenum, const void *))(W(0), W(1), v);
        return true;
    }
    case EMUGL_MAN_TEX_IMAGE_2D:
    case EMUGL_MAN_TEX_SUB_IMAGE_2D: {
        bool sub = m->manual == EMUGL_MAN_TEX_SUB_IMAGE_2D;
        GLsizei w = sub ? W(4) : W(3), h = sub ? W(5) : W(4);
        GLenum ifmt = sub ? 0 : W(2), fmt = W(6), type = W(7);
        uint32_t va = W(8);
        uint32_t bpp, tight, pitch, y;
        g_autofree uint8_t *px = NULL;
        bool wide16 = type == 0x8366 || type == 0x8365;   /* 1555, 4444 _REV */

        if (type == 0x8367) {                   /* UNSIGNED_INT_8_8_8_8_REV */
            type = 0x1401;
        }
        if (fmt == 0x80E1 && (ifmt == 0x1908 || ifmt == 0x80E1)) {
            ifmt = 0x80E1;
        }
        bpp = type == 0x1401 ?
            (fmt == 0x1908 || fmt == 0x80E1 ? 4 : fmt == 0x1907 ? 3 :
             fmt == 0x190A ? 2 : 1) :
            type == 0x1406 ? 4 * (fmt == 0x1908 ? 4 : fmt == 0x1907 ? 3 :
                                  fmt == 0x190A ? 2 : 1) : 2;
        tight = (uint32_t)MAX(w, 0) * bpp;
        pitch = c->unpack_row_bytes ? c->unpack_row_bytes :
                (tight + c->unpack_align - 1) & ~(uint32_t)(c->unpack_align - 1);
        if (va && w > 0 && h > 0) {
            if (pitch == tight) {
                px = gread(call, va, tight * h);
            } else {
                px = g_malloc(tight * h);
                for (y = 0; y < (uint32_t)h; y++) {
                    arm_guest_read(call->env, va + y * pitch, px + y * tight,
                                   tight, call->ra);
                }
            }
        }
        if (wide16 && px) {                     /* as BGRA (expand16) */
            uint8_t *wide = expand16(px, (size_t)w * h, type == 0x8365, true);

            g_free(px);
            px = wide;
        }
        if (wide16) {
            fmt = 0x80E1;                       /* BGRA_EXT */
            ifmt = sub ? 0 : 0x80E1;
            type = 0x1401;
        }
        p_glPixelStorei(0x0CF5, 1);
        if (sub) {
            FN(void (*)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum,
                        GLenum, const void *))
                (W(0), W(1), W(2), W(3), w, h, fmt, type, px);
        } else {
            FN(void (*)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum,
                        GLenum, const void *))
                (W(0), W(1), ifmt, w, h, W(5), fmt, type, px);
        }
        p_glPixelStorei(0x0CF5, c->unpack_align);
        return true;
    }
    case EMUGL_MAN_COMPRESSED_TEX_2D: {
        g_autofree void *d = gread(call, W(7), MIN(W(6), 64 << 20));

        FN(void (*)(GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei,
                    const void *))(W(0), W(1), W(2), W(3), W(4), W(5), W(6), d);
        return true;
    }
    case EMUGL_MAN_GET_LOC: {
        char s[257];

        gstr_buf(call, W(1), s, 256);
        call->ret = FN(GLint (*)(GLuint, const char *))(W(0), s);
        return true;
    }
    case EMUGL_MAN_BIND_ATTRIB_LOC: {
        char s[257];

        gstr_buf(call, W(2), s, 256);
        FN(void (*)(GLuint, GLuint, const char *))(W(0), W(1), s);
        return true;
    }
    case EMUGL_MAN_GET_OBJ_IV: {
        uint32_t v[4] = { 0 };

        OUT(W(2), 4);
        FN(void (*)(GLuint, GLenum, void *))(W(0), W(1), v);
        gwrite(call, W(2), v, 4);
        return true;
    }
    case EMUGL_MAN_GET_FBO_ATTACH_IV: {
        uint32_t v = 0;

        OUT(W(3), 4);
        FN(void (*)(GLenum, GLenum, GLenum, void *))(W(0), W(1), W(2), &v);
        gwrite(call, W(3), &v, 4);
        return true;
    }
    case EMUGL_MAN_SHADER_SOURCE: {
        uint32_t n = MIN(W(1), 256), i;
        g_autofree uint32_t *strs = gread(call, W(2), n * 4);
        g_autofree uint32_t *lens = W(3) ? gread(call, W(3), n * 4) : NULL;
        char **s = g_new0(char *, n + 1);

        for (i = 0; i < n; i++) {
            if (lens && (int32_t)lens[i] >= 0) {
                s[i] = gread(call, strs[i], lens[i] + 1);
                s[i][lens[i]] = 0;
            } else {
                s[i] = gstr(call, strs[i], 1 << 20);
            }
        }
        FN(void (*)(GLuint, GLsizei, char **, const GLint *))(W(0), n, s, NULL);
        g_strfreev(s);
        return true;
    }
    case EMUGL_MAN_GET_LOG: {
        uint32_t max = MIN(W(1), 1 << 16);
        g_autofree char *s = g_malloc0(max + 1);
        GLsizei len = 0;

        OUT(W(2), 4);
        OUT(W(3), max);
        FN(void (*)(GLuint, GLsizei, GLsizei *, char *))(W(0), max, &len, s);
        gwrite(call, W(2), &len, 4);
        gwrite(call, W(3), s, MIN(len + 1, max));
        return true;
    }
    case EMUGL_MAN_GET_ACTIVE: {
        uint32_t max = MIN(W(2), 1024);
        g_autofree char *s = g_malloc0(max + 1);
        GLsizei len = 0;
        GLint size = 0;
        GLenum type = 0;

        OUT(W(3), 4);
        OUT(W(4), 4);
        OUT(W(5), 4);
        OUT(W(6), max);
        FN(void (*)(GLuint, GLuint, GLsizei, GLsizei *, GLint *, GLenum *, char *))
            (W(0), W(1), max, &len, &size, &type, s);
        gwrite(call, W(3), &len, 4);
        gwrite(call, W(4), &size, 4);
        gwrite(call, W(5), &type, 4);
        gwrite(call, W(6), s, MIN(len + 1, max));
        return true;
    }
    case EMUGL_MAN_GET_PREC_FMT: {
        GLint range[2] = { 0 }, prec = 0;

        OUT(W(2), 8);
        OUT(W(3), 4);
        FN(void (*)(GLenum, GLenum, GLint *, GLint *))(W(0), W(1), range, &prec);
        gwrite(call, W(2), range, 8);
        gwrite(call, W(3), &prec, 4);
        return true;
    }
    case EMUGL_MAN_READ_PIXELS: {
        uint32_t bpp = W(4) == 0x1908 || W(4) == 0x80E1 ? 4 : 2;
        uint32_t size = W(2) * W(3) * bpp;
        g_autofree void *px = g_malloc0(size ? size : 1);

        OUT(W(6), size);
        FN(void (*)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))
            (W(0), W(1), W(2), W(3), W(4), W(5), px);
        gwrite(call, W(6), px, size);
        return true;
    }
    case EMUGL_MAN_DEBUG_NOP:
        return true;
    default:
        return false;
    }
}

/* ------------------------------------------------------------------ */
/* Scalar calls that also update our tracking                          */

static inline void track_after(EmuglCall *call, EmuglCtx *c, uint8_t ta)
{
    switch (ta) {
    case EMUGL_TA_BIND_BUFFER:
        if (W(0) == 0x8892) {
            c->array_buffer = W(1);
        } else if (W(0) == 0x8893) {
            c->element_buffer = W(1);
        }
        break;
    case EMUGL_TA_BIND_VAO:
        if (W(0) != c->vao) {
            vao_switch(c, W(0));
        }
        break;
    case EMUGL_TA_BIND_FBO:
        if (W(0) == 0x8CA8) {               /* READ_FRAMEBUFFER */
            c->guest_read_fbo = W(1);
        } else if (W(0) == 0x8CA9) {        /* DRAW_FRAMEBUFFER */
            c->draw_fbo = W(1);
            c->draw_surf = fbo_color_surf_lookup(c->share, c->draw_fbo);
        } else {                            /* GL_FRAMEBUFFER */
            c->draw_fbo = W(1);
            c->guest_read_fbo = W(1);
            c->draw_surf = fbo_color_surf_lookup(c->share, c->draw_fbo);
        }
        break;
    case EMUGL_TA_FBO_TEX2D:
        if (W(1) == 0x8CE0) {               /* COLOR_ATTACHMENT0 */
            GLuint fbo = (W(0) == 0x8CA8) ? c->guest_read_fbo : c->draw_fbo;
            fbo_set_color(c, fbo, W(3));
        }
        break;
    case EMUGL_TA_ACTIVE_TEX:
        c->active_unit = (W(0) - 0x84C0) % EMUGL_UNITS;
        break;
    case EMUGL_TA_BIND_TEX:
        if (W(0) == 0x0DE1) {
            GLuint tex = W(1);
            EmuglSurf *s;

            c->tex2d[c->active_unit] = tex;
            s = tex ? surf_find(c->share, tex) : NULL;
            if (unlikely(s)) {
                c->surf_units_mask |= 1u << c->active_unit;
                surf_refresh(s);
            } else {
                c->surf_units_mask &= ~(1u << c->active_unit);
            }
        }
        break;
    case EMUGL_TA_ENABLE_CLIENT_STATE:
    case EMUGL_TA_DISABLE_CLIENT_STATE: {
        int i = W(0) == 0x8074 ? EMUGL_A_VERTEX : W(0) == 0x8075 ? EMUGL_A_NORMAL :
                W(0) == 0x8076 ? EMUGL_A_COLOR : W(0) == 0x8B9C ? EMUGL_A_POINTSIZE :
                W(0) == 0x8078 ? EMUGL_A_TEXCOORD + (int)c->client_unit : -1;

        if (i >= 0) {
            c->attr[i].enabled = (ta == EMUGL_TA_ENABLE_CLIENT_STATE);
            attr_update_mask(c, i);
        }
        break;
    }
    case EMUGL_TA_CLIENT_ACTIVE_TEX:
        c->client_unit = (W(0) - 0x84C0) % EMUGL_UNITS;
        break;
    case EMUGL_TA_ENABLE_VAA:
    case EMUGL_TA_DISABLE_VAA:
        if (W(0) < EMUGL_GENERIC) {
            c->attr[W(0)].enabled = (ta == EMUGL_TA_ENABLE_VAA);
            attr_update_mask(c, W(0));
        }
        break;
    case EMUGL_TA_ENABLE:
        if (W(0) == 0x0C11) {               /* GL_SCISSOR_TEST */
            c->scissor_enabled = true;
        }
        break;
    case EMUGL_TA_DISABLE:
        if (W(0) == 0x0C11) {
            c->scissor_enabled = false;
        }
        break;
    case EMUGL_TA_MARK_DRAWN:
        mark_drawn(c);
        break;
    case EMUGL_TA_FLUSH:
        flush_share(c);
        break;
    }
}

/* ------------------------------------------------------------------ */
/* Hypercall entry points                                             */

static EGLContext share_ctx(EmuglShare *sh);

static bool tex_level(EmuglCall *call, EmuglCtx *c, uint8_t sp)
{
    GLenum pname = call->w[1];
    GLint v;
    GLuint tex;

    if (c->api != 4 || (pname != 0x813C && pname != 0x813D)) {
        return false;
    }
    if (sp & 1) {                           /* iv, fv, xv: a pointer */
        uint32_t w = 0;

        arm_guest_read(call->env, call->w[2], &w, 4, call->ra);
        v = (sp & 2) ? (GLint)emugl_f(w) : (GLint)w;
    } else {
        v = (sp & 2) ? (GLint)emugl_f(call->w[2]) : (GLint)call->w[2];
    }
    tex = c->tex2d[c->active_unit];
    if (call->w[0] != 0x0DE1 || !tex) {
        return true;            /* cube maps, the default texture: ignored */
    }
    if (!c->share->aux) {
        static const EGLint attr[] = { 0x3098, 3, 0x3038 };
        EGLContext e = p_eglCreateContext(egl_dpy, egl_cfg,
                                          share_ctx(c->share), attr);

        if (!e) {
            error_report_once("emugl: no ES 3 context to set texture "
                              "levels for ES 1.1");
            return true;
        }
        c->share->aux = g_new0(EmuglCtx, 1);
        c->share->aux->egl = e;
    }
    make_current(c->share->aux);
    p_glBindTexture(0x0DE1, tex);
    p_glTexParameteri(0x0DE1, pname, v);
    p_glBindTexture(0x0DE1, 0);
    make_current(c);
    if (emugl_debug) {
        fprintf(stderr, "emugl: texture %u: %s level %d (ES 1.1, via ES 3)\n",
                tex, pname == 0x813D ? "max" : "base", v);
    }
    return true;
}

static uint32_t gl_call(CPUARMState *env, const uint32_t *a, uintptr_t ra,
                        uint32_t *fault)
{
    EmuglCall call = { .env = env, .ra = ra, .fault = fault, .slot = a[0] };
    uint32_t rend = a[1];
    EmuglCtx *c = rend < EMUGL_MAX_CTX ? ctxs[rend] : NULL;
    const EmuglSlotMeta *m;

    if (unlikely(call.slot >= EMUGL_NSLOTS || !c)) {
        return 0;
    }
    m = &slot_meta[call.slot];
    if (unlikely(m->special == EMUGL_SPECIAL_FENCE)) {
        if (call.slot == 463) {                 /* glGenFencesAPPLE(n, ids) */
            uint32_t i, n = MIN(a[2], 256);

            if (!gcheck(&call, a[3], n * 4)) {
                return 0;
            }
            for (i = 0; i < n; i++) {
                uint32_t id = i + 1;
                gwrite(&call, a[3] + 4 * i, &id, 4);
            }
        }
        return call.slot == 466 || call.slot == 467 || call.slot == 469;
    }
    call.w[0] = a[2];
    call.w[1] = a[3];
    call.w[2] = a[4];
    if (m->nwords > 3) {
        arm_guest_read(env, a[5], &call.w[3], (m->nwords - 3) * 4, ra);
    }
    make_current(c);
    if (unlikely(!emugl_slots[call.slot].name ||
                 (!fn_of[call.slot] && m->special != EMUGL_SPECIAL_PROG_UNIFORM))) {
        if (!test_and_set_bit(call.slot, logged_slots)) {
            const char *name = emugl_slots[call.slot].name;
            warn_report("emugl: slot %u (%s) not available", call.slot,
                        name ? name : "?");
        }
        return 0;
    }
    if (unlikely(emugl_debug >= 2)) {
        fprintf(stderr, "emugl: %s(%#x, %#x, %#x, %#x)\n",
                emugl_slots[call.slot].name,
                call.w[0], call.w[1], call.w[2], call.w[3]);
    }
    if (unlikely(m->special)) {
        switch (m->special) {
        case EMUGL_SPECIAL_TEX_PARAM:
            if (tex_level(&call, c, m->special_param)) {
                return 0;
            }
            if ((m->special_param & 4) && call.w[1] == 0x28FF) {
                return 0;
            }
            break;
        case EMUGL_SPECIAL_PROG_UNIFORM: {
            uint32_t t = m->prog_uniform_slot;
            const EmuglSlotMeta *tm;
            EmuglCall sub;
            GLint prev = 0;

            if (!t) {
                return 0;
            }
            tm = &slot_meta[t];
            sub = call;
            sub.slot = t;
            memmove(sub.w, call.w + 1, sizeof(sub.w) - sizeof(sub.w[0]));
            p_glGetIntegerv(0x8B8D, &prev);         /* CURRENT_PROGRAM */
            p_glUseProgram(call.w[0]);
            if (tm->is_scalar) {
                emugl_call_scalar(c, t, fn_of[t], sub.w, &sub.ret);
            } else {
                call_manual(&sub, c, tm);
            }
            p_glUseProgram(prev);
            return 0;
        }
        case EMUGL_SPECIAL_DELETE_PROGRAM:
            if (p_glIsShader(call.w[0])) {
                p_glDeleteShader(call.w[0]);
            } else {
                p_glDeleteProgram(call.w[0]);
            }
            return 0;
        case EMUGL_SPECIAL_PIXEL_STOREI:
            switch (call.w[0]) {
            case 0x0CF5:                    /* UNPACK_ALIGNMENT: applied by us */
                c->unpack_align = call.w[1] ? call.w[1] : 4;
                return 0;
            case 0x8A16:                    /* UNPACK_ROW_BYTES_APPLE */
                c->unpack_row_bytes = call.w[1];
                return 0;
            case 0x85B2:                    /* UNPACK_CLIENT_STORAGE_APPLE */
            case 0x8A15:                    /* PACK_ROW_BYTES_APPLE */
                return 0;
            }
            break;
        }
    }
    if (unlikely(m->track_before == EMUGL_TB_DRAW_ARRAYS)) {
        refresh_bound(c);
        stream_arrays(&call, c, call.w[1], call.w[2]);
    }
    if (m->is_scalar) {
        if (unlikely(!emugl_call_scalar(c, call.slot, fn_of[call.slot],
                                        call.w, &call.ret))) {
            if (!test_and_set_bit(call.slot, logged_slots)) {
                warn_report("emugl: %s not implemented", emugl_slots[call.slot].name);
            }
            return 0;
        }
    } else if (unlikely(!call_manual(&call, c, m))) {
        if (!test_and_set_bit(call.slot, logged_slots)) {
            warn_report("emugl: %s not implemented", emugl_slots[call.slot].name);
        }
        return 0;
    }
    if (unlikely(*fault)) {
        return 0;                       /* repeated once the page is writable */
    }
    if (m->track_after) {
        track_after(&call, c, m->track_after);
    }
    if (unlikely(emugl_debug >= 3)) {
        GLenum err = p_glGetError();

        if (err) {
            fprintf(stderr, "emugl: %s -> GL error %#x\n",
                    emugl_slots[call.slot].name, err);
        }
    }
    return call.ret;
}

/* a live context of @sh to share objects with (the first may be gone) */
static EGLContext share_ctx(EmuglShare *sh)
{
    for (int i = 1; i < EMUGL_MAX_CTX; i++) {
        if (ctxs[i] && ctxs[i]->share == sh) {
            return ctxs[i]->egl;
        }
    }
    return sh->disp ? sh->disp : sh->first;
}

static uint32_t gl_create(uint32_t api, uint32_t share_key)
{
    EmuglShare *sh = NULL;
    EGLint attr[] = { 0x3098, api == 4 ? 1 : 2, 0x3038 };
    EmuglCtx *c;
    int i, id;

    for (i = 0; i < EMUGL_MAX_CTX && share_key; i++) {
        if (shares[i] && shares[i]->key == share_key) {
            sh = shares[i];
            break;
        }
    }
    for (id = 1; id < EMUGL_MAX_CTX && ctxs[id]; id++) {
    }
    if (id >= EMUGL_MAX_CTX) {
        return 0;
    }
    c = g_new0(EmuglCtx, 1);
    c->id = id;
    c->api = api;
    c->unpack_align = 4;
    c->in_ctx_blit = -1;
    c->egl = p_eglCreateContext(egl_dpy, egl_cfg, sh ? share_ctx(sh) : NULL,
                                attr);
    if (!c->egl) {
        g_free(c);
        return 0;
    }
    if (!sh) {
        sh = g_new0(EmuglShare, 1);
        sh->key = share_key;
        sh->first = c->egl;
        for (i = 0; i < EMUGL_MAX_CTX && shares[i]; i++) {
        }
        if (i < EMUGL_MAX_CTX) {
            shares[i] = sh;
        }
    }
    c->share = sh;
    qemu_mutex_lock(&emugl_lock);
    ctxs[id] = c;
    qemu_mutex_unlock(&emugl_lock);
    info_report("emugl: context %d (ES%d, share %#x)", id, api == 4 ? 1 : 2,
                share_key);
    return id;
}

static void gl_destroy(uint32_t rend)
{
    EmuglCtx *c = rend < EMUGL_MAX_CTX ? ctxs[rend] : NULL;

    if (!c) {
        return;
    }
    if (zerocopy > 0) {
        view_image_drop(c);
        image_drop_ctx(c->id);
    }
    if (cur == c) {
        make_current(NULL);
    }
    qemu_mutex_lock(&emugl_lock);
    ctxs[rend] = NULL;
    qemu_mutex_unlock(&emugl_lock);
    p_eglDestroyContext(egl_dpy, c->egl);
    if (c->view) {
        g_free(c->view->pages);
        g_free(c->view);
    }
    if (c->vaos) {
        g_hash_table_destroy(c->vaos);
    }
    g_free(c->scratch);
    g_free(c->vbuf_scratch);
    g_free(c);
}

/*
 * Reusable vCPU-thread scratch buffer for page walks: probe_access_full()
 * longjmps on a guest demand-page fault, so using a static buffer prevents
 * leaking a fresh allocation on every fault.
 */
static ram_addr_t *walk_buf;
static uint32_t walk_cap;

static const ram_addr_t *map_pages_scratch(CPUARMState *env, uint32_t base,
                                           uint32_t len, uintptr_t ra,
                                           uint32_t *n)
{
    uint32_t first = base & 0xfff, npages = (first + len + 4095) / 4096, i = 0;
    int mmu_idx;
    ram_addr_t ram;
    uint64_t size;

    if (unlikely(npages > walk_cap)) {
        uint32_t ncap = MAX(npages, 1024u);

        walk_buf = g_renew(ram_addr_t, walk_buf, ncap);
        walk_cap = ncap;
    }
    if (emugl_walk_pages_v7(env, base & ~0xfffu, npages, walk_buf, &i,
                            false, 0)) {
        *n = npages;
        return walk_buf;
    }

    mmu_idx = cpu_mmu_index(env_cpu(env), false);
    ram = memory_region_get_ram_addr(emugl_ram);
    size = memory_region_size(emugl_ram);
    for (; i < npages; i++) {
        uint32_t va = (base & ~0xfffu) + i * 4096;
        CPUTLBEntryFull *full;
        hwaddr pa;
        void *host;

        probe_access_full(env, va, 1, MMU_DATA_LOAD, mmu_idx, false, &host,
                          &full, ra);
        pa = full->phys_addr & ~(hwaddr)0xfff;
        if (!host || pa < emugl_ram_base || pa - emugl_ram_base >= size) {
            break;
        }
        walk_buf[i] = ram + (pa - emugl_ram_base);
    }
    *n = i;
    return walk_buf;
}

static void surf_set_pages(EmuglSurf *s, const ram_addr_t *src, uint32_t npages)
{
    if (npages > s->pages_cap) {
        g_free(s->pages);
        s->pages = g_new(ram_addr_t, npages);
        s->pages_cap = npages;
    }
    if (npages) {
        memcpy(s->pages, src, npages * sizeof(ram_addr_t));
    }
    s->npages = npages;
}

/* texImageIOSurface: bind a guest IOSurface to the current texture */
static uint32_t gl_surface(CPUARMState *env, const uint32_t *a, uintptr_t ra)
{
    EmuglCtx *c = a[0] < EMUGL_MAX_CTX ? ctxs[a[0]] : NULL;
    uint32_t base = a[2], stride = a[3] & 0xffff, w = a[4] & 0xffff, h = a[4] >> 16;
    uint32_t alloc_pages = a[3] >> 16;  /* pages the memory covers, or 0 */
    uint32_t fourcc = a[5], first = base & 0xfff, npages, len;
    const ram_addr_t *pages;
    EmuglSurf *s;
    GLint tex = 0;

    if (!c || !base || !w || !h) {
        return 1;
    }
    len = stride * h;
    if (alloc_pages && len > alloc_pages * 4096 - first) {
        len = alloc_pages * 4096 - first;   /* smaller than rows x height */
        if (emugl_debug) {
            fprintf(stderr, "emugl: IOSurface %ux%u at %#x: memory ends %u "
                    "bytes before rows x height\n", w, h, base,
                    stride * h - len);
        }
    }
    pages = map_pages_scratch(env, base, len, ra, &npages);
    make_current(c);
    p_glGetIntegerv(0x8069, &tex);          /* TEXTURE_BINDING_2D */
    if (!tex) {
        return 1;
    }
    qemu_mutex_lock(&emugl_lock);
    s = surf_find(c->share, tex);
    if (!s) {
        s = g_new0(EmuglSurf, 1);
        s->share = c->share;
        s->tex = tex;
        s->next = surfs;
        surfs = s;
        if (tex < EMUGL_TEX_FAST) {
            c->share->surf_by_tex[tex] = s;
        }
    } else if (disp_last_surf == s) {
        disp_last_surf = NULL;
    }
    surf_set_pages(s, pages, npages);
    s->w = w;
    s->h = h;
    s->stride = stride;
    s->fourcc = fourcc ? fourcc : 0x42475241;
    s->first_off = first;
    s->va = base;
    s->space = emugl_space(env);
    s->synced = s->queued = qatomic_read(&s->drawn);
    s->scanout = false;
    s->guest_stale = false;
    s->image = NULL;
    for (int k = 1; k < EMUGL_MAX_CTX; k++) {
        EmuglCtx *ck = ctxs[k];

        if (ck && ck->share == c->share) {
            if (ck->draw_fbo) {
                ck->draw_surf = fbo_color_surf_lookup(ck->share, ck->draw_fbo);
            }
            for (uint32_t u = 0; u < EMUGL_UNITS; u++) {
                if (ck->tex2d[u] == (GLuint)tex) {
                    ck->surf_units_mask |= 1u << u;
                }
            }
        }
    }
    qemu_mutex_unlock(&emugl_lock);
    if (a[1] != 0x0DE1 || !surf_link(s)) {
        surf_upload(s, a[1]);
    }
    physical_memory_test_and_clear_dirty_pages(s->pages, s->npages,
                                               DIRTY_MEMORY_VGA);
    if (emugl_debug && npages) {
        fprintf(stderr, "emugl: texture %u <- IOSurface %ux%u %.4s at %#x stride %u pa %#"
                PRIx64 "\n", s->tex, w, h, (char *)&s->fourcc, base, stride,
                (uint64_t)(s->pages[0] - memory_region_get_ram_addr(emugl_ram) +
                           emugl_ram_base));
    }
    return 0;
}

/*
 * EAGL drawables (CAEAGLLayer): the app renders into a renderbuffer whose
 * storage, on the phone, is an IOSurface that Core Animation then shows.
 * Here the renderbuffer is the host's, and presenting copies it into the
 * IOSurface in guest memory, marked written so the render server (another
 * process, another share group) uploads it.
 *
 * VIEW: a0 rend, a1 base, a2 stride, a3 width | height << 16, a4 fourcc,
 * a5 1 to take the renderbuffer bound now (else keep the view's).
 */
static uint32_t gl_view(CPUARMState *env, const uint32_t *a, uintptr_t ra)
{
    EmuglCtx *c = a[0] < EMUGL_MAX_CTX ? ctxs[a[0]] : NULL;
    uint32_t w = a[3] & 0xffff, h = a[3] >> 16, npages;
    const ram_addr_t *pages;
    EmuglSurf *v;
    GLint rb = 0;

    if (!c || !a[1] || !w || !h) {
        return 1;
    }
    pages = map_pages_scratch(env, a[1], a[2] * h, ra, &npages);
    make_current(c);
    v = c->view;
    if (!v) {
        v = c->view = g_new0(EmuglSurf, 1);
        v->share = c->share;
    }
    if (a[5] || !v->rb) {
        /*
         * renderbufferStorage:fromDrawable: always (re)specifies the bound
         * renderbuffer's storage, even one with the same name as before:
         * apps delete theirs and make another on layout changes, and GL
         * hands back the freed name (Minecraft then got a 0x0 one).
         */
        p_glGetIntegerv(0x8CA7, &rb);           /* RENDERBUFFER_BINDING */
        if (rb) {
            v->rb = rb;
            v->w = v->h = 0;                    /* give it storage */
        }
    }
    if (!v->rb) {
        return 1;
    }
    if ((v->w != w || v->h != h || v->fourcc != a[4]) &&
        !view_storage(c, v->rb, w, h)) {
        p_glGetIntegerv(0x8CA7, &rb);
        p_glBindRenderbuffer(0x8D41, v->rb);
        p_glRenderbufferStorage(0x8D41, a[4] == 0x4c353635 ? 0x8D62 : 0x8058,
                                w, h);          /* RGB565 : RGBA8 */
        p_glBindRenderbuffer(0x8D41, rb);
    }
    surf_set_pages(v, pages, npages);
    v->w = w;
    v->h = h;
    v->stride = a[2];
    v->fourcc = a[4] ? a[4] : 0x42475241;
    v->first_off = a[1] & 0xfff;
    if (emugl_debug) {
        fprintf(stderr, "emugl: context %u view: renderbuffer %u, %ux%u at %#x\n",
                c->id, v->rb, w, h, a[1]);
    }
    return 0;
}

static uint32_t gl_present(uint32_t rend, bool stash)
{
    EmuglCtx *c = rend < EMUGL_MAX_CTX ? ctxs[rend] : NULL;
    EmuglSurf *v = c ? c->view : NULL;
    uint32_t i;

    if (!v || !v->rb || !v->npages) {
        return 1;
    }
    if (!stash) {
        c->stashed = false;             /* a newer frame supersedes it */
    }
    if (view_present_shared(c, v, stash)) {
        return 0;
    }
    if (stash) {
        return 1;                       /* nothing kept for it: not shown */
    }
    make_current(c);
    qatomic_inc(&v->drawn);
    surf_writeback(v, &c->read_fbo, v->drawn);
    for (i = 0; i < v->npages; i++) {          /* for the render server */
        physical_memory_set_dirty_range(v->pages[i], 4096,
                                        1 << DIRTY_MEMORY_VGA);
    }
    return 0;
}

/* Ensure @sh's display-thread EGL context is current (emugl_lock held). */
static bool disp_make_current(EmuglShare *sh)
{
    if (!sh->disp) {
        EGLint attr[] = { 0x3098, 2, 0x3038 };

        sh->disp = p_eglCreateContext(egl_dpy, egl_cfg, share_ctx(sh), attr);
        if (!sh->disp) {
            return false;
        }
    }
    if (disp_cur != sh) {
        p_eglMakeCurrent(egl_dpy, egl_pbuf_disp, egl_pbuf_disp, sh->disp);
        disp_cur = sh;
    }
    return true;
}

static void disp_copy_pixels(void *dst_data, int dst_stride, const void *src_px,
                             int w, int h, int rotation)
{
    if (rotation == 0) {
        if (dst_stride == w * 4) {
            memcpy(dst_data, src_px, (size_t)w * h * 4);
        } else {
            const uint8_t *src = src_px;
            uint8_t *dst = dst_data;

            for (int y = 0; y < h; y++) {
                memcpy(dst + (size_t)y * dst_stride, src + (size_t)y * w * 4,
                       (size_t)w * 4);
            }
        }
        return;
    }

    const uint32_t *spx = src_px;
    uint32_t *dpx = dst_data;
    int dstride = dst_stride / 4;

    if (rotation == 1) {            /* clockwise: (x, y) -> (h - 1 - y, x) */
#if defined(__aarch64__)
        if ((w & 3) == 0 && (h & 3) == 0) {
            for (int by = 0; by < h; by += 4) {
                uint32_t *dcol_base = dpx + (h - 4 - by);
                for (int bx = 0; bx < w; bx += 4) {
                    /* Reverse row order: r0=y+3 -> col0(h-4-by), r3=y -> col3(h-1-by) */
                    uint32x4_t r0 = vld1q_u32(spx + (by + 3) * w + bx);
                    uint32x4_t r1 = vld1q_u32(spx + (by + 2) * w + bx);
                    uint32x4_t r2 = vld1q_u32(spx + (by + 1) * w + bx);
                    uint32x4_t r3 = vld1q_u32(spx + (by + 0) * w + bx);
                    uint32x4_t t0 = vtrn1q_u32(r0, r1);
                    uint32x4_t t1 = vtrn2q_u32(r0, r1);
                    uint32x4_t t2 = vtrn1q_u32(r2, r3);
                    uint32x4_t t3 = vtrn2q_u32(r2, r3);
                    uint32x4_t o0 = vreinterpretq_u32_u64(vtrn1q_u64(
                        vreinterpretq_u64_u32(t0), vreinterpretq_u64_u32(t2)));
                    uint32x4_t o1 = vreinterpretq_u32_u64(vtrn1q_u64(
                        vreinterpretq_u64_u32(t1), vreinterpretq_u64_u32(t3)));
                    uint32x4_t o2 = vreinterpretq_u32_u64(vtrn2q_u64(
                        vreinterpretq_u64_u32(t0), vreinterpretq_u64_u32(t2)));
                    uint32x4_t o3 = vreinterpretq_u32_u64(vtrn2q_u64(
                        vreinterpretq_u64_u32(t1), vreinterpretq_u64_u32(t3)));
                    vst1q_u32(dcol_base + (bx + 0) * dstride, o0);
                    vst1q_u32(dcol_base + (bx + 1) * dstride, o1);
                    vst1q_u32(dcol_base + (bx + 2) * dstride, o2);
                    vst1q_u32(dcol_base + (bx + 3) * dstride, o3);
                }
            }
            return;
        }
#endif
        for (int by = 0; by < h; by += 16) {
            int yend = MIN(by + 16, h);
            for (int bx = 0; bx < w; bx += 16) {
                int xend = MIN(bx + 16, w);
                for (int y = by; y < yend; y++) {
                    const uint32_t *srow = spx + y * w;
                    uint32_t *dcol = dpx + (h - 1 - y);
                    for (int x = bx; x < xend; x++) {
                        dcol[x * dstride] = srow[x];
                    }
                }
            }
        }
    } else {                        /* anticlockwise (3): (x, y) -> (y, w - 1 - x) */
#if defined(__aarch64__)
        if ((w & 3) == 0 && (h & 3) == 0) {
            for (int by = 0; by < h; by += 4) {
                uint32_t *dcol_base = dpx + by;
                for (int bx = 0; bx < w; bx += 4) {
                    uint32x4_t r0 = vld1q_u32(spx + (by + 0) * w + bx);
                    uint32x4_t r1 = vld1q_u32(spx + (by + 1) * w + bx);
                    uint32x4_t r2 = vld1q_u32(spx + (by + 2) * w + bx);
                    uint32x4_t r3 = vld1q_u32(spx + (by + 3) * w + bx);
                    uint32x4_t t0 = vtrn1q_u32(r0, r1);
                    uint32x4_t t1 = vtrn2q_u32(r0, r1);
                    uint32x4_t t2 = vtrn1q_u32(r2, r3);
                    uint32x4_t t3 = vtrn2q_u32(r2, r3);
                    uint32x4_t o0 = vreinterpretq_u32_u64(vtrn1q_u64(
                        vreinterpretq_u64_u32(t0), vreinterpretq_u64_u32(t2)));
                    uint32x4_t o1 = vreinterpretq_u32_u64(vtrn1q_u64(
                        vreinterpretq_u64_u32(t1), vreinterpretq_u64_u32(t3)));
                    uint32x4_t o2 = vreinterpretq_u32_u64(vtrn2q_u64(
                        vreinterpretq_u64_u32(t0), vreinterpretq_u64_u32(t2)));
                    uint32x4_t o3 = vreinterpretq_u32_u64(vtrn2q_u64(
                        vreinterpretq_u64_u32(t1), vreinterpretq_u64_u32(t3)));
                    vst1q_u32(dcol_base + (w - 1 - (bx + 0)) * dstride, o0);
                    vst1q_u32(dcol_base + (w - 1 - (bx + 1)) * dstride, o1);
                    vst1q_u32(dcol_base + (w - 1 - (bx + 2)) * dstride, o2);
                    vst1q_u32(dcol_base + (w - 1 - (bx + 3)) * dstride, o3);
                }
            }
            return;
        }
#endif
        for (int by = 0; by < h; by += 16) {
            int yend = MIN(by + 16, h);
            for (int bx = 0; bx < w; bx += 16) {
                int xend = MIN(bx + 16, w);
                for (int y = by; y < yend; y++) {
                    const uint32_t *srow = spx + y * w;
                    uint32_t *dcol = dpx + y;
                    for (int x = bx; x < xend; x++) {
                        dcol[(w - 1 - x) * dstride] = srow[x];
                    }
                }
            }
        }
    }
}

/*
 * Direct PBO -> DisplaySurface scanout for single-layer GPU surfaces.
 * Avoids the 2.45 MB surf_write to guest RAM + 1200 DART walks + 4 extra
 * row copies, and returns *updated = false in O(1) when the display already
 * shows this exact frame.
 */
bool emugl_display_present(hwaddr pa, const void *ds_token, void *dst_data,
                           int dst_stride, int rotation, int lw, int lh,
                           uint32_t clcd_stride, bool *updated)
{
    ram_addr_t ra;
    EmuglSurf *s;

    *updated = false;
    if (!emugl_ram || pa < emugl_ram_base ||
        pa - emugl_ram_base >= memory_region_size(emugl_ram)) {
        return false;
    }
    ra = memory_region_get_ram_addr(emugl_ram) + (pa - emugl_ram_base);
    qemu_mutex_lock(&emugl_lock);
    for (s = surfs; s; s = s->next) {
        if (!s->npages || s->pages[0] != ra || s->first_off) {
            continue;
        }
        s->scanout = true;
        if (s->w != (uint32_t)lw || s->h != (uint32_t)lh ||
            surf_bpp(s->fourcc) != 4 ||
            (clcd_stride ? clcd_stride : (uint32_t)lw * 4) != s->stride) {
            disp_last_surf = NULL;
            qemu_mutex_unlock(&emugl_lock);
            return false;
        }
        if (s->fence && s->queued != s->synced) {
            GLenum wait;

            if (!disp_make_current(s->share)) {
                disp_last_surf = NULL;
                qemu_mutex_unlock(&emugl_lock);
                return false;
            }
            wait = p_glClientWaitSync(s->fence, 0, 8000000);
            if (unlikely(emugl_debug)) {
                static unsigned ok, late;
                static int64_t since;
                int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);

                if (wait == 0x911A || wait == 0x911C) {
                    ok++;
                } else {
                    late++;
                }
                if (now - since >= 1000) {
                    fprintf(stderr, "emugl: display readbacks %u, not ready %u\n",
                            ok, late);
                    ok = late = 0;
                    since = now;
                }
            }
            if (wait == 0x911A || wait == 0x911C) {
                void *px;

                p_glBindBuffer(0x88EB, s->pbo);
                px = p_glMapBufferRange(0x88EB, 0, s->w * s->h * 4, 0x0001);
                if (px) {
                    disp_copy_pixels(dst_data, dst_stride, px, lw, lh, rotation);
                    p_glUnmapBuffer(0x88EB);
                    s->synced = s->queued;
                    s->guest_stale = true;
                    disp_last_surf = s;
                    disp_last_ds = ds_token;
                    disp_last_synced = s->synced;
                    disp_last_rotation = rotation;
                    *updated = true;
                }
                p_glBindBuffer(0x88EB, 0);
                qemu_mutex_unlock(&emugl_lock);
                return *updated;
            }
            /* Fence timed out: keep previous frame on screen instead of flashing RAM */
            if (disp_last_surf && disp_last_ds == ds_token &&
                disp_last_rotation == rotation) {
                qemu_mutex_unlock(&emugl_lock);
                return true;
            }
            disp_last_surf = NULL;
            qemu_mutex_unlock(&emugl_lock);
            return false;
        }
        /* No new GPU frame queued: skip completely if display already shows it */
        if (disp_last_surf == s && disp_last_ds == ds_token &&
            disp_last_synced == s->synced && disp_last_rotation == rotation) {
            qemu_mutex_unlock(&emugl_lock);
            return true;
        }
        /* Surface already synced in PBO (e.g. rotated or swapped back): copy directly */
        if (s->pbo && s->synced > 0 && disp_make_current(s->share)) {
            void *px;

            p_glBindBuffer(0x88EB, s->pbo);
            px = p_glMapBufferRange(0x88EB, 0, s->w * s->h * 4, 0x0001);
            if (px) {
                disp_copy_pixels(dst_data, dst_stride, px, lw, lh, rotation);
                p_glUnmapBuffer(0x88EB);
                disp_last_surf = s;
                disp_last_ds = ds_token;
                disp_last_synced = s->synced;
                disp_last_rotation = rotation;
                *updated = true;
            }
            p_glBindBuffer(0x88EB, 0);
            qemu_mutex_unlock(&emugl_lock);
            return *updated;
        }
        disp_last_surf = NULL;
        qemu_mutex_unlock(&emugl_lock);
        return false;
    }
    disp_last_surf = NULL;
    qemu_mutex_unlock(&emugl_lock);
    return false;
}

/*
 * The display is about to scan out guest memory at @pa: if that is a surface
 * the GPU drew since, read it back first. Called on the main loop thread,
 * with a context of its own in the surface's share group, so the vCPU goes
 * on running meanwhile. From then on the surface is left to the display.
 */
void emugl_display_sync(hwaddr pa)
{
    ram_addr_t ra;
    EmuglSurf *s;

    if (!emugl_ram || pa < emugl_ram_base ||
        pa - emugl_ram_base >= memory_region_size(emugl_ram)) {
        return;
    }
    ra = memory_region_get_ram_addr(emugl_ram) + (pa - emugl_ram_base);
    qemu_mutex_lock(&emugl_lock);
    disp_last_surf = NULL;
    for (s = surfs; s; s = s->next) {
        if (!s->npages || s->pages[0] != ra || s->first_off) {
            continue;
        }
        s->scanout = true;
        if (s->fence && s->queued != s->synced) {
            GLenum wait;

            if (!disp_make_current(s->share)) {
                break;
            }
            /* submitted work only: this can't wait on the vCPU */
            wait = p_glClientWaitSync(s->fence, 0, 8000000);
            if (wait == 0x911A || wait == 0x911C) {     /* signalled */
                void *px;

                p_glBindBuffer(0x88EB, s->pbo);
                px = p_glMapBufferRange(0x88EB, 0, s->w * s->h * 4, 0x0001);
                if (px) {
                    surf_write(s, px);
                    p_glUnmapBuffer(0x88EB);
                    s->synced = s->queued;
                    s->guest_stale = false;
                }
                p_glBindBuffer(0x88EB, 0);
            }
        } else if (s->guest_stale && s->pbo && disp_make_current(s->share)) {
            void *px;

            p_glBindBuffer(0x88EB, s->pbo);
            px = p_glMapBufferRange(0x88EB, 0, s->w * s->h * 4, 0x0001);
            if (px) {
                surf_write(s, px);
                p_glUnmapBuffer(0x88EB);
                s->guest_stale = false;
            }
            p_glBindBuffer(0x88EB, 0);
        }
        break;
    }
    qemu_mutex_unlock(&emugl_lock);
}

/*
 * PACE_TRACE: where each frame's time goes. GL time per context and flush
 * time accumulate here; the display prints them at each vblank
 * (emugl_pace_line), with flushes and presents as they happen.
 */
static int64_t pace_gl_us[EMUGL_MAX_CTX];
static int64_t pace_flush_us;

bool emugl_pace(void)
{
    return emugl_pace_on;
}

void emugl_pace_line(char *buf, size_t n)
{
    size_t len = snprintf(buf, n, "fl %" PRId64, pace_flush_us);

    pace_flush_us = 0;
    for (int i = 0; i < EMUGL_MAX_CTX && len < n; i++) {
        if (pace_gl_us[i]) {
            len += snprintf(buf + len, n - len, " c%d:%" PRId64, i, pace_gl_us[i]);
            pace_gl_us[i] = 0;
        }
    }
}

static uint32_t emugl_hypercall_op(CPUARMState *env, uint32_t op, const uint32_t *a,
                                   uintptr_t ra, uint32_t *fault);

uint32_t emugl_call_fast(CPUARMState *env, uint32_t slot, uintptr_t ra,
                         uint32_t *fault)
{
    uint32_t a[6] = {
        slot, env->regs[0], env->regs[1], env->regs[2], env->regs[3],
        env->regs[13],
    };

    emugl_env = env;
    if (unlikely(emugl_pace_on)) {
        int64_t t0 = g_get_monotonic_time();
        uint32_t r = gl_call(env, a, ra, fault);

        if (a[1] < EMUGL_MAX_CTX) {
            pace_gl_us[a[1]] += g_get_monotonic_time() - t0;
        }
        return r;
    }
    return gl_call(env, a, ra, fault);
}

uint32_t emugl_hypercall(CPUARMState *env, uint32_t op, const uint32_t *a,
                         uintptr_t ra, uint32_t *fault)
{
    int64_t t0;
    uint32_t r;

    if (likely(!emugl_pace_on)) {
        return emugl_hypercall_op(env, op, a, ra, fault);
    }
    t0 = g_get_monotonic_time();
    r = emugl_hypercall_op(env, op, a, ra, fault);
    if (op == EMUGL_OP_FLUSH) {
        pace_flush_us += g_get_monotonic_time() - t0;
        fprintf(stderr, "pace %" PRId64 " flush %" PRId64 "\n", t0,
                g_get_monotonic_time() - t0);
    } else if (op == EMUGL_OP_PRESENT || op == EMUGL_OP_STASH) {
        fprintf(stderr, "pace %" PRId64 " %s c%u %" PRId64 "%s\n", t0,
                op == EMUGL_OP_STASH ? "stash" : a[1] ? "deliver" : "present",
                a[0], g_get_monotonic_time() - t0, r ? " (failed)" : "");
    } else if (a[1] < EMUGL_MAX_CTX && (op == EMUGL_OP_CALL)) {
        pace_gl_us[a[1]] += g_get_monotonic_time() - t0;
    }
    return r;
}

static uint32_t emugl_hypercall_op(CPUARMState *env, uint32_t op, const uint32_t *a,
                                   uintptr_t ra, uint32_t *fault)
{
    emugl_env = env;
    switch (op) {
    case EMUGL_OP_CALL:
        return gl_call(env, a, ra, fault);
    case EMUGL_OP_CREATE:
        return gl_create(a[0], a[1]);
    case EMUGL_OP_DESTROY:
        gl_destroy(a[0]);
        return 0;
    case EMUGL_OP_SURFACE:
        return gl_surface(env, a, ra);
    case EMUGL_OP_INVERT:
        return 0;
    case EMUGL_OP_VIEW:
        return gl_view(env, a, ra);
    case EMUGL_OP_PRESENT:
        return gl_present(a[0], a[1] != 0);
    case EMUGL_OP_STASH: {
        EmuglCtx *c = a[0] < EMUGL_MAX_CTX ? ctxs[a[0]] : NULL;

        return c && view_stash(c) ? 0 : 1;
    }
    case EMUGL_OP_FLUSH: {      /* a swap: drawn surfaces to memory */
        for (int i = 1; i < EMUGL_MAX_CTX; i++) {
            if (ctxs[i] && ctxs[i]->unflushed) {
                flush_share(ctxs[i]);
            }
        }
        /* Leave flushed context current lazily until next GL call switches. */
        return 0;
    }
    }
    return ~0u;
}
