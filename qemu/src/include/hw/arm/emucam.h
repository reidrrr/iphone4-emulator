/*
 * The phone's cameras from the host's: the hypercall (hw/arm/emucam.c) and
 * the host camera (hw/arm/emucam.m).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_EMUCAM_H
#define HW_ARM_EMUCAM_H

#define EMUCAM_OP_FRAME 0x29

/* a host frame, locked for reading until emucam_host_release */
typedef struct {
    void *token;
    const uint8_t *planes[2];
    uint32_t bpr[2];
    uint32_t format, width, height;     /* '420f' or 'BGRA' */
} EmucamFrame;

bool emucam_host_frame(EmucamFrame *f);
void emucam_host_release(EmucamFrame *f);

#ifdef NEED_CPU_H_EMUCAM
uint32_t emucam_hypercall(CPUARMState *env, const uint32_t *a, uintptr_t ra,
                          uint32_t *fault);
#endif

#endif
