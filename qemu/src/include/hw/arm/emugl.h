/*
 * GL forwarding to the host GPU (hw/arm/emugl.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_EMUGL_H
#define HW_ARM_EMUGL_H

#include "exec/hwaddr.h"
#include "system/memory.h"
#include "target/arm/cpu.h"

#define EMUGL_MAX_SLOTS 1024

/* hypercall operations (helpers/emugl.c) */
enum {
    EMUGL_OP_CALL = 0x10,
    EMUGL_OP_CREATE = 0x11,
    EMUGL_OP_DESTROY = 0x12,
    EMUGL_OP_SURFACE = 0x13,
    EMUGL_OP_INVERT = 0x14,
    EMUGL_OP_FLUSH = 0x15,
    EMUGL_OP_VIEW = 0x16,       /* an EAGL drawable's buffer (IOSurface) */
    EMUGL_OP_PRESENT = 0x17,    /* ... presented: its pixels to the buffer
                                   (a1: the stashed frame's instead) */
    EMUGL_OP_STASH = 0x18,      /* keep the view's frame for the next buffer */
    EMUGL_OP_LAST = EMUGL_OP_STASH,
};

bool emugl_init(MemoryRegion *ram, hwaddr ram_base);
/* PACE_TRACE (frame timing): on?, and this vblank's GL and flush times */
bool emugl_pace(void);
void emugl_pace_line(char *buf, size_t n);
/* the display scans out guest memory at pa: bring GPU drawing there first */
void emugl_display_sync(hwaddr pa);
/*
 * Direct PBO -> DisplaySurface scanout for single-layer GPU surfaces.
 * Returns true if handled directly (*updated == false if display already holds
 * this exact frame); returns false to fall back to guest RAM scanout.
 */
bool emugl_display_present(hwaddr pa, const void *ds_token, void *dst_data,
                           int dst_stride, int rotation, int lw, int lh,
                           uint32_t clcd_stride, bool *updated);
extern int emugl_debug;          /* 1 surfaces, 2 every call, 3 + GL errors */
uint32_t emugl_hypercall(CPUARMState *env, uint32_t op, const uint32_t *a,
                         uintptr_t ra, uint32_t *fault);
uint32_t emugl_call_fast(CPUARMState *env, uint32_t slot, uintptr_t ra,
                         uint32_t *fault);

#endif
