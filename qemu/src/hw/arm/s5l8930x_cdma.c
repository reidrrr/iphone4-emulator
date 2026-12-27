/*
 * S5L8930X CDMA: the A4's descriptor-chained DMA controller and the AES
 * engine that sits on its data path.
 *
 * Layout (openiBoot plat-a4/cdma.c, confirmed against XNU's AppleCDMA and
 * IOAESAccelerator by logging their register traffic):
 *
 *   0x87000000  global: +0x00/+0x04 activate channels (bitmask, W1S)
 *                       +0x08/+0x0c deactivate channels (W1C)
 *                       +0x10/+0x14 active status
 *   0x87000000 + ch<<12, ch >= 1:
 *     +0x00 CSR   bit0 start, bit1 abort, bit2 pause (acked by bit21),
 *                 bit3 completion irq enable,
 *                 bit7 memory-to-memory, bits[15:8] AES context,
 *                 bits[17:16] state (1 = running), bit19 completion
 *                 interrupt (W1C), bit18 error
 *     +0x04 settings  +0x08 peripheral FIFO address  +0x0c bytes remaining
 *     +0x14 physical address of the first descriptor
 *   Descriptor (32 bytes): next, flags, address, length, iv[4].
 *     flags[7:0] 0 = end, 2 = load IV into the AES context, 3 = data;
 *     flags bit8 = last segment.
 *
 *   0x87800000 AES: +0x00 global (hardware keys disabled, read 0 = usable)
 *   0x87800000 + ctx<<12:
 *     +0x00 config  bits[15:8] data channel, bit16 encrypt, bit17 enable,
 *                   bits[19:18] key size (128/192/256), bit20 key in
 *                   registers, bit21 GID key, otherwise UID key
 *     +0x10..0x1c IV    +0x20..0x3c key
 *
 * Memory-to-memory: the first M2M channel started is the source, the next
 * is the sink, and the source's AES context (if any) transforms the data in
 * between (IOAESAccelerator). Peripheral transfers: see cdma_peripheral().
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "crypto/aes.h"
#include "hw/arm/s5l8930x.h"

#define CDMA_CHANNELS   38
#define AES_CONTEXTS    9

#define CSR_START       (1u << 0)
#define CSR_ABORT       (1u << 1)
#define CSR_IRQ_EN      (1u << 3)
#define CSR_M2M         (1u << 7)
#define CSR_RUNNING     (1u << 16)
#define CSR_ERROR       (1u << 18)
#define CSR_DONE        (1u << 19)
#define CSR_PAUSE       (1u << 2)       /* request: halt the channel */
#define CSR_PAUSED      (1u << 21)      /* ack: channel halted */

OBJECT_DECLARE_SIMPLE_TYPE(S5L8930XCDMAState, S5L8930X_CDMA)

typedef struct CDMAChannel {
    uint32_t ctrl;          /* CSR bits the guest wrote */
    uint32_t status;        /* CSR bits the device owns */
    uint32_t settings, fifo, remaining, desc;
    uint32_t end;           /* descriptor the last walk stopped at */
    uint32_t cur;           /* current descriptor (+0x14/+0x20 reads) */
    /* paced transfer in flight: its data descriptor's buffer and timing */
    uint32_t mar_base, mar_len, mar;
    int64_t pace_start, pace_ns;
    int pace_sink;
    uint32_t pace_flags, pace_next;
    /* recording: the queued command already filled ahead (its descriptor and buffer) */
    uint32_t prefilled, prefilled_buf;
    /*
     * Full duplex in place (see cdma_duplex_catchup): the command's samples
     * on the host (recording: from the microphone, not yet all in memory;
     * playing: taken from memory early, before the recording overwrote
     * them), and how many bytes of the command that covers. Playing keeps
     * the same for its next command, which it may not have started yet.
     */
    uint8_t *shadow, *nshadow;
    uint32_t shadow_size, nshadow_size;
    uint32_t done, ndone, nbuf;
    uint32_t sent;                  /* playing: bytes of the command handed over */
    bool inplace;                   /* recording into a playing channel's buffers */
} CDMAChannel;

typedef struct AESContext {
    uint32_t config;
    uint32_t iv[4];
    uint32_t key[8];
} AESContext;

struct S5L8930XCDMAState {
    SysBusDevice parent_obj;
    MemoryRegion dma_mr, aes_mr;
    uint64_t active;
    CDMAChannel ch[CDMA_CHANNELS];
    AESContext aes[AES_CONTEXTS];
    int pending_src;        /* started M2M channel awaiting its sink */
    qemu_irq irq[CDMA_CHANNELS];

    /* paced peripherals (audio): data is handed over, completion waits */
    struct {
        hwaddr fifo;
        CDMASinkFn fn;
        CDMASourceFn src;       /* a source (device to memory) instead */
        void *opaque;
    } sinks[4];
    int nsinks;
    QEMUTimer *done_timer[CDMA_CHANNELS];
    QEMUTimer *tick_timer[CDMA_CHANNELS];   /* in-place recording's steps; playing's */
};

/*
 * The device's hardware keys. The GID key is Apple's secret; the UID key is
 * per-device, so any fixed value makes a consistent "device". It must not
 * change between runs once a NAND image exists, since data-protection keys
 * on it are wrapped with it.
 */
