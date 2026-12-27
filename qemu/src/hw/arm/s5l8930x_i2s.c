/*
 * S5L8930X I2S controller ("i2s-1,samsung"), enough for AppleSamsungI2S to
 * bring the audio interfaces up.
 *
 * AppleSamsungI2S writes the control register (+0x000: 0x20 enable, 0x30/0x34
 * with master clock variants) and polls it for bit 1, which the hardware
 * sets once the interface clock is running (AppleSamsungI2S +0xbf2). Without
 * it the CS42L61 codec driver's start never returns, no audio device is
 * published, and mediaserverd's audio HAL waits forever, which in turn gets
 * SpringBoard killed by its RPC watchdog.
 *
 * Transmit data arrives by CDMA (s5l8930x_cdma.c paces it: see
 * s5l8930x_i2s_play) and goes to the host through QEMU's audio backend
 * (-audiodev; the default one otherwise). The format is 16-bit stereo at
 * the rate of the master clock (s5l8930x_i2s_set_rate): 44.1 kHz unless an
 * app asks for another (Bad Piggies runs the hardware at 24 kHz).
 *
 * Receive DMA (the microphone, i2s0 RX) reads the host's default input
 * through the same backend, at the same rate; the host device is open only
 * while the guest records (s5l8930x_i2s_record). MIC=0: silence, and the
 * host microphone is never opened.
 *
 * Everything else is a plain register file.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qemu/log.h"
#include "hw/core/sysbus.h"
#include "qemu/audio.h"
#include "qemu/timer.h"
#include "hw/arm/s5l8930x.h"
#include "qemu/avsync.h"

OBJECT_DECLARE_SIMPLE_TYPE(S5L8930XI2SState, S5L8930X_I2S)

#define I2S_SIZE        0xc00
#define I2S_CON_READY   0x2

#define I2S_RATE        44100                   /* until told otherwise */
#define I2S_RATE_MAX    48000
#define I2S_FRAME       4                       /* 16-bit stereo */
/*
 * The microphone arrives as 16-bit stereo frames, of which iOS keeps the
 * left as its one input channel (the audio session reports 1:
 * helpers/audioprobe.c). AppleCDMA's receive channel (27, settings 0x500a4)
 * moves 2-byte elements, against transmit's 4 (0x400a6): the FIFO's width,
 * not the frame's. Delivered as mono, iOS took every other sample: speech
 * recorded at double speed ("helium") with half of it missing.
 */
#define I2S_RX_FRAME    I2S_FRAME
#define I2S_RING        (I2S_RATE_MAX * I2S_FRAME)  /* a second at most */

struct S5L8930XI2SState {
    SysBusDevice parent_obj;
    MemoryRegion mr;
    uint32_t regs[I2S_SIZE / 4];

    AudioBackend *audio_be;
    SWVoiceOut *voice;
    uint8_t *ring;
    uint32_t head, tail, fill;
    bool playing;
    int64_t last_data;
    uint32_t underruns;
    /* the jitter buffer's control (i2s_audio_out) */
    uint32_t cap;                   /* the host buffer's size: the most it asked for */
    uint32_t margin;                /* the slack to keep here (bytes) */
    uint32_t hw_target;             /* how full to keep the host's buffer (bytes) */
    uint32_t starved_seen;          /* audio_out_starved, last looked at */
    int32_t win_min, last_min;      /* least left after a pull: this window, last */
    int64_t win_start, play_start, calm_since;
    uint32_t drops, dups;
    bool starved;                   /* ran low: an underrun if the guest carries on */
    uint32_t rate;                  /* sample rate (Hz) */

    SWVoiceIn *voice_in;            /* the host microphone */
    bool recording;                 /* voice_in on: receive DMA running */
    int rec_prime;                  /* transfers left to answer with silence */
    QEMUTimer *rec_idle;            /* turns it off once DMA stops */
    /* the microphone's automatic level (i2s_mic_gain) */
    double mic_floor, mic_speech, mic_heard, mic_gain;
    uint32_t mic_dither;
};

