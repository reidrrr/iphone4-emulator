/*
 * The emulator's standing with macOS.
 *
 * macOS coalesces the timers of processes it judges unimportant (App Nap:
 * an app whose window is hidden or covered, or one started in the
 * background) and wakes them late, together: QEMU's 4 ms audio timer was
 * seen waking 15-24 ms late in an idle main loop, and the phone's sound
 * played gaps. The guest's own clocks, DMA and display run on the same
 * timers. So the emulator tells macOS it's doing latency-critical work the
 * user asked for, as long as it runs, and its main loop thread (where
 * QEMU's timers run: audio, DMA, display) is user-interactive, as audio
 * and UI threads are, so its wake-ups come on time; at the default QoS
 * they still came 12-17 ms late while Sonic Dash loaded, the thread idle
 * in select(). EMU_APP_NAP=1 leaves macOS to judge.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/arm/s5l8930x.h"
#include "qemu/aio.h"
#include "qemu/main-loop.h"
#include <pthread/qos.h>
#import <Foundation/Foundation.h>

static void emuhost_main_loop_qos(void *opaque)
{
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
}

void emuhost_latency_critical(void)
{
    static id activity;

    if (activity || getenv("EMU_APP_NAP")) {
        return;
    }
    activity = [[NSProcessInfo processInfo]
        beginActivityWithOptions:NSActivityUserInitiated | NSActivityLatencyCritical
                          reason:@"Emulating an iPhone in real time"];
    [activity retain];
    /* runs on the main loop's thread, once it starts */
    aio_bh_schedule_oneshot(qemu_get_aio_context(), emuhost_main_loop_qos, NULL);
}