static const uint8_t s5l_uid_key[32] = {
    0x69, 0x6f, 0x73, 0x36, 0x2d, 0x65, 0x6d, 0x75, 0x2d, 0x75, 0x69, 0x64,
    0x2d, 0x6b, 0x65, 0x79, 0x2d, 0x6e, 0x39, 0x30, 0x61, 0x70, 0x2d, 0x30,
    0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x31,
};

static void cdma_update_irq(S5L8930XCDMAState *s, int c)
{
    CDMAChannel *ch = &s->ch[c];

    qemu_set_irq(s->irq[c], (ch->status & CSR_DONE) && (ch->ctrl & CSR_IRQ_EN));
}

/* Walk a descriptor chain, calling fn for each data segment. */
typedef void (*SegFn)(S5L8930XCDMAState *s, int c, hwaddr addr, uint32_t len,
                      void *opaque);

/*
 * Walk a descriptor chain, calling fn for each data segment. Records where
 * the channel stops: AppleCDMA counts completed segments as
 * (current descriptor register - first descriptor) / 32.
 */
static void cdma_walk(S5L8930XCDMAState *s, int c, SegFn fn, void *opaque)
{
    hwaddr d = s->ch[c].desc;
    int n;

    for (n = 0; n < 4096 && d; n++) {
        uint32_t w[8];
        uint32_t kind;

        address_space_read(&address_space_memory, d, MEMTXATTRS_UNSPECIFIED,
                           w, sizeof(w));
        kind = w[1] & 0xff;
        if (kind == 0) {
            break;
        }
        if (kind == 2) {
            int ctx = (s->ch[c].ctrl >> 8) & 0xff;
            if (ctx && ctx < AES_CONTEXTS) {
                memcpy(s->aes[ctx].iv, &w[4], 16);
            }
        } else if (kind == 3 && w[3]) {
            if (fn) {
                fn(s, c, w[2], w[3], opaque);
            }
        } else {
            qemu_log_mask(LOG_UNIMP, "cdma: ch%d descriptor flags %#x\n",
                          c, w[1]);
        }
        if (w[1] & 0x100) {
            d = w[0];
            break;
        }
        d = w[0];
    }
    s->ch[c].end = d;
}

typedef struct Buf {
    uint8_t *data;
    size_t len, cap, pos;
} Buf;

static void gather(S5L8930XCDMAState *s, int c, hwaddr a, uint32_t len,
                   void *opaque)
{
    Buf *b = opaque;

    if (b->len + len > b->cap) {
        b->cap = MAX(b->cap * 2, b->len + len);
        b->data = g_realloc(b->data, b->cap);
    }
    address_space_read(&address_space_memory, a, MEMTXATTRS_UNSPECIFIED,
                       b->data + b->len, len);
    b->len += len;
}

static void scatter(S5L8930XCDMAState *s, int c, hwaddr a, uint32_t len,
                    void *opaque)
{
    Buf *b = opaque;
    uint32_t n = MIN(len, b->len - b->pos);

    address_space_write(&address_space_memory, a, MEMTXATTRS_UNSPECIFIED,
                        b->data + b->pos, n);
    b->pos += n;
}

static void aes_transform(AESContext *ctx, uint8_t *data, size_t len)
{
    AES_KEY k;
    uint8_t key[32], iv[16], prev[16];
    int bits;
    bool enc = ctx->config & (1u << 16);
    size_t off;
    int i;

    if (ctx->config & (1u << 20)) {
        bits = ((ctx->config >> 18) & 3) == 2 ? 256 :
               ((ctx->config >> 18) & 3) == 1 ? 192 : 128;
        memcpy(key, ctx->key, 32);
    } else {
        if (ctx->config & (1u << 21)) {
            qemu_log_mask(LOG_UNIMP, "cdma-aes: GID key requested\n");
        }
        bits = 256;
        memcpy(key, s5l_uid_key, 32);
    }
    memcpy(iv, ctx->iv, 16);
    if (enc) {
        AES_set_encrypt_key(key, bits, &k);
    } else {
        AES_set_decrypt_key(key, bits, &k);
    }
    for (off = 0; off + 16 <= len; off += 16) {
        uint8_t *blk = data + off;
        if (enc) {
            for (i = 0; i < 16; i++) {
                blk[i] ^= iv[i];
            }
            AES_encrypt(blk, blk, &k);
            memcpy(iv, blk, 16);
        } else {
            memcpy(prev, blk, 16);
            AES_decrypt(blk, blk, &k);
            for (i = 0; i < 16; i++) {
                blk[i] ^= iv[i];
            }
            memcpy(iv, prev, 16);
        }
    }
    memcpy(ctx->iv, iv, 16);
}

static void cdma_finish(S5L8930XCDMAState *s, int c)
{
    s->ch[c].status = (s->ch[c].status & ~(3u << 16)) | CSR_DONE;
    s->ch[c].remaining = 0;
    s->ch[c].cur = s->ch[c].end;
    s->ch[c].ctrl &= ~CSR_START;
    cdma_update_irq(s, c);
}