#define I2S_REC_IDLE_MS 300
/*
 * The microphone's level. iOS raises its input with a gain control of its
 * own, tuned for the iPhone 4's quiet capsule: about 7x for quiet input,
 * still 1.5x for loud (measured with helpers/recprobe.c). The Mac's
 * built-in microphone arrives far louder (speech peaks around -2 dBFS):
 * unscaled, every word clipped. Other microphones differ by tens of dB.
 *
 * So the level is set automatically: the loudness of speech (10 ms
 * blocks well above the noise floor, averaged over seconds) is brought to
 * I2S_MIC_SPEECH_DB, about where the phone's capsule puts it; iOS then
 * records it about 10x louder, peaking near -5 dBFS. Room noise
 * between words doesn't move it, and the gain carries over from one
 * recording to the next. A sudden loud sound is limited at once
 * (I2S_MIC_CEILING). Measured (FINDINGS-23): the Mac's built-in
 * microphone settles at -23 dB, one 20 dB quieter at -3, one overloaded at
 * -31, each within a second of speech. MIC_GAIN=dB fixes the gain instead.
 */
#define I2S_MIC_SPEECH_DB   (-44.0)     /* speech's block RMS, dBFS */
#define I2S_MIC_CEILING     8192.0      /* -12 dBFS */
#define I2S_MIC_START_DB    (-23.0)     /* gain before any speech is heard */
/*
 * CDMA fills each receive buffer when the command before it starts (a
 * command ahead of the position the guest reads behind), so the host must
 * already hold two transfers' worth: recording starts with this many
 * transfers of silence while its buffer fills, and keeps that margin.
 */
#define I2S_REC_PRIME   3

/*
 * Jitter buffer between the guest's DMA (samples every 2 ms as they play,
 * paced on the virtual clock) and the host's audio: QEMU's output buffer,
 * which the audio timer refills (every 4 ms, tools/run.sh) by asking for
 * what's free, and the host device empties in its own periods (5.8 ms).
 *
 * Everything queued is delay, so both are kept low:
 *
 * - The host's buffer is filled only to hw_target: two periods to start
 *   with (I2S_HW_MIN_MS, or a quarter of the buffer if the device's
 *   periods are longer). While the emulator's main loop stalls (heavy GL
 *   work: 20 ms seen loading Sonic Dash), nothing refills it, and the
 *   device finds too little and plays a gap (audio_out_starved counts
 *   them). After one, if the guest carries on playing, the target grows
 *   by a period (I2S_HW_STEP_MS, up to the buffer's size, eight periods)
 *   and playback re-primes; it comes back down 1 ms every I2S_CALM_NS
 *   without one.
 * - What's left here after each refill is kept near I2S_MARGIN_MS (the
 *   guest's jitter): measured over each I2S_WINDOW_NS, the least left
 *   after a refill. More than that (as when the host's clock runs slow
 *   against the virtual clock) and single frames are dropped as they go
 *   out, less and frames are repeated, a frame (23 us) at a time, which
 *   can't be heard.
 *
 * Once the guest stops sending, the rest is played out. Measured with
 * tools/avsync.sh on the Mac's speakers, flash to click: 172 ms before
 * (116 ms primed here, whole 23 ms DMA commands, QEMU's default four
 * 11.6 ms periods), 59 ms now.
 */
#define I2S_MARGIN_MS       4
#define I2S_HW_MIN_MS       11.6
#define I2S_HW_STEP_MS      5.8
#define I2S_WINDOW_NS       (1000 * SCALE_MS)
#define I2S_CALM_NS         (5 * NANOSECONDS_PER_SECOND)    /* then 1 ms less */
#define I2S_MAXBUF(s)   ((s)->rate * I2S_FRAME / 4) /* 250 ms: catch up at once */
#define I2S_IDLE_NS     (60 * SCALE_MS)             /* no data: stream ended */

