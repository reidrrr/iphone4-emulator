/*
 * H.264 encoding for the guest on the host's VideoToolbox (hw/arm/emuvenc.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_EMUVENC_H
#define HW_ARM_EMUVENC_H

enum {
    EMUVENC_OP_OPEN = 0x2a,
    EMUVENC_OP_ENCODE,
    EMUVENC_OP_OUTPUT,
    EMUVENC_OP_FORMAT,
    EMUVENC_OP_CLOSE,
    EMUVENC_OP_LAST = EMUVENC_OP_CLOSE,
};

uint32_t emuvenc_hypercall(CPUARMState *env, uint32_t op, const uint32_t *a,
                           uintptr_t ra, uint32_t *fault);

#endif