static void cdma_m2m(S5L8930XCDMAState *s, int src, int dst)
{
    Buf b = { 0 };
    int ctx = (s->ch[src].ctrl >> 8) & 0xff;

    cdma_walk(s, src, gather, &b);
    if (ctx && ctx < AES_CONTEXTS) {
        aes_transform(&s->aes[ctx], b.data, b.len);
    }
    cdma_walk(s, dst, scatter, &b);
    g_free(b.data);
    cdma_finish(s, src);
    cdma_finish(s, dst);
}

/*
 * Peripheral transfers. settings bit 1 = memory to peripheral; +0x08 is the
 * peripheral's FIFO register. Data goes through the FIFO a byte at a time,
 * the way the peripheral sees it. A peripheral-to-memory channel stays
 * running until data arrives: each byte a memory-to-peripheral channel
 * pushes into a device (a full-duplex SPI controller, say) pulls one byte
 * from that device's receive FIFO into any receive channel running on it.
 */
#define SETTINGS_TO_DEVICE  (1u << 1)

typedef struct RxState {
    Buf buf;
    uint32_t want;
} RxState;

static RxState rx_state[CDMA_CHANNELS];

static uint32_t desc_total(S5L8930XCDMAState *s, int c);

static void cdma_rx_byte(S5L8930XCDMAState *s, hwaddr tx_fifo)
{
    int c;

    for (c = 1; c < CDMA_CHANNELS; c++) {
        CDMAChannel *ch = &s->ch[c];
        RxState *rx = &rx_state[c];
        uint32_t v = 0;

        if (!rx->want || (ch->ctrl & CSR_M2M) ||
            (ch->settings & SETTINGS_TO_DEVICE) ||
            (ch->fifo & ~0xfffu) != (tx_fifo & ~0xfffu)) {
            continue;
        }
        address_space_read(&address_space_memory, ch->fifo,
                           MEMTXATTRS_UNSPECIFIED, &v, 4);
        if (rx->buf.len >= rx->buf.cap) {
            rx->buf.cap = MAX(64, rx->buf.cap * 2);
            rx->buf.data = g_realloc(rx->buf.data, rx->buf.cap);
        }
        rx->buf.data[rx->buf.len++] = v;
        if (rx->buf.len >= rx->want) {
            cdma_walk(s, c, scatter, &rx->buf);
            g_free(rx->buf.data);
            memset(rx, 0, sizeof(*rx));
            cdma_finish(s, c);
        }
    }
}

static void count_seg(S5L8930XCDMAState *s, int c, hwaddr a, uint32_t len,
                      void *opaque)
{
    *(uint32_t *)opaque += len;
}

static uint32_t desc_total(S5L8930XCDMAState *s, int c)
{
    uint32_t n = 0;

    cdma_walk(s, c, count_seg, &n);
    return n;
}

void s5l8930x_cdma_set_sink(DeviceState *dev, uint64_t fifo, CDMASinkFn fn,
                            void *opaque)
{
    S5L8930XCDMAState *s = S5L8930X_CDMA(dev);

    assert(s->nsinks < ARRAY_SIZE(s->sinks));
    s->sinks[s->nsinks].fifo = fifo;
    s->sinks[s->nsinks].fn = fn;
    s->sinks[s->nsinks].src = NULL;
    s->sinks[s->nsinks].opaque = opaque;
    s->nsinks++;
}

void s5l8930x_cdma_set_source(DeviceState *dev, uint64_t fifo,
                              CDMASourceFn fn, void *opaque)
{
    S5L8930XCDMAState *s = S5L8930X_CDMA(dev);

    assert(s->nsinks < ARRAY_SIZE(s->sinks));
    s->sinks[s->nsinks].fifo = fifo;
    s->sinks[s->nsinks].fn = NULL;
    s->sinks[s->nsinks].src = fn;
    s->sinks[s->nsinks].opaque = opaque;
    s->nsinks++;
}

/* how long len bytes of the channel's stream take, at its device's rate */
static int64_t cdma_pace(S5L8930XCDMAState *s, int i, size_t len)
{
    return s->sinks[i].src ? s->sinks[i].src(s->sinks[i].opaque, NULL, len)
                           : s->sinks[i].fn(s->sinks[i].opaque, NULL, len);
}

typedef struct DoneTimer {
    S5L8930XCDMAState *s;
    int c;
} DoneTimer;

/*
 * Streaming peripherals (audio). The channel works through its command queue
 * one data command at a time, at the peripheral's rate, as the hardware
 * does:
 *
 * - Playing, each command's buffer is read as its playing time passes, not
 *   when it starts. The audio server writes samples just ahead of the
 *   playback position, and refills the start of its buffer while the end
 *   still plays, so a copy taken early (or one taken for a whole batch at
 *   its end) is the wrong audio. Samples go to the peripheral every
 *   CDMA_PLAY_TICK as their time passes (cdma_play_tick): handed over only
 *   at the end of each 4096-byte command, a sample waited up to 23 ms more
 *   on its way to the Mac.
 * - Recording, the opposite: each command's buffer is written when it
 *   starts. The audio server reads samples just behind the position (MAR,
 *   which moves through the buffer with time), so a buffer written only at
 *   its end gave it the previous lap of its ring for most of each command:
 *   recordings were a patchwork of new and old audio, crackling at every
 *   seam.
 * - Bit 8 of a command's flags asks for an interrupt when it completes; the
 *   channel carries on into the next data command either way. The audio
 *   driver queues 16 x 4096-byte commands with only the last one flagged,
 *   and appends more while the channel runs.
 * - The channel stops at the end marker (kind 0). START written while it runs
 *   (the driver's "kick" after queueing) changes nothing.
 * - +0x14 names the command in progress and +0x10 (MAR) moves through its
 *   buffer: AppleCDMA's stop path checks one against the other.
 */