static uint32_t i2s_ms(S5L8930XI2SState *s, double ms)
{
    return (uint32_t)(ms * s->rate / 1000) * I2S_FRAME;
}

/*
 * I2S_JITTER=1 (testing): every 5 s, the longest host-time gaps between
 * the guest's transfers and between the host's pulls, the jitter buffer's
 * lowest and highest fill, and its corrections
 */
static bool i2s_env_inited;
static bool i2s_debug_on;
static bool i2s_jitter_on;
static const char *i2s_dump_prefix;
static const char *i2s_mic_file_env;
static const char *i2s_mic_gain_env;

static void i2s_init_env(void)
{
    if (unlikely(!i2s_env_inited)) {
        i2s_debug_on = getenv("I2S_DEBUG") != NULL;
        i2s_jitter_on = getenv("I2S_JITTER") != NULL;
        i2s_dump_prefix = getenv("I2S_DUMP");
        i2s_mic_file_env = getenv("I2S_MIC_FILE");
        i2s_mic_gain_env = getenv("MIC_GAIN");
        i2s_env_inited = true;
    }
}

static void i2s_jitter(S5L8930XI2SState *s, int which)
{
    static int64_t last[2], gap[2], since;
    static uint32_t lo = UINT32_MAX, hi;
    int64_t t;

    if (likely(!i2s_jitter_on)) {
        return;
    }
    t = get_clock();
    if (last[which]) {
        gap[which] = MAX(gap[which], t - last[which]);
    }
    last[which] = t;
    lo = MIN(lo, s->fill);
    hi = MAX(hi, s->fill);
    if (t - since > 5 * NANOSECONDS_PER_SECOND) {
        double ms = 1000.0 / (s->rate * I2S_FRAME);

        if (since) {
            qemu_log("i2s: longest gap: guest %.1f ms, host %.1f ms; fill %.1f-%.1f ms; "
                     "host buffer %.1f ms, kept at %.1f ms; dropped %u, repeated %u; "
                     "underruns %u\n", gap[0] / 1e6, gap[1] / 1e6, lo * ms, hi * ms,
                     s->cap * ms, s->hw_target * ms, s->drops, s->dups, s->underruns);
        }
        since = t;
        gap[0] = gap[1] = 0;
        lo = UINT32_MAX;
        hi = 0;
        s->drops = s->dups = 0;
    }
}

