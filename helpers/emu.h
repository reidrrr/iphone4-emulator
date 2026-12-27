/*
 * Guest side of the emulator's paravirtual services (QEMU:
 * hw/arm/s5l8930x_emu.c). A user-mode "mcr p15, 3, Rt, c15, c15, 0" with Rt
 * pointing at a request block; on real hardware that instruction is
 * undefined, so check emu_present() first.
 */
#ifndef EMU_H
#define EMU_H

#include <stdint.h>
#include <string.h>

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
    EMU_Q_GL_DEBUG = 2,
    EMU_Q_VIDEO = 3,
    EMU_Q_PACING = 4,
    EMU_Q_CAMERA = 5,
    EMU_Q_SCALE = 6,
    EMU_Q_VENC = 7,
};

/*
 * Request block. op carries bit 31 (EMU_OP_FLAG). When the host has to
 * write guest memory that is not writable yet it returns with fault set
 * to that address instead of faulting: XNU classifies a fault by decoding
 * the faulting instruction, and a fault taken on the MCR would be treated
 * as a read forever. We touch the address with a real store (the value is
 * kept) and repeat the call.
 */
typedef struct {
    uint32_t op, a[6], ret, fault;
} emu_request;

#define EMU_OP_FLAG 0x80000000u

static inline void emu_touch(uint32_t va)
{
    uint32_t v, fail;

    do {
        __asm__ __volatile__("ldrexb %0, [%2]\n"
                             "strexb %1, %0, [%2]\n"
                             : "=&r"(v), "=&r"(fail) : "r"(va) : "memory");
    } while (fail);
}

static inline uint32_t emu_call(emu_request *q)
{
    q->op |= EMU_OP_FLAG;
    for (;;) {
        q->fault = 0;
        __asm__ __volatile__("mcr p15, 3, %0, c15, c15, 0" : : "r"(q) : "memory");
        if (!q->fault) {
            return q->ret;
        }
        emu_touch(q->fault);
    }
}

static inline uint32_t emu_call7(uint32_t op, uint32_t a0, uint32_t a1,
                                 uint32_t a2, uint32_t a3, uint32_t a4,
                                 uint32_t a5)
{
    emu_request q = { op, { a0, a1, a2, a3, a4, a5 }, ~0u, 0 };
    return emu_call(&q);
}

static inline uint32_t emu_call6(uint32_t op, uint32_t a0, uint32_t a1,
                                 uint32_t a2, uint32_t a3, uint32_t a4)
{
    return emu_call7(op, a0, a1, a2, a3, a4, 0);
}

static inline void emu_log(const char *s)
{
    emu_call6(EMU_LOG, (uint32_t)(uintptr_t)s, strlen(s), 0, 0, 0);
}

static inline uint32_t emu_query(uint32_t key)
{
    return emu_call6(EMU_QUERY, key, 0, 0, 0, 0);
}

/* size of a host file, or ~0 */
static inline uint32_t emu_file_size(const char *name)
{
    return emu_call6(EMU_FILE_SIZE, (uint32_t)(uintptr_t)name, strlen(name), 0, 0, 0);
}

static inline uint32_t emu_file_read(const char *name, uint32_t off,
                                     void *buf, uint32_t len)
{
    return emu_call6(EMU_FILE_READ, (uint32_t)(uintptr_t)name, strlen(name), off,
                     (uint32_t)(uintptr_t)buf, len);
}

/* the same, from the inbox (tools/ipa.sh) */
static inline uint32_t emu_inbox_size(const char *name)
{
    return emu_call7(EMU_FILE_SIZE, (uint32_t)(uintptr_t)name, strlen(name),
                     0, 0, 0, 1);
}

static inline uint32_t emu_inbox_read(const char *name, uint32_t off,
                                      void *buf, uint32_t len)
{
    return emu_call7(EMU_FILE_READ, (uint32_t)(uintptr_t)name, strlen(name),
                     off, (uint32_t)(uintptr_t)buf, len, 1);
}

/* the oldest job in the inbox into buf (NUL-terminated): its length, or 0 */
static inline uint32_t emu_inbox_next(char *buf, uint32_t size)
{
    return emu_call6(EMU_INBOX_NEXT, (uint32_t)(uintptr_t)buf, size, 0, 0, 0);
}

/* a job is done: status and message go to <name>.result on the host */
static inline void emu_inbox_done(const char *name, int status, const char *msg)
{
    emu_call6(EMU_INBOX_DONE, (uint32_t)(uintptr_t)name, strlen(name),
              (uint32_t)(uintptr_t)msg, strlen(msg), (uint32_t)status);
}

#endif