/* Where the command in progress has got to (MAR), from the time played. */
static uint32_t cdma_paced_mar(S5L8930XCDMAState *s, int c)
{
    CDMAChannel *ch = &s->ch[c];

    if (timer_pending(s->done_timer[c]) && ch->pace_ns > 0) {
        int64_t t = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - ch->pace_start;
        uint64_t done = (uint64_t)ch->mar_len * MIN(t, ch->pace_ns) / ch->pace_ns;
        ch->mar = ch->mar_base + (uint32_t)done;
    }
    return ch->mar;
}

/* the first data command at or after descriptor @d, or 0 (end marker first) */
static uint32_t cdma_next_data(uint32_t d, uint32_t *w)
{
    for (int n = 0; n < 256 && d; n++) {
        address_space_read(&address_space_memory, d, MEMTXATTRS_UNSPECIFIED,
                           w, 8 * sizeof(*w));
        if ((w[1] & 0xff) == 3 && w[3]) {
            return d;
        }
        if ((w[1] & 0xff) == 0) {
            return 0;
        }
        d = w[0];
    }
    return 0;
}

/* recording: @len bytes from the peripheral into the buffer at @buf */
static void cdma_record(S5L8930XCDMAState *s, int sink, uint32_t buf, uint32_t len)
{
    g_autofree uint8_t *data = g_malloc0(len);

    s->sinks[sink].src(s->sinks[sink].opaque, data, len);
    address_space_write(&address_space_memory, buf, MEMTXATTRS_UNSPECIFIED,
                        data, len);
}

/*
 * Full duplex in place. With both directions running (an app that plays
 * and records: Voice Memos, Talking Tom, PlayAndRecord), the audio server
 * gives the receive and transmit channels the same ring of buffers. On the
 * phone one I2S clock moves both: each sample is played from memory and
 * the microphone's sample written over it in the same instant. The server
 * writes output a little ahead of that position and reads input a little
 * behind it.
 *
 * Whole-command steps can't share a buffer like that. Recording a command
 * at its start (and the next one ahead) put the microphone over output not
 * yet played, which then went to the speaker, and the server's output for
 * the next command (silence) over input not yet read: recordings were 70%
 * zeros, a chop every 23 ms. So an in-place recording writes its command
 * gradually, CDMA_DUPLEX_LEAD ahead of the position, every
 * CDMA_DUPLEX_TICK; and before it overwrites samples a playing channel
 * hasn't taken yet, that channel takes them (into its shadow).
 */
#define CDMA_DUPLEX_TICK_NS     1000000         /* 1 ms */
#define CDMA_DUPLEX_LEAD_US     2000

static int64_t cdma_cached_duplex_tick_ns = -1;
static int64_t cdma_cached_duplex_lead_ns = -1;
static int64_t cdma_cached_play_tick_ns = -1;
static int cdma_env_duplex_debug = -1;
static int cdma_env_no_duplex = -1;
static int cdma_env_audio_debug = -1;
static int cdma_env_cdma_debug = -1;

static void cdma_init_env(void)
{
    if (likely(cdma_cached_play_tick_ns >= 0)) {
        return;
    }
    const char *e = getenv("CDMA_DUPLEX_TICK_US");
    cdma_cached_duplex_tick_ns = e ? atoi(e) * 1000LL : CDMA_DUPLEX_TICK_NS;
    e = getenv("CDMA_DUPLEX_LEAD_US");
    cdma_cached_duplex_lead_ns = (e ? atoi(e) : CDMA_DUPLEX_LEAD_US) * 1000LL;
    e = getenv("CDMA_PLAY_TICK_US");
    cdma_cached_play_tick_ns = e ? MAX(atoi(e), 100) * 1000LL : 2000000;
    cdma_env_duplex_debug = getenv("CDMA_DUPLEX_DEBUG") != NULL;
    cdma_env_no_duplex = getenv("CDMA_NO_DUPLEX") != NULL;
    cdma_env_audio_debug = getenv("AUDIO_DEBUG") != NULL;
    cdma_env_cdma_debug = getenv("CDMA_DEBUG") != NULL;
}

static inline int64_t cdma_duplex_tick_ns(void)
{
    cdma_init_env();
    return cdma_cached_duplex_tick_ns;
}

static inline int64_t cdma_duplex_lead_ns(void)
{
    cdma_init_env();
    return cdma_cached_duplex_lead_ns;
}

static uint8_t *cdma_shadow(uint8_t **p, uint32_t *size, uint32_t len)
{
    if (*size < len) {
        *p = g_realloc(*p, len);
        *size = len;
    }
    return *p;
}

/* bytes of the command in progress whose time has come, by @now */
static uint32_t cdma_paced_bytes(CDMAChannel *ch, int64_t now)
{
    int64_t t = now - ch->pace_start;

    if (t <= 0 || ch->pace_ns <= 0) {
        return 0;
    }
    if (t >= ch->pace_ns) {
        return ch->mar_len;
    }
    return ((uint64_t)ch->mar_len * t / ch->pace_ns) & ~3u;
}