static void i2s_audio_out(void *opaque, int avail)
{
    S5L8930XI2SState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    bool streaming = now - s->last_data <= I2S_IDLE_NS;
    uint32_t level, target, starved = qatomic_read(&audio_out_starved);
    int32_t left, room;
    int adjust = 0;                     /* frames: >0 drop, <0 repeat */

    i2s_jitter(s, 1);
    if (!s->margin) {
        const char *e = getenv("I2S_MARGIN_MS");        /* testing */

        s->margin = i2s_ms(s, e ? atof(e) : I2S_MARGIN_MS);
        s->hw_target = i2s_ms(s, I2S_HW_MIN_MS);
    }
    if ((uint32_t)avail > s->cap) {
        s->cap = avail & ~(I2S_FRAME - 1);
    }
    level = s->cap - MIN((uint32_t)avail, s->cap);  /* in the host's buffer */
    /* at least two periods, of the eight tools/run.sh gives it */
    target = MIN(MAX(s->hw_target, s->cap / 4), s->cap);
    if (starved != s->starved_seen) {
        /* the device played a gap: judged when the guest's next samples come */
        s->starved_seen = starved;
        if (s->playing && streaming && now - s->play_start > I2S_WINDOW_NS / 4) {
            s->starved = true;
        }
    }
    if (!s->playing) {
        /* prime: this much here, and the host's buffer topped up */
        uint32_t need = s->margin + (target > level ? target - level : 0);

        if (s->fill >= need || (s->fill && !streaming)) {
            s->playing = true;
            s->play_start = now;
            s->win_start = now;
            s->win_min = s->last_min = INT32_MAX;
        } else {
            return;
        }
    }
    room = target > level ? MIN(target - level, (uint32_t)avail) & ~(I2S_FRAME - 1) : 0;

    /* the correction for the last window's slack, a little each refill */
    if (streaming && s->last_min != INT32_MAX) {
        int32_t excess = s->last_min - (int32_t)s->margin;
        int32_t band = i2s_ms(s, 2);

        if (excess > band) {
            adjust = excess > 10 * band ? 8 : excess > 4 * band ? 2 : 1;
        } else if (excess < -band) {
            adjust = -1;
        }
    }
    if (adjust > 0 && s->fill > (uint32_t)adjust * I2S_FRAME) {
        s->tail = (s->tail + adjust * I2S_FRAME) % I2S_RING;
        s->fill -= adjust * I2S_FRAME;
        s->drops += adjust;
        s->last_min -= adjust * I2S_FRAME;
    } else if (adjust < 0 && s->fill && room >= 2 * I2S_FRAME &&
               audio_be_write(s->audio_be, s->voice, s->ring + s->tail,
                              I2S_FRAME) == I2S_FRAME) {
        room -= I2S_FRAME;
        s->dups++;
        s->last_min += I2S_FRAME;
    }

    left = (int32_t)s->fill - room;
    while (room > 0 && s->fill) {
        uint32_t n = MIN(MIN((uint32_t)room, s->fill), I2S_RING - s->tail);
        size_t done = audio_be_write(s->audio_be, s->voice, s->ring + s->tail, n);
        if (!done) {
            break;
        }
        if (avsync_on) {                /* a click leaves the jitter buffer */
            static AvsyncScan sc;

            if (avsync_scan_s16(&sc, (int16_t *)(s->ring + s->tail),
                                done / I2S_FRAME, 2) >= 0) {
                avsync_event("emulator", avsync_now());
            }
        }
        s->tail = (s->tail + done) % I2S_RING;
        s->fill -= done;
        room -= done;
    }
    if (streaming && now - s->play_start > I2S_WINDOW_NS / 4) {
        s->win_min = MIN(s->win_min, left);
        if (now - s->win_start >= I2S_WINDOW_NS) {
            s->last_min = s->win_min;
            s->win_min = INT32_MAX;
            s->win_start = now;
        }
        if (now - s->calm_since >= I2S_CALM_NS) {
            s->hw_target = MAX(s->hw_target - i2s_ms(s, 1), i2s_ms(s, I2S_HW_MIN_MS));
            s->calm_since = now;
        }
    }
    if (!s->fill && !streaming) {
        s->playing = false;                     /* played out: prime next time */
    }
}

static void i2s_dump(const char *suffix, const uint8_t *data, size_t len);

/* append @len bytes of @data; overflow drops the oldest */
static void i2s_queue(S5L8930XI2SState *s, const uint8_t *data, size_t len)
{
    if (!len) {
        return;
    }
    if (unlikely(len >= I2S_RING)) {
        data += len - I2S_RING;
        len = I2S_RING;
        memcpy(s->ring, data, I2S_RING);
        s->head = 0;
        s->tail = 0;
        s->fill = I2S_RING;
        return;
    }
    if (unlikely(s->fill + len > I2S_RING)) {
        uint32_t drop = s->fill + (uint32_t)len - I2S_RING;
        s->tail += drop;
        if (s->tail >= I2S_RING) {
            s->tail -= I2S_RING;
        }
        s->fill -= drop;
    }
    uint32_t first = MIN((uint32_t)len, I2S_RING - s->head);
    memcpy(s->ring + s->head, data, first);
    if (len > first) {
        memcpy(s->ring, data + first, len - first);
    }
    s->head += (uint32_t)len;
    if (s->head >= I2S_RING) {
        s->head -= I2S_RING;
    }
    s->fill += (uint32_t)len;
}

