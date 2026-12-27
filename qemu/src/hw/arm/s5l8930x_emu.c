/*
 * Paravirtual services for guest helpers (the "mcr p15, 3, Rt, c15, c15, 0"
 * channel in target/arm/tcg/hypercall.c). Rt points at a request block:
 *
 *     struct { uint32_t op, a[6], ret, fault; }   (36 bytes, little endian)
 *
 * op has bit 31 set. A call that must write to guest memory that is not
 * writable yet returns early with fault = that address; the guest touches
 * it with a real store and repeats the call (see arm_guest_writable).
 *
 *   EMU_LOG        a0 = string, a1 = length: print it on QEMU's stderr
 *   EMU_QUERY      a0 = key: ret = value (EMU_Q_GL: GL forwarding enabled)
 *   EMU_FILE_SIZE  a0 = name, a1 = length: ret = size, or ~0 if absent
 *   EMU_FILE_READ  a0 = name, a1 = length, a2 = offset, a3 = buffer,
 *                  a4 = bytes: ret = bytes read, or ~0
 *                  (FILE_SIZE, FILE_READ: a5 = 1 for the inbox)
 *   EMU_INBOX_NEXT a0 = buffer, a1 = size: the oldest job in the inbox
 *                  (a *.ipa or *.cmd file) as a NUL-terminated name; ret =
 *                  its length, 0 if there is none
 *   EMU_INBOX_DONE a0 = name, a1 = length, a2 = message, a3 = length,
 *                  a4 = status: writes <name>.result ("<status> <message>")
 *                  and removes the job
 *   0x10-0x17      GL forwarding (emugl.c); 0x20-0x24 video decoding
 *                  (emuvxd.c; EMU_Q_VIDEO says it's there); 0x28 the M2
 *                  scaler's work (emuscale.c; EMU_Q_SCALE); 0x29 a camera
 *                  frame (emucam.m; EMU_Q_CAMERA); 0x2a-0x2e H.264
 *                  encoding (emuvenc.c; EMU_Q_VENC)
 *
 * Files come from one host directory (machine property "hostfs"); names
 * are plain file names, so the guest cannot reach anything else. This is
 * how guest-side libraries under development get into the guest without
 * rebuilding the system image. The inbox (machine property "inbox") is
 * where tools/ipa.sh leaves apps to install (helpers/emu-appd.c). The
 * guest side is helpers/emu.h.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "target/arm/cpu.h"
#include "hw/arm/s5l8930x.h"
#include "hw/arm/emugl.h"
#include "hw/arm/emuvxd.h"
#include "hw/arm/emuscale.h"
#include "hw/arm/emuvenc.h"
#define NEED_CPU_H_EMUCAM
#include "hw/arm/emucam.h"

enum {
    EMU_LOG = 1,
    EMU_QUERY = 2,
    EMU_FILE_SIZE = 3,
    EMU_FILE_READ = 4,
    EMU_INBOX_NEXT = 5,
    EMU_INBOX_DONE = 6,
};

enum {
    EMU_Q_VERSION = 0,
    EMU_Q_GL = 1,
    EMU_Q_GL_DEBUG = 2,         /* gl-debug level (emugl.h) */
    EMU_Q_VIDEO = 3,            /* video decoding on the host (emuvxd.c) */
    EMU_Q_PACING = 4,           /* frames presented before Core Animation has
                                   a buffer are kept, not dropped (helpers/
                                   emugl.c); EMUGL_PACING=0: off, 2: + stats */
    EMU_Q_CAMERA = 5,           /* the cameras come from the host
                                   (helpers/emucam.c); CAMERA=0: none */
    EMU_Q_SCALE = 6,            /* IOSurfaceAccelerator scaling on the host
                                   (helpers/emuscale.c); SCALE=0: off */
    EMU_Q_VENC = 7,             /* H.264 encoding on the host (helpers/
                                   emuvenc.c); VENC=0: off, VENC_DEBUG: log */
};

typedef struct {
    uint32_t op, a[6], ret, fault;
} EmuRequest;

#define EMU_OP_FLAG 0x80000000u

static char *emu_hostfs, *emu_inbox;
static bool emu_gl;
static bool emu_debug_on;
static bool emu_camera_on;

/* A guest file name (plain, no directories) as a host path under @dir. */
static char *emu_path(CPUARMState *env, const char *dir, uint32_t va,
                      uint32_t len, uintptr_t ra)
{
    char name[256];

    if (!dir || !len || len >= sizeof(name)) {
        return NULL;
    }
    arm_guest_read(env, va, name, len, ra);
    name[len] = 0;
    if (strchr(name, '/') || name[0] == '.' || strlen(name) != len) {
        return NULL;
    }
    return g_build_filename(dir, name, NULL);
}