/* playing channel @t takes its samples in [lo, hi) from memory now */
static void cdma_take_early(S5L8930XCDMAState *s, CDMAChannel *t,
                            uint32_t lo, uint32_t hi)
{
    uint32_t base = t->mar_base, len = t->mar_len;

    if (lo < base + len && hi > base && hi - base > t->done) {
        uint32_t to = MIN(hi - base, len);

        cdma_shadow(&t->shadow, &t->shadow_size, len);
        address_space_read(&address_space_memory, base + t->done,
                           MEMTXATTRS_UNSPECIFIED, t->shadow + t->done,
                           to - t->done);
        t->done = to;
    }
    if (t->nbuf && lo < t->nbuf + len && hi > t->nbuf &&
        hi - t->nbuf > t->ndone) {
        /* the command it plays next (queued buffers are all one size) */
        uint32_t to = MIN(hi - t->nbuf, len);

        cdma_shadow(&t->nshadow, &t->nshadow_size, len);
        address_space_read(&address_space_memory, t->nbuf + t->ndone,
                           MEMTXATTRS_UNSPECIFIED, t->nshadow + t->ndone,
                           to - t->ndone);
        t->ndone = to;
    }
}

/*
 * Whether @buf is in a playing channel's ring (its command, or one it has
 * queued). The two directions needn't be in step: a receive channel that
 * ran out of commands at the start and was restarted trails the transmit
 * one by however long that took (30 ms seen), which is fine on the phone,
 * as each side moves through the shared ring at its own position.
 */
static bool cdma_shared_ring(S5L8930XCDMAState *s, uint32_t buf)
{
    for (int c = 0; c < CDMA_CHANNELS; c++) {
        CDMAChannel *t = &s->ch[c];
        uint32_t d, w[8];

        if (!timer_pending(s->done_timer[c]) || s->sinks[t->pace_sink].src ||
            !s->sinks[t->pace_sink].fn) {
            continue;
        }
        if (t->mar_base == buf) {
            return true;
        }
        d = t->pace_next;
        for (int n = 0; n < 64 && (d = cdma_next_data(d, w)); n++) {
            if (w[2] == buf) {
                return true;
            }
            d = w[0];
        }
    }
    return false;
}

#define CDMA_PLAY_TICK_NS       2000000         /* 2 ms */

static inline int64_t cdma_play_tick_ns(void)
{
    cdma_init_env();
    return cdma_cached_play_tick_ns;
}

/*
 * Playing channel @c: hand the peripheral the samples whose time has come
 * by @now (taken from memory now, or earlier by cdma_take_early)
 */
static void cdma_play_upto(S5L8930XCDMAState *s, int c, uint32_t to)
{
    CDMAChannel *ch = &s->ch[c];
    uint8_t *buf;

    if (to <= ch->sent) {
        return;
    }
    buf = cdma_shadow(&ch->shadow, &ch->shadow_size, ch->mar_len);
    if (ch->done < to) {
        address_space_read(&address_space_memory, ch->mar_base + ch->done,
                           MEMTXATTRS_UNSPECIFIED, buf + ch->done, to - ch->done);
        ch->done = to;
    }
    s->sinks[ch->pace_sink].fn(s->sinks[ch->pace_sink].opaque, buf + ch->sent,
                               to - ch->sent);
    ch->sent = to;
}

/* in-place recording @c: write its samples up to the lead (all, at the end) */
static void cdma_duplex_catchup(S5L8930XCDMAState *s, int c, int64_t now)
{
    CDMAChannel *ch = &s->ch[c];
    uint32_t to = cdma_paced_bytes(ch, now + cdma_duplex_lead_ns());

    if (!ch->inplace || to <= ch->done) {
        return;
    }
    cdma_init_env();
    if (unlikely(cdma_env_duplex_debug)) {          /* how far behind it ran */
        static int64_t since;
        static uint32_t calls, worst;
        uint32_t pos = cdma_paced_bytes(ch, now);

        calls++;
        if (pos > ch->done) {
            worst = MAX(worst, (pos - ch->done) / 4);
        }
        if (now - since >= NANOSECONDS_PER_SECOND) {
            qemu_log("duplex: %u catch-ups/s, written as much as %u frames "
                     "behind the position\n", calls, worst);
            since = now;
            calls = worst = 0;
        }
    }
    for (int i = 0; i < CDMA_CHANNELS; i++) {
        CDMAChannel *t = &s->ch[i];

        if (i != c && timer_pending(s->done_timer[i]) &&
            !s->sinks[t->pace_sink].src && s->sinks[t->pace_sink].fn) {
            cdma_take_early(s, t, ch->mar_base + ch->done, ch->mar_base + to);
        }
    }
    address_space_write(&address_space_memory, ch->mar_base + ch->done,
                        MEMTXATTRS_UNSPECIFIED, ch->shadow + ch->done,
                        to - ch->done);
    ch->done = to;
}

static bool cdma_playing(S5L8930XCDMAState *s, int c)
{
    CDMAChannel *ch = &s->ch[c];

    return timer_pending(s->done_timer[c]) && !s->sinks[ch->pace_sink].src &&
           s->sinks[ch->pace_sink].fn;
}