/*
 * A transmit DMA transfer: queue the samples and return how long they take
 * to play. Overflow (the guest far ahead of the host) drops the oldest.
 */
int64_t s5l8930x_i2s_play(void *opaque, const uint8_t *data, size_t len)
{
    S5L8930XI2SState *s = opaque;

    if (!data) {                        /* how long len bytes take to play */
        return (int64_t)len * NANOSECONDS_PER_SECOND / (s->rate * I2S_FRAME);
    }
    if (s->starved) {
        /*
         * The host ran low while waiting for this: an underrun if it came
         * within a stream (the guest stalled), not if a new one starts
         */
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

        s->starved = false;
        if (now - s->last_data <= I2S_IDLE_NS) {
            s->underruns++;
            s->hw_target = MIN(s->hw_target + i2s_ms(s, I2S_HW_STEP_MS),
                               MAX(s->cap, i2s_ms(s, I2S_HW_MIN_MS)));
            s->calm_since = now;
            s->playing = false;                 /* re-prime to the new level */
            if (unlikely(i2s_debug_on || i2s_jitter_on)) {
                qemu_log("i2s: underrun #%u (%.1f ms without samples): host buffer "
                         "now kept at %.1f ms\n", s->underruns,
                         (now - s->last_data) / 1e6,
                         s->hw_target * 1000.0 / (s->rate * I2S_FRAME));
            }
        }
    }
    s->last_data = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    i2s_jitter(s, 0);
    i2s_dump("tx", data, len);
    if (avsync_on) {
        /*
         * A click from the phone's DMA: the transfer is the last len bytes'
         * worth of time (cdma hands it over once played), so the click
         * would have reached the phone's speaker that long ago, plus its
         * place in the transfer.
         */
        static AvsyncScan sc;
        long i = avsync_scan_s16(&sc, (const int16_t *)data, len / I2S_FRAME, 2);

        if (i >= 0) {
            avsync_event("phone", avsync_now() -
                         (uint64_t)(len / I2S_FRAME - i) * NANOSECONDS_PER_SECOND / s->rate);
        }
    }
    if (s->fill + len > I2S_MAXBUF(s)) {
        /* the host isn't taking it (stalled, or no device): catch up */
        uint32_t drop = s->fill + len - I2S_MAXBUF(s) / 2;
        drop = MIN(drop, s->fill) & ~(I2S_FRAME - 1);
        s->tail = (s->tail + drop) % I2S_RING;
        s->fill -= drop;
        if (unlikely(i2s_debug_on)) {
            qemu_log("i2s: dropped %u bytes of latency\n", drop);
        }
    }
    i2s_queue(s, data, len);
    if (s->voice) {
        audio_be_set_active_out(s->audio_be, s->voice, true);
    }
    if (unlikely(i2s_debug_on)) {
        qemu_log("i2s: play %zu bytes (fill %u, voice %p)\n", len, s->fill,
                 s->voice);
    }
    return (int64_t)len * NANOSECONDS_PER_SECOND / (s->rate * I2S_FRAME);
}

/*
 * Sets the level of @len bytes of 16-bit samples (I2S_MIC_SPEECH_DB):
 * gain ramps from the last block's to this one's, and samples are
 * rounded with dither, so quiet passages don't turn grainy.
 */
