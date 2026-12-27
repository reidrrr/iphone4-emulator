/*
 * Video decoding for the guest on the host's VideoToolbox (hw/arm/emuvxd.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_EMUVXD_H
#define HW_ARM_EMUVXD_H

enum {
    EMUVXD_OP_OPEN = 0x20,
    EMUVXD_OP_INIT,
    EMUVXD_OP_DECODE,
    EMUVXD_OP_OUTPUT,
    EMUVXD_OP_CLOSE,
    EMUVXD_OP_LAST = EMUVXD_OP_CLOSE,
};

uint32_t emuvxd_hypercall(CPUARMState *env, uint32_t op, const uint32_t *a,
                          uintptr_t ra, uint32_t *fault);

#endif