static void cdma_tick_timer(void *opaque)
{
    DoneTimer *t = opaque;
    CDMAChannel *ch = &t->s->ch[t->c];
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (ch->inplace && timer_pending(t->s->done_timer[t->c])) {
        cdma_duplex_catchup(t->s, t->c, now);
        timer_mod(t->s->tick_timer[t->c], now + cdma_duplex_tick_ns());
    } else if (cdma_playing(t->s, t->c)) {
        cdma_play_upto(t->s, t->c, cdma_paced_bytes(ch, now));
        timer_mod(t->s->tick_timer[t->c], now + cdma_play_tick_ns());
    }
}

/* Start the data command at ch->desc, or go idle at the end marker. */
static void cdma_paced_next(S5L8930XCDMAState *s, int c, int64_t when)
{
    CDMAChannel *ch = &s->ch[c];
    uint32_t w[8];
    int n;

    for (n = 0; n < 256 && ch->desc; n++) {
        address_space_read(&address_space_memory, ch->desc,
                           MEMTXATTRS_UNSPECIFIED, w, sizeof(w));
        if ((w[1] & 0xff) == 3 && w[3]) {
            ch->cur = ch->desc;
            ch->mar_base = ch->mar = w[2];
            ch->mar_len = w[3];
            ch->pace_flags = w[1];
            ch->pace_next = w[0];
            ch->pace_ns = cdma_pace(s, ch->pace_sink, w[3]);
            ch->pace_start = when;
            if (!s->sinks[ch->pace_sink].src) {
                /* playing: what was taken early for this buffer, if any */
                uint32_t nw[8];

                ch->done = 0;
                if (ch->nbuf == w[2] && ch->ndone) {
                    cdma_shadow(&ch->shadow, &ch->shadow_size, w[3]);
                    memcpy(ch->shadow, ch->nshadow, MIN(ch->ndone, w[3]));
                    ch->done = MIN(ch->ndone, w[3]);
                }
                ch->ndone = 0;
                ch->sent = 0;
                ch->nbuf = cdma_next_data(w[0], nw) ? nw[2] : 0;
                if (!timer_pending(s->tick_timer[c])) {
                    timer_mod(s->tick_timer[c], when + cdma_play_tick_ns());
                }
            } else if (cdma_shared_ring(s, w[2]) &&
                       (cdma_init_env(), !cdma_env_no_duplex)) {
                /* recording in place: written gradually (above) */
                ch->inplace = true;
                ch->prefilled = ch->prefilled_buf = 0;
                ch->done = 0;
                s->sinks[ch->pace_sink].src(s->sinks[ch->pace_sink].opaque,
                    cdma_shadow(&ch->shadow, &ch->shadow_size, w[3]), w[3]);
                cdma_duplex_catchup(s, c, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
                timer_mod(s->tick_timer[c], qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                          cdma_duplex_tick_ns());
            } else if (s->sinks[ch->pace_sink].src) {
                ch->inplace = false;
                /*
                 * Recording: this command's samples, and the next queued
                 * command's too, so the audio server (reading behind the
                 * position it predicts from its own clock) finds new audio
                 * even when this timer fires late. Each buffer is written
                 * once, in order.
                 */
                uint32_t nw[8], nd;

                if (ch->prefilled != ch->desc || ch->prefilled_buf != w[2]) {
                    cdma_record(s, ch->pace_sink, w[2], w[3]);
                }
                ch->prefilled = ch->prefilled_buf = 0;
                nd = cdma_next_data(w[0], nw);
                if (nd && nd != ch->desc) {
                    cdma_record(s, ch->pace_sink, nw[2], nw[3]);
                    ch->prefilled = nd;
                    ch->prefilled_buf = nw[2];
                }
            }
            timer_mod(s->done_timer[c], when + ch->pace_ns);
            cdma_init_env();
            if (unlikely(cdma_env_audio_debug)) {
                qemu_log("audio: ch%d cmd %#x buf %#x len %u flags %#x at %.3f ms\n",
                         c, ch->desc, w[2], w[3], w[1], when / 1e6);
            }
            return;
        }
        if ((w[1] & 0xff) == 0) {
            break;                              /* end marker: idle */
        }
        ch->desc = w[0];                        /* skip non-data commands */
    }
    ch->cur = ch->desc;
    ch->prefilled = ch->prefilled_buf = 0;
    ch->inplace = false;
    ch->nbuf = ch->ndone = 0;
    ch->status &= ~(3u << 16);                  /* not running */
    ch->ctrl &= ~CSR_START;
    cdma_update_irq(s, c);
}

static void cdma_done_timer(void *opaque)
{
    DoneTimer *t = opaque;
    S5L8930XCDMAState *s = t->s;
    int c = t->c;
    CDMAChannel *ch = &s->ch[c];
    if (s->sinks[ch->pace_sink].src) {
        /*
         * recorded: written when the command started (cdma_paced_next), or
         * in place, gradually: the rest now
         */
        cdma_duplex_catchup(s, c, ch->pace_start + ch->pace_ns);
    } else {
        /*
         * This command has played: hand the peripheral the rest of its
         * samples, those taken early (in place, before a recording
         * overwrote them) and the rest from memory now.
         */
        cdma_play_upto(s, c, ch->mar_len);
    }
    ch->mar = ch->mar_base + ch->mar_len;
    if (ch->pace_flags & 0x100) {               /* interrupt on completion */
        ch->status |= CSR_DONE;
        cdma_update_irq(s, c);
    }
    ch->desc = ch->pace_next;
    /* back to back: the next command starts where this one ended */
    cdma_paced_next(s, c, ch->pace_start + ch->pace_ns);
}

static void cdma_peripheral(S5L8930XCDMAState *s, int c)
{
    CDMAChannel *ch = &s->ch[c];
    int i;

    for (i = 0; i < s->nsinks; i++) {
        bool to_device = ch->settings & SETTINGS_TO_DEVICE;

        if (s->sinks[i].fifo == ch->fifo && to_device == !s->sinks[i].src) {
            if (timer_pending(s->done_timer[c])) {
                return;                         /* running: a kick, no-op */
            }
            ch->pace_sink = i;
            cdma_paced_next(s, c, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
            return;
        }
    }

    if (ch->settings & SETTINGS_TO_DEVICE) {
        Buf b = { 0 };
        size_t i;

        cdma_walk(s, c, gather, &b);
        for (i = 0; i < b.len; i++) {
            uint32_t v = b.data[i];
            address_space_write(&address_space_memory, ch->fifo,
                                MEMTXATTRS_UNSPECIFIED, &v, 4);
            cdma_rx_byte(s, ch->fifo);
        }
        g_free(b.data);
        cdma_finish(s, c);
    } else {
        RxState *rx = &rx_state[c];

        g_free(rx->buf.data);
        memset(rx, 0, sizeof(*rx));
        rx->want = desc_total(s, c);
        if (!rx->want) {
            cdma_finish(s, c);
        }
    }
}

static void cdma_start(S5L8930XCDMAState *s, int c)
{
    CDMAChannel *ch = &s->ch[c];

    if (timer_pending(s->done_timer[c])) {
        return;     /* a streaming channel is already running: just a kick */
    }

    ch->status = (ch->status & ~(3u << 16) & ~CSR_DONE) | CSR_RUNNING;
    if (!(ch->ctrl & CSR_M2M)) {
        cdma_init_env();
        if (unlikely(cdma_env_cdma_debug)) {
            qemu_log("cdma: ch%d start settings=%#x fifo=%#x\n",
                     c, ch->settings, ch->fifo);
        }
        cdma_peripheral(s, c);
        return;
    }
    if (s->pending_src < 0) {
        s->pending_src = c;
        return;
    }
    {
        int src = s->pending_src;
        s->pending_src = -1;
        cdma_m2m(s, src, c);
    }
}

static uint64_t cdma_read_(void *opaque, hwaddr off, unsigned size);

static uint64_t cdma_read(void *opaque, hwaddr off, unsigned size)
{
    uint64_t v = cdma_read_(opaque, off, size);

    cdma_init_env();
    if (unlikely(cdma_env_audio_debug) && (off >> 12) >= 26 && (off >> 12) <= 27) {
        qemu_log("audio: R ch%d+%#x -> %#x\n", (int)(off >> 12), (unsigned)(off & 0xfff),
                 (unsigned)v);
    }
    return v;
}

static uint64_t cdma_read_(void *opaque, hwaddr off, unsigned size)
{
    S5L8930XCDMAState *s = opaque;
    int c = off >> 12;
    CDMAChannel *ch;

    if (c == 0) {
        switch (off) {
        case 0x10: return (uint32_t)s->active;
        case 0x14: return (uint32_t)(s->active >> 32);
        default:   return 0;
        }
    }
    if (c >= CDMA_CHANNELS) {
        return 0;
    }
    ch = &s->ch[c];
    switch (off & 0xfff) {
    case 0x00: return (ch->ctrl & 0xffff) | ch->status;
    case 0x04: return ch->settings;
    case 0x08: return ch->fifo;
    case 0x0c: return ch->remaining;
    case 0x10: return cdma_paced_mar(s, c);
    case 0x14:
    case 0x20: return ch->cur;
    default:   return 0;
    }
}

static void cdma_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    S5L8930XCDMAState *s = opaque;
    int c = off >> 12;
    CDMAChannel *ch;

    cdma_init_env();
    if (unlikely(cdma_env_audio_debug) && (c == 26 || c == 27)) {
        qemu_log("audio: W ch%d+%#x <- %#x at %.3f ms (desc %#x cur %#x end %#x "
                 "pending %d)\n", c, (unsigned)(off & 0xfff), (unsigned)val,
                 qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e6, s->ch[c].desc,
                 s->ch[c].cur, s->ch[c].end, timer_pending(s->done_timer[c]));
    }

    if (c == 0) {
        switch (off) {
        case 0x00: s->active |= val; break;
        case 0x04: s->active |= val << 32; break;
        case 0x08: s->active &= ~val; break;
        case 0x0c: s->active &= ~(val << 32); break;
        }
        return;
    }
    if (c >= CDMA_CHANNELS) {
        return;
    }
    ch = &s->ch[c];
    switch (off & 0xfff) {
    case 0x00:
        if (val & CSR_DONE) {                   /* acknowledge */
            ch->status &= ~CSR_DONE;
        }
        if (val & CSR_ERROR) {
            ch->status &= ~CSR_ERROR;
        }
        if ((val & 0xffff) == 0 && (val & (CSR_DONE | CSR_ERROR))) {
            cdma_update_irq(s, c);
            break;
        }
        if ((val & (CSR_ABORT | CSR_PAUSE)) && timer_pending(s->done_timer[c])) {
            cdma_paced_mar(s, c);           /* freeze the position */
            timer_del(s->done_timer[c]);
        }
        if (val & CSR_ABORT) {
            ch->prefilled = ch->prefilled_buf = 0;
            ch->inplace = false;
            ch->nbuf = ch->ndone = 0;
            ch->status &= ~(3u << 16);
            if (s->pending_src == c) {
                s->pending_src = -1;
            }
        }
        ch->ctrl = val & 0xffff;
        /*
         * Pause: AppleCDMA sets bit 2 and spins, interrupts off, until
         * bit 21 reports the channel halted. Transfers here are instant, so
         * halting is too.
         */
        if (val & CSR_PAUSE) {
            ch->status = (ch->status & ~(3u << 16)) | CSR_PAUSED;
        } else {
            ch->status &= ~CSR_PAUSED;
        }
        /*
         * AppleCDMA pauses with a read-modify-write that keeps START set;
         * that is not a new transfer.
         */
        if ((val & CSR_START) && !(val & CSR_PAUSE)) {
            cdma_start(s, c);
        }
        cdma_update_irq(s, c);
        break;
    case 0x04: ch->settings = val; break;
    case 0x08: ch->fifo = val; break;
    case 0x0c: ch->remaining = val; break;
    case 0x14: ch->desc = ch->cur = val; break;
    }
}

static uint64_t aes_read(void *opaque, hwaddr off, unsigned size)
{
    S5L8930XCDMAState *s = opaque;
    int c = off >> 12;
    hwaddr r = off & 0xfff;

    if (c == 0 || c >= AES_CONTEXTS) {
        return 0;               /* hardware keys enabled */
    }
    if (r == 0) {
        return s->aes[c].config;
    }
    if (r >= 0x10 && r < 0x20) {
        return s->aes[c].iv[(r - 0x10) / 4];
    }
    return 0;                   /* keys are write-only */
}

static void aes_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    S5L8930XCDMAState *s = opaque;
    int c = off >> 12;
    hwaddr r = off & 0xfff;

    if (c == 0 || c >= AES_CONTEXTS) {
        return;
    }
    if (r == 0) {
        s->aes[c].config = val;
    } else if (r >= 0x10 && r < 0x20) {
        s->aes[c].iv[(r - 0x10) / 4] = val;
    } else if (r >= 0x20 && r < 0x40) {
        s->aes[c].key[(r - 0x20) / 4] = val;
    }
}