static void i2s_mic_gain(S5L8930XI2SState *s, uint8_t *data, size_t len)
{
    const char *fixed = i2s_mic_gain_env;
    size_t n = len / 2;
    double sum = 0, peak = 0, rms_db, secs, from, to;

    if (!n) {
        return;
    }
    for (size_t i = 0; i < n; i++) {
        double v = (int16_t)(data[2 * i] | data[2 * i + 1] << 8);

        sum += v * v;
        peak = MAX(peak, fabs(v));
    }
    rms_db = 10 * log10(sum / n / (32768.0 * 32768.0) + 1e-12);
    secs = (double)n / 2 / s->rate;             /* stereo frames */
    if (s->mic_gain == 0 && s->mic_speech == 0) {
        s->mic_floor = -50;
        s->mic_speech = I2S_MIC_SPEECH_DB - I2S_MIC_START_DB;
    }
    /* the noise floor: drops at once, rises 1 dB/s */
    s->mic_floor = rms_db < s->mic_floor ? rms_db : s->mic_floor + secs;
    if (rms_db > MAX(s->mic_floor + 12, -65)) {
        /* speech: learn quickly at first (0.5 s), then steadily (3 s) */
        double tau = s->mic_heard < 3 ? 0.5 : 3;

        s->mic_speech += (rms_db - s->mic_speech) * MIN(secs / tau, 1);
        s->mic_heard += secs;
    }
    to = fixed ? atof(fixed)
               : MAX(MIN(I2S_MIC_SPEECH_DB - s->mic_speech, 30), -40);
    to = pow(10, to / 20);
    if (peak * to > I2S_MIC_CEILING) {
        to = I2S_MIC_CEILING / peak;            /* limit at once */
    }
    from = s->mic_gain > 0 ? s->mic_gain : to;
    if (from * peak > I2S_MIC_CEILING) {
        from = to;
    }
    for (size_t i = 0; i < n; i++) {
        double g = from + (to - from) * i / n;
        double v = (int16_t)(data[2 * i] | data[2 * i + 1] << 8) * g;
        int r;

        /* triangular dither, one step either way */
        s->mic_dither = s->mic_dither * 1664525u + 1013904223u;
        v += ((s->mic_dither >> 8) & 0xffff) / 65536.0;
        s->mic_dither = s->mic_dither * 1664525u + 1013904223u;
        v -= ((s->mic_dither >> 8) & 0xffff) / 65536.0;
        r = (int)lrint(v);
        r = MAX(MIN(r, INT16_MAX), INT16_MIN);
        data[2 * i] = r & 0xff;
        data[2 * i + 1] = (r >> 8) & 0xff;
    }
    s->mic_gain = to;
    if (unlikely(i2s_debug_on)) {
        static int64_t since;
        int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);

        if (now - since >= 1000) {
            qemu_log("i2s: mic gain %.1f dB (speech %.1f dBFS, floor %.1f, "
                     "heard %.1f s)\n", 20 * log10(to), s->mic_speech,
                     s->mic_floor, s->mic_heard);
            since = now;
        }
    }
}

/*
 * A receive DMA transfer (the microphone, i2s0 RX): how long len bytes take
 * to record, and the samples (16-bit stereo, I2S_RX_FRAME). The input must
 * run at the codec's rate: the audio server waits for it, and apps that
 * listen (Talking Tom) hang in AudioQueueStart without it.
 */
