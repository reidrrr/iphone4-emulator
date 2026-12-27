/*
 * The phone's cameras, from the host's (helpers/emucam.c is the guest
 * side: a FigCaptureDevice in place of the ISP's; hw/arm/emucam.m runs the
 * host camera).
 *
 * EMU_CAM_FRAME (a[0] = a guest surface, as helpers/emucam.c describes its
 * pixel buffer, a[1] = that description's size, a[2] = 0 back camera, 1
 * front): the newest frame of the host's camera, scaled and cropped into
 * the surface (hw/arm/emuscale.c) as the phone's sensor would see the
 * scene, so that the Camera app shows it upright: the sensors are
 * landscape and the app turns their pictures by 90 degrees (and photos
 * say so in their EXIF orientation, 6), so the frame goes in turned the
 * other way, cropped to fill. The same for the front camera, whose
 * preview Celestial mirrors, as on the phone; its photos are not. Returns 0, 1 while there is no frame yet
 * (the guest shows black), or ~0 (with a fault address to touch first).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "target/arm/cpu.h"
#include "hw/arm/emuscale.h"
#define NEED_CPU_H_EMUCAM
#include "hw/arm/emucam.h"

uint32_t emucam_hypercall(CPUARMState *env, const uint32_t *a, uintptr_t ra,
                          uint32_t *fault)
{
    EmucamFrame f;
    uint32_t head[3], dw, dh, x, y, w, h, ret;
    float want;

    if (a[1] < sizeof(head)) {
        return ~0u;
    }
    arm_guest_read(env, a[0], head, sizeof(head), ra);    /* format, w, h */
    dw = head[1];
    dh = head[2];
    if (!emucam_host_frame(&f)) {
        return 1;
    }
    /*
     * The sensor's frame holds the scene turned 90 degrees anticlockwise
     * (the Camera app turns it back): the scene's aspect is the frame's,
     * inverted. Crop the host's picture to that, centered.
     */
    want = dw && dh ? (float)dh / dw : 0.75f;
    if ((float)f.width / f.height > want) {
        w = (uint32_t)(f.height * want) & ~1u;
        h = f.height;
    } else {
        w = f.width;
        h = (uint32_t)(f.width / want) & ~1u;
    }
    x = ((f.width - w) / 2) & ~1u;
    y = ((f.height - h) / 2) & ~1u;
    ret = emuscale_host_image(env, a[0], a[1], f.planes, f.bpr, f.format, f.width,
                              f.height, x, y, w, h, 0x20, ra, fault);
    emucam_host_release(&f);
    return ret;
}