/* The request's file: a0/a1 name, in the inbox if a5 is 1, else hostfs. */
static char *emu_file_path(CPUARMState *env, EmuRequest *q, uintptr_t ra)
{
    return emu_path(env, q->a[5] == 1 ? emu_inbox : emu_hostfs, q->a[0],
                    q->a[1], ra);
}

/* the oldest *.ipa or *.cmd in the inbox, or NULL */
static char *emu_inbox_next(void)
{
    g_autoptr(GDir) d = emu_inbox ? g_dir_open(emu_inbox, 0, NULL) : NULL;
    const char *n;
    char *best = NULL;
    int64_t best_t = INT64_MAX;

    while (d && (n = g_dir_read_name(d))) {
        g_autofree char *p = NULL;
        struct stat st;

        if (n[0] == '.' || !(g_str_has_suffix(n, ".ipa") ||
                             g_str_has_suffix(n, ".cmd"))) {
            continue;
        }
        p = g_build_filename(emu_inbox, n, NULL);
        if (stat(p, &st) == 0 && S_ISREG(st.st_mode) &&
            st.st_mtime < best_t) {
            best_t = st.st_mtime;
            g_free(best);
            best = g_strdup(n);
        }
    }
    return best;
}

static void emu_hypercall(CPUARMState *env, uint32_t arg, uintptr_t ra)
{
    EmuRequest q;
    uint32_t ret = ~0u;
    int i;

    QEMU_BUILD_BUG_ON(sizeof(EmuRequest) != 36);

    arm_guest_read(env, arg, &q, sizeof(q), ra);
    q.op = le32_to_cpu(q.op);
    if (!(q.op & EMU_OP_FLAG)) {
        return;                         /* old protocol: not supported */
    }
    q.op &= ~EMU_OP_FLAG;
    q.fault = 0;
    if (unlikely(emu_debug_on) && q.op < EMUGL_OP_CALL) {
        fprintf(stderr, "emu: op %u a %#x %#x %#x %#x %#x\n", q.op,
                q.a[0], q.a[1], q.a[2], q.a[3], q.a[4]);
    }
    for (i = 0; i < 6; i++) {
        q.a[i] = le32_to_cpu(q.a[i]);
    }

    /* Fast path: GL calls are >99% of hypercalls. */
    if (likely(emu_gl && q.op >= EMUGL_OP_CALL && q.op <= EMUGL_OP_LAST)) {
        ret = emugl_hypercall(env, q.op, q.a, ra, &q.fault);
        uint32_t tail[2] = { cpu_to_le32(ret), cpu_to_le32(q.fault) };
        arm_guest_write(env, arg + offsetof(EmuRequest, ret), tail, 8, ra);
        return;
    }

    switch (q.op) {
    case EMU_LOG: {
        uint32_t len = MIN(q.a[1], 4096);
        g_autofree char *s = g_malloc(len + 1);

        arm_guest_read(env, q.a[0], s, len, ra);
        s[len] = 0;
        fprintf(stderr, "guest: %s%s", s,
                len && s[len - 1] == '\n' ? "" : "\n");
        ret = 0;
        break;
    }
    case EMU_QUERY:
        ret = q.a[0] == EMU_Q_VERSION ? 1 :
              q.a[0] == EMU_Q_GL ? emu_gl :
              q.a[0] == EMU_Q_GL_DEBUG ? emugl_debug :
              q.a[0] == EMU_Q_VIDEO ? 1 :
              q.a[0] == EMU_Q_CAMERA ?          /* 2: and log (CAMERA_DEBUG) */
                  (g_strcmp0(getenv("CAMERA"), "0") == 0 ? 0 :
                   getenv("CAMERA_DEBUG") ? 2 : 1) :
              q.a[0] == EMU_Q_VENC ?            /* 2: and log (VENC_DEBUG) */
                  (g_strcmp0(getenv("VENC"), "0") == 0 ? 0 :
                   getenv("VENC_DEBUG") ? 2 : 1) :
              q.a[0] == EMU_Q_SCALE ?           /* 2: and log (SCALE_DEBUG) */
                  (g_strcmp0(getenv("SCALE"), "0") == 0 ? 0 :
                   getenv("SCALE_DEBUG") ? 2 : 1) :
              q.a[0] == EMU_Q_PACING ?   /* 2: and log statistics */
                  (g_strcmp0(getenv("EMUGL_PACING"), "0") == 0 ? 0 :
                   getenv("PACE_TRACE") ? 2 : 1) : 0;
        break;
    case EMU_FILE_SIZE: {
        g_autofree char *path = emu_file_path(env, &q, ra);
        struct stat st;

        if (path && stat(path, &st) == 0 && S_ISREG(st.st_mode) &&
            st.st_size < UINT32_MAX) {
            ret = st.st_size;
        }
        break;
    }
    case EMU_FILE_READ: {
        g_autofree char *path = emu_file_path(env, &q, ra);
        uint32_t len = q.a[4];
        g_autofree uint8_t *buf = NULL;
        FILE *f;

        if (!path || len > 64 * 1024 * 1024 ||
            !arm_guest_writable(env, q.a[3], len, ra, &q.fault)) {
            break;
        }
        f = fopen(path, "rb");
        if (!f) {
            break;
        }
        buf = g_malloc(len ? len : 1);
        if (fseek(f, q.a[2], SEEK_SET) == 0) {
            ret = fread(buf, 1, len, f);
            arm_guest_write(env, q.a[3], buf, ret, ra);
        }
        fclose(f);
        break;
    }
    case EMU_INBOX_NEXT: {
        g_autofree char *n = emu_inbox_next();
        uint32_t len = n ? strlen(n) : 0;

        ret = 0;
        if (!n) {
            break;
        }
        if (len + 1 > q.a[1] ||
            !arm_guest_writable(env, q.a[0], len + 1, ra, &q.fault)) {
            break;
        }
        arm_guest_write(env, q.a[0], n, len + 1, ra);
        ret = len;
        break;
    }
    case EMU_INBOX_DONE: {
        g_autofree char *path = emu_path(env, emu_inbox, q.a[0], q.a[1], ra);
        g_autofree char *msg = g_malloc0(MIN(q.a[3], 4096) + 1);
        g_autofree char *res = NULL, *text = NULL;

        if (!path) {
            break;
        }
        arm_guest_read(env, q.a[2], msg, MIN(q.a[3], 4096), ra);
        res = g_strconcat(path, ".result", NULL);
        text = g_strdup_printf("%d %s\n", (int32_t)q.a[4], msg);
        g_file_set_contents(res, text, -1, NULL);
        unlink(path);
        ret = 0;
        break;
    }
    default:
        if (q.op == EMUCAM_OP_FRAME && emu_camera_on) {
            ret = emucam_hypercall(env, q.a, ra, &q.fault);
        } else if (q.op >= EMUVENC_OP_OPEN && q.op <= EMUVENC_OP_LAST) {
            ret = emuvenc_hypercall(env, q.op, q.a, ra, &q.fault);
        } else if (q.op == EMUSCALE_OP) {
            ret = emuscale_hypercall(env, q.a, ra, &q.fault);
        } else if (q.op >= EMUVXD_OP_OPEN && q.op <= EMUVXD_OP_LAST) {
            ret = emuvxd_hypercall(env, q.op, q.a, ra, &q.fault);
        }
        break;
    }
    {
        uint32_t tail[2] = { cpu_to_le32(ret), cpu_to_le32(q.fault) };

        arm_guest_write(env, arg + offsetof(EmuRequest, ret), tail, 8, ra);
    }
}

static void emu_hypercall_fast(CPUARMState *env, uint32_t slot, uintptr_t ra)
{
    uint32_t fault = 0;
    uint32_t ret = emugl_call_fast(env, slot, ra, &fault);

    if (unlikely(fault)) {
        env->regs[12] = (fault & ~0xfffu) | 0x800u | (slot & 0x3ffu);
        return;
    }
    env->regs[0] = ret;
    env->regs[12] = 0;
}

void s5l8930x_emu_init(const char *hostfs, const char *inbox, bool gl,
                       MemoryRegion *ram, hwaddr ram_base)
{
    emu_hostfs = hostfs && *hostfs ? g_strdup(hostfs) : NULL;
    emu_inbox = inbox && *inbox ? g_strdup(inbox) : NULL;
    emu_debug_on = getenv("EMU_DEBUG") != NULL;
    emu_camera_on = g_strcmp0(getenv("CAMERA"), "0") != 0;
    emu_gl = gl && emugl_init(ram, ram_base);
    arm_hypercall_fn = emu_hypercall;
    if (emu_gl) {
        arm_hypercall_fast_fn = emu_hypercall_fast;
    }
}
