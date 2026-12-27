/*
 * Audio/video sync measurement (util/avsync.c, tools/avsync.sh): event
 * times, on the host's uptime clock (ns, as CoreAudio's host times), of a
 * test app's flashes and clicks at each stage they pass.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef QEMU_AVSYNC_H
#define QEMU_AVSYNC_H

/* finding a click's start: a loud sample after a quiet stretch */
typedef struct {
    uint32_t quiet;             /* frames under the quiet level so far */
} AvsyncScan;

extern bool avsync_on;          /* is anything being recorded? */

extern unsigned avsync_generation;     /* counts avsync_open()s */
void avsync_open(const char *path);     /* NULL or "": stop */
uint64_t avsync_now(void);
void avsync_event(const char *what, uint64_t t_ns);
/* the first click start in @frames frames of @ch channels, or -1 */
long avsync_scan_s16(AvsyncScan *sc, const int16_t *x, size_t frames, int ch);
long avsync_scan_f32(AvsyncScan *sc, const float *x, size_t frames, int ch);

#endif