int64_t s5l8930x_i2s_record(void *opaque, uint8_t *data, size_t len)
{
    S5L8930XI2SState *s = opaque;
    size_t got = 0;

    if (data && s->voice_in) {
        if (!s->recording) {
            s->recording = true;
            s->rec_prime = I2S_REC_PRIME;
            audio_be_set_active_in(s->audio_be, s->voice_in, true);
            if (unlikely(i2s_debug_on)) {
                qemu_log("i2s: microphone on (%u Hz)\n", s->rate);
            }
        }
        timer_mod(s->rec_idle, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                  I2S_REC_IDLE_MS);
        if (s->rec_prime > 0) {
            s->rec_prime--;                 /* let the host get ahead */
        } else {
            got = audio_be_read(s->audio_be, s->voice_in, data, len);
        }
        if (unlikely(i2s_mic_file_env != NULL)) {   /* testing: a 16-bit mono WAV instead */
            static GMappedFile *wav;
            static size_t pos;

            if (!wav) {
                wav = g_mapped_file_new(i2s_mic_file_env, false, NULL);
            }
            if (wav && g_mapped_file_get_length(wav) > 44) {
                const int16_t *pcm = (const int16_t *)(g_mapped_file_get_contents(wav) + 44);
                size_t n = (g_mapped_file_get_length(wav) - 44) / 2;

                for (size_t i = 0; i + I2S_RX_FRAME - 1 < len; i += I2S_RX_FRAME, pos++) {
                    int16_t v = pcm[pos % n];

                    for (size_t c = 0; c < I2S_RX_FRAME; c += 2) {
                        data[i + c] = v & 0xff;
                        data[i + c + 1] = (v >> 8) & 0xff;
                    }
                }
                got = len;
            }
        }
        i2s_mic_gain(s, data, got);
        if (unlikely(i2s_debug_on)) {            /* loudest sample, each second */
            static int64_t since;
            static int peak;
            static size_t bytes, short_reads;
            int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);

            for (size_t i = 0; i + 1 < got; i += 2) {
                peak = MAX(peak, abs((int16_t)(data[i] | data[i + 1] << 8)));
            }
            bytes += len;
            short_reads += got < len;
            if (now - since >= 1000) {
                qemu_log("i2s: mic %zu bytes/s, peak %d, %zu short reads\n",
                         bytes, peak, short_reads);
                since = now;
                peak = 0;
                bytes = short_reads = 0;
            }
        }
    }
    if (data && got < len) {
        memset(data + got, 0, len - got);   /* the host is behind: silence */
    }
    i2s_dump("rx", data, len);
    return (int64_t)len * NANOSECONDS_PER_SECOND / (s->rate * I2S_RX_FRAME);
}

/* I2S_DUMP=PREFIX: raw copies of what goes out (PREFIX.tx) and in (.rx) */
static void i2s_dump(const char *suffix, const uint8_t *data, size_t len)
{
    static FILE *tx, *rx;
    const char *prefix = i2s_dump_prefix;
    FILE **f;

    if (likely(!prefix || !data)) {
        return;
    }
    f = suffix[0] == 't' ? &tx : &rx;
    if (!*f) {
        g_autofree char *path = g_strdup_printf("%s.%s", prefix, suffix);

        *f = fopen(path, "wb");
    }
    if (*f) {
        fwrite(data, 1, len, *f);
        fflush(*f);
    }
}

/* no receive DMA for a while: the guest stopped recording */
static void i2s_rec_idle(void *opaque)
{
    S5L8930XI2SState *s = opaque;

    if (s->recording) {
        s->recording = false;
        audio_be_set_active_in(s->audio_be, s->voice_in, false);
        if (getenv("I2S_DEBUG")) {
            qemu_log("i2s: microphone off\n");
        }
    }
}

static void i2s_audio_in(void *opaque, int avail)
{
    /* pulled by s5l8930x_i2s_record at the guest's pace */
}

static void i2s_open_in(S5L8930XI2SState *s)
{
    struct audsettings as = {
        .freq = s->rate, .nchannels = I2S_RX_FRAME / 2, .fmt = AUDIO_FORMAT_S16,
    };

    if (g_strcmp0(getenv("MIC"), "0") == 0) {
        return;
    }
    s->voice_in = audio_be_open_in(s->audio_be, s->voice_in, "s5l8930x-i2s-mic",
                                   s, i2s_audio_in, &as);
    if (s->voice_in && s->recording) {
        audio_be_set_active_in(s->audio_be, s->voice_in, true);
    }
}