static const MemoryRegionOps cdma_ops = {
    .read = cdma_read, .write = cdma_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4, .valid.max_access_size = 4,
};

static const MemoryRegionOps aes_ops = {
    .read = aes_read, .write = aes_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4, .valid.max_access_size = 4,
};

static void s5l8930x_cdma_reset(DeviceState *dev)
{
    S5L8930XCDMAState *s = S5L8930X_CDMA(dev);

    s->active = 0;
    for (int i = 0; i < CDMA_CHANNELS; i++) {
        g_free(s->ch[i].shadow);
        g_free(s->ch[i].nshadow);
    }
    memset(s->ch, 0, sizeof(s->ch));
    memset(s->aes, 0, sizeof(s->aes));
    s->pending_src = -1;
}

static void s5l8930x_cdma_init(Object *obj)
{
    S5L8930XCDMAState *s = S5L8930X_CDMA(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);
    int i;

    memory_region_init_io(&s->dma_mr, obj, &cdma_ops, s, "cdma",
                          CDMA_CHANNELS << 12);
    memory_region_init_io(&s->aes_mr, obj, &aes_ops, s, "cdma-aes",
                          AES_CONTEXTS << 12);
    sysbus_init_mmio(sbd, &s->dma_mr);
    sysbus_init_mmio(sbd, &s->aes_mr);
    for (i = 0; i < CDMA_CHANNELS; i++) {
        DoneTimer *t = g_new(DoneTimer, 1);

        sysbus_init_irq(sbd, &s->irq[i]);
        t->s = s;
        t->c = i;
        s->done_timer[i] = timer_new_ns(QEMU_CLOCK_VIRTUAL, cdma_done_timer, t);
        s->tick_timer[i] = timer_new_ns(QEMU_CLOCK_VIRTUAL, cdma_tick_timer, t);
    }
    s->pending_src = -1;
}

static void s5l8930x_cdma_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    device_class_set_legacy_reset(dc, s5l8930x_cdma_reset);
}

static const TypeInfo s5l8930x_cdma_info = {
    .name          = TYPE_S5L8930X_CDMA,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(S5L8930XCDMAState),
    .instance_init = s5l8930x_cdma_init,
    .class_init    = s5l8930x_cdma_class_init,
};

static void s5l8930x_cdma_register_types(void)
{
    type_register_static(&s5l8930x_cdma_info);
}

type_init(s5l8930x_cdma_register_types)
