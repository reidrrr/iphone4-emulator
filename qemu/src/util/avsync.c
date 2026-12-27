/*
 * Audio/video sync measurement: timestamps of the AV Sync test app's
 * flashes and clicks (helpers/avsync.c) at each stage, written to a file
 * while enabled (qom-set /machine avsync-log PATH; tools/avsync.sh does it
 * and reads the result). One line per event: "<what> <uptime ns>".
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/avsync.h"
#include "qemu/thread.h"
#include <math.h>
#include <time.h>

bool avsync_on;
unsigned avsync_generation;
static FILE *avsync_file;
static QemuMutex avsync_lock;
static bool avsync_inited;

/*
 * The app is digital silence between clicks, and iOS applies its volume to
 * the samples, so a click is anything above silence: any volume but mute.
 */
#define QUIET_LEVEL     0.001f      /* of full scale */
#define LOUD_LEVEL      0.004f
#define QUIET_FRAMES    4410        /* 100 ms at 44.1 kHz before a click */

void avsync_open(const char *path)
{
    if (!avsync_inited) {
        qemu_mutex_init(&avsync_lock);
        avsync_inited = true;
    }
    qemu_mutex_lock(&avsync_lock);
    if (avsync_file) {
        fclose(avsync_file);
        avsync_file = NULL;
    }
    if (path && *path) {
        avsync_file = fopen(path, "w");
    }
    avsync_on = avsync_file != NULL;
    avsync_generation++;
    qemu_mutex_unlock(&avsync_lock);
}

uint64_t avsync_now(void)
{
#ifdef CLOCK_UPTIME_RAW
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    return get_clock_realtime();
#endif
}

void avsync_event(const char *what, uint64_t t_ns)
{
    if (!avsync_on) {
        return;
    }
    qemu_mutex_lock(&avsync_lock);
    if (avsync_file) {
        fprintf(avsync_file, "%s %" PRIu64 "\n", what, t_ns);
        fflush(avsync_file);
    }
    qemu_mutex_unlock(&avsync_lock);
}

static long scan(AvsyncScan *sc, size_t frames, float (*peak)(const void *, size_t, int),
                 const void *x, int ch)
{
    long found = -1;

    for (size_t i = 0; i < frames; i++) {
        float v = peak(x, i, ch);

        if (v >= LOUD_LEVEL && sc->quiet >= QUIET_FRAMES && found < 0) {
            found = i;
        }
        sc->quiet = v < QUIET_LEVEL ? sc->quiet + 1 : 0;
    }
    return found;
}

static float peak_s16(const void *x, size_t i, int ch)
{
    const int16_t *s = (const int16_t *)x + i * ch;
    float m = 0;

    for (int c = 0; c < ch; c++) {
        m = MAX(m, fabsf(s[c] / 32768.0f));
    }
    return m;
}

static float peak_f32(const void *x, size_t i, int ch)
{
    const float *s = (const float *)x + i * ch;
    float m = 0;

    for (int c = 0; c < ch; c++) {
        m = MAX(m, fabsf(s[c]));
    }
    return m;
}

long avsync_scan_s16(AvsyncScan *sc, const int16_t *x, size_t frames, int ch)
{
    return scan(sc, frames, peak_s16, x, ch);
}

long avsync_scan_f32(AvsyncScan *sc, const float *x, size_t frames, int ch)
{
    return scan(sc, frames, peak_f32, x, ch);
}
