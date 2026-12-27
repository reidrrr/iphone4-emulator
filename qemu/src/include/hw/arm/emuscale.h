/*
 * The M2 scaler's work for the guest, on the host (hw/arm/emuscale.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_EMUSCALE_H
#define HW_ARM_EMUSCALE_H

#define EMUSCALE_OP 0x28

uint32_t emuscale_hypercall(CPUARMState *env, const uint32_t *a, uintptr_t ra,
                            uint32_t *fault);
uint32_t emuscale_host_image(CPUARMState *env, uint32_t dst_va, uint32_t dst_len,
                             const uint8_t *const planes[2], const uint32_t bpr[2],
                             uint32_t format, uint32_t width, uint32_t height,
                             uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                             uint32_t transform, uintptr_t ra, uint32_t *fault);

#endif
