/*
 * recprobe: records 8 s of raw 16-bit mono 44.1 kHz audio through iOS's own
 * input path (an audio session for recording, an AudioQueue) and streams
 * the samples to the host log as hex ("recprobe: SEQ HEX"), to compare with
 * what the emulated microphone delivered (I2S_DUMP, I2S_MIC_FILE). Copy
 * helpers/recprobe.dylib to helpers/inject-<process>.dylib.
 */
#include <stddef.h>
#include <stdint.h>
#include "emu.h"

typedef struct {
    double rate;
    uint32_t format, flags, bytes_per_packet, frames_per_packet, bytes_per_frame,
             channels, bits, reserved;
} ASBD;
typedef struct {
    uint32_t capacity;
    void *data;
    uint32_t size;
    void *user;
    uint32_t pd_capacity;
    void *pd;
    uint32_t pd_count;
} AQBuffer;
typedef void (*InputCB)(void *user, void *q, AQBuffer *b, const void *ts,
                        uint32_t n, const void *pd);

void *dlopen(const char *path, int mode);
void *dlsym(void *h, const char *name);
int snprintf(char *str, size_t size, const char *format, ...);
struct dispatch_queue_s;
extern struct dispatch_queue_s _dispatch_main_q;
uint64_t dispatch_time(uint64_t when, int64_t delta);
void dispatch_after_f(uint64_t when, struct dispatch_queue_s *q, void *ctx,
                      void (*work)(void *));

static int (*session_init)(void *, const void *, void *, void *);
static int (*session_set)(uint32_t, uint32_t, const void *);
static int (*session_active)(uint8_t);
static int (*aq_new_input)(const ASBD *, InputCB, void *, void *, const void *,
                           uint32_t, void **);
static int (*aq_alloc)(void *, uint32_t, AQBuffer **);
static int (*aq_enqueue)(void *, AQBuffer *, uint32_t, const void *);
static int (*aq_start)(void *, const void *);
static int (*aq_stop)(void *, uint8_t);

static void *queue;
static uint32_t seq, total;
static volatile int running;

static void input(void *user, void *q, AQBuffer *b, const void *ts, uint32_t n,
                  const void *pd)
{
    static const char hex[] = "0123456789abcdef";
    static char line[3200];
    const uint8_t *p = b->data;

    for (uint32_t off = 0; off < b->size; off += 1500) {
        uint32_t len = b->size - off < 1500 ? b->size - off : 1500;
        int k = snprintf(line, sizeof(line), "recprobe: %u ", seq++);

        for (uint32_t i = 0; i < len; i++) {
            line[k++] = hex[p[off + i] >> 4];
            line[k++] = hex[p[off + i] & 15];
        }
        line[k++] = '\n';
        line[k] = 0;
        emu_log(line);
    }
    total += b->size;
    if (running) {
        aq_enqueue(q, b, 0, NULL);
    }
}

static void stop(void *ctx)
{
    char buf[80];

    running = 0;
    aq_stop(queue, 1);
    snprintf(buf, sizeof(buf), "recprobe: done, %u bytes\n", total);
    emu_log(buf);
}

static void start(void *ctx)
{
    void *at = dlopen("/System/Library/Frameworks/AudioToolbox.framework/AudioToolbox", 1);
    ASBD f = { 44100, 0x6c70636d /* 'lpcm' */, 4 | 8, 2, 1, 2, 1, 16, 0 };
    uint32_t cat = 0x72656361;      /* 'reca': RecordAudio */
    char buf[96];
    int r;

    if (!at) {
        emu_log("recprobe: no AudioToolbox\n");
        return;
    }
    session_init = dlsym(at, "AudioSessionInitialize");
    session_set = dlsym(at, "AudioSessionSetProperty");
    session_active = dlsym(at, "AudioSessionSetActive");
    aq_new_input = dlsym(at, "AudioQueueNewInput");
    aq_alloc = dlsym(at, "AudioQueueAllocateBuffer");
    aq_enqueue = dlsym(at, "AudioQueueEnqueueBuffer");
    aq_start = dlsym(at, "AudioQueueStart");
    aq_stop = dlsym(at, "AudioQueueStop");
    session_init(NULL, NULL, NULL, NULL);
    session_set(0x61636174 /* 'acat' */, 4, &cat);
    session_active(1);
    r = aq_new_input(&f, input, NULL, NULL, NULL, 0, &queue);
    for (int i = 0; i < 4 && !r; i++) {
        AQBuffer *b;

        aq_alloc(queue, 4410 * 2, &b);
        aq_enqueue(queue, b, 0, NULL);
    }
    running = 1;
    r = r ? r : aq_start(queue, NULL);
    snprintf(buf, sizeof(buf), "recprobe: recording, status %d\n", r);
    emu_log(buf);
    dispatch_after_f(dispatch_time(0, 8000000000LL), &_dispatch_main_q, NULL, stop);
}

__attribute__((constructor))
static void recprobe_init(void)
{
    dispatch_after_f(dispatch_time(0, 4000000000LL), &_dispatch_main_q, NULL, start);
}