/*
 * The master clock changed (the PMGR's audio NCO: s5l8930x.c). Apps pick
 * the hardware rate through their audio session; left at 44.1 kHz, a 24 kHz
 * stream was consumed 1.84 times too fast, and the audio server fell
 * behind for good ("audio client IO has fallen behind", then a hang when
 * the phone slept). DMA is paced at the new rate, and the host voice
 * reopened at it (the audio backend resamples to the device).
 */
void s5l8930x_i2s_set_rate(void *opaque, uint32_t rate)
{
    S5L8930XI2SState *s = opaque;
    struct audsettings as = {
        .freq = rate, .nchannels = 2, .fmt = AUDIO_FORMAT_S16,
    };

    if (rate < 8000 || rate > I2S_RATE_MAX || rate == s->rate) {
        return;
    }
    if (getenv("I2S_DEBUG")) {
        qemu_log("i2s: sample rate %u -> %u\n", s->rate, rate);
    }
    s->rate = rate;
    s->head = s->tail = s->fill = 0;    /* queued audio was the old rate */
    s->playing = false;
    s->cap = s->margin = s->hw_target = 0;
    s->starved = false;
    if (s->voice) {
        s->voice = audio_be_open_out(s->audio_be, s->voice, "s5l8930x-i2s", s,
                                     i2s_audio_out, &as);
    }
    if (s->voice_in) {
        i2s_open_in(s);             /* the microphone shares the clock */
    }
}

static uint64_t i2s_read(void *opaque, hwaddr off, unsigned size)
{
    S5L8930XI2SState *s = opaque;
    uint32_t v = s->regs[off / 4];

    if (off == 0 && v) {
        v |= I2S_CON_READY;
    }
    if (unlikely(i2s_debug_on) && off != 0x10) {
        qemu_log("i2s %p: R %#05x -> %#x\n", s, (unsigned)off, v);
    }
    return v;
}

static void i2s_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    S5L8930XI2SState *s = opaque;

    if (unlikely(i2s_debug_on) && off != 0x10) {
        qemu_log("i2s %p: W %#05x <- %#x\n", s, (unsigned)off, (unsigned)val);
    }
    s->regs[off / 4] = val;
}

static const MemoryRegionOps i2s_ops = {
    .read = i2s_read,
    .write = i2s_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void i2s_init(Object *obj)
{
    S5L8930XI2SState *s = S5L8930X_I2S(obj);

    memory_region_init_io(&s->mr, obj, &i2s_ops, s, "i2s", I2S_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mr);
}

static void i2s_realize(DeviceState *dev, Error **errp)
{
    S5L8930XI2SState *s = S5L8930X_I2S(dev);
    struct audsettings as = {
        .freq = I2S_RATE, .nchannels = 2, .fmt = AUDIO_FORMAT_S16,
    };

    i2s_init_env();
    s->rate = I2S_RATE;
    s->ring = g_malloc0(I2S_RING);
    if (!s->audio_be) {
        return;         /* no audiodev: DMA still runs at the audio rate */
    }
    if (!audio_be_check(&s->audio_be, errp)) {
        return;
    }
    if (!getenv("I2S_NO_SPEAKER")) {    /* testing: the microphone alone */
        s->voice = audio_be_open_out(s->audio_be, NULL, "s5l8930x-i2s", s,
                                     i2s_audio_out, &as);
    }
    s->rec_idle = timer_new_ms(QEMU_CLOCK_VIRTUAL, i2s_rec_idle, s);
    i2s_open_in(s);
}

static const Property i2s_props[] = {
    DEFINE_AUDIO_PROPERTIES(S5L8930XI2SState, audio_be),
};

static void i2s_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = i2s_realize;
    device_class_set_props(dc, i2s_props);
}

static const TypeInfo i2s_info = {
    .name = TYPE_S5L8930X_I2S,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(S5L8930XI2SState),
    .instance_init = i2s_init,
    .class_init = i2s_class_init,
};

static void i2s_register_types(void)
{
    type_register_static(&i2s_info);
}

type_init(i2s_register_types)
