/*
 * audioprobe: logs the audio session's current hardware settings (sample
 * rate, IO buffer duration, output latency, category) from inside an app,
 * every 5 s for a minute. Copy audioprobe.dylib to inject-<process>.dylib.
 */
#include <stddef.h>
#include <stdint.h>
#include "emu.h"

int AudioSessionGetProperty(uint32_t id, uint32_t *size, void *data);
int AudioSessionInitialize(void *runloop, const void *mode, void *listener, void *data);
int snprintf(char *str, size_t size, const char *format, ...);
struct dispatch_queue_s;
extern struct dispatch_queue_s _dispatch_main_q;
uint64_t dispatch_time(uint64_t when, int64_t delta);
void dispatch_after_f(uint64_t when, struct dispatch_queue_s *q, void *ctx,
                      void (*work)(void *));

static float fprop(uint32_t id)
{
    float f = -1;
    uint32_t n = sizeof(f);

    return AudioSessionGetProperty(id, &n, &f) ? -1 : f;
}

static double dprop(uint32_t id)
{
    double d = -1;
    uint32_t n = sizeof(d);

    return AudioSessionGetProperty(id, &n, &d) ? -1 : d;
}

static void probe(void *ctx)
{
    uintptr_t left = (uintptr_t)ctx;
    uint32_t cat = 0, n = 4;
    char buf[200];

    uint32_t in_ch = 0, out_ch = 0, avail = 0;
    static int inited;

    if (!inited) {
        inited = 1;
        AudioSessionInitialize(NULL, NULL, NULL, NULL);   /* fails harmlessly if done */
    }

    AudioSessionGetProperty('acat', &n, &cat);
    n = 4; AudioSessionGetProperty('chic', &n, &in_ch);   /* input channels */
    n = 4; AudioSessionGetProperty('choc', &n, &out_ch);  /* output channels */
    n = 4; AudioSessionGetProperty('aiav', &n, &avail);   /* input available */
    snprintf(buf, sizeof(buf), "audioprobe: rate %.0f, IO buffer %.4f s, "
             "output latency %.4f s, input latency %.4f s, channels in %u out %u, "
             "input available %u, category %.4s\n", dprop('chsr'),
             fprop('chbd'), fprop('cou#'), fprop('cilt'), in_ch, out_ch, avail,
             (char *)&cat);
    emu_log(buf);
    if (left > 1) {
        dispatch_after_f(dispatch_time(0, 2000000000LL), &_dispatch_main_q,
                         (void *)(left - 1), probe);
    }
}

__attribute__((constructor))
static void audioprobe_init(void)
{
    dispatch_after_f(dispatch_time(0, 5000000000LL), &_dispatch_main_q,
                     (void *)12, probe);
}
