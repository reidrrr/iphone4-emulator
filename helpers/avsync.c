/*
 * AV Sync: a test app for audio/video sync (tools/mkavsync.sh builds
 * work/state/AVSync.ipa; tools/avsync.sh measures with it). Built into
 * helpers/testapp/main.c's app in place of the GL test.
 *
 * A black OpenGL ES view, drawn from a CADisplayLink as games draw, flashes
 * white for 100 ms once a second; on the same tick a click starts: 5 ms of
 * a 2 kHz square wave, through RemoteIO (as games play sound, themselves or
 * through OpenAL), in the media playback category, so the ring/silent
 * switch doesn't mute it. The emulator times both at each stage
 * (util/avsync.c).
 */
#include <stddef.h>
#include <stdint.h>
#include "emu.h"

typedef void *id;
typedef void *SEL;
typedef void *Class;
typedef struct { float x, y, w, h; } CGRect;

id objc_getClass(const char *name);
SEL sel_registerName(const char *name);
id objc_msgSend(id self, SEL op, ...);
Class objc_allocateClassPair(Class super, const char *name, size_t extra);
int class_addMethod(Class c, SEL name, void (*imp)(void), const char *types);
void objc_registerClassPair(Class c);
void *dlopen(const char *path, int mode);
void *dlsym(void *h, const char *name);
int snprintf(char *str, size_t size, const char *format, ...);
extern const void *kCFRunLoopCommonModes;

#define MSG(ret, ...) ((ret (*)(id, SEL, ##__VA_ARGS__))objc_msgSend)
#define S(name) sel_registerName(name)

static void (*glGenFramebuffers)(int, unsigned *);
static void (*glBindFramebuffer)(unsigned, unsigned);
static void (*glGenRenderbuffers)(int, unsigned *);
static void (*glBindRenderbuffer)(unsigned, unsigned);
static void (*glFramebufferRenderbuffer)(unsigned, unsigned, unsigned, unsigned);
static void (*glClearColor)(float, float, float, float);
static void (*glClear)(unsigned);
static void (*glViewport)(int, int, int, int);

static id ctx;
static unsigned frame;

/* ---- sound ---- */

typedef struct {
    double rate;
    uint32_t format, flags, bpp, fpp, bpf, ch, bits, reserved;
} ASBD;
typedef struct {
    uint32_t count;
    struct { uint32_t ch, size; void *data; } buf[1];
} BufferList;
typedef int (*RenderCB)(void *ref, uint32_t *flags, const void *ts, uint32_t bus,
                        uint32_t frames, BufferList *io);

#define RATE        44100
#define CLICK       220             /* 5 ms */

static volatile int click_wanted;
static int click_left;

/* RemoteIO's render callback: silence, or the click once it's wanted */
static int render(void *ref, uint32_t *flags, const void *ts, uint32_t bus,
                  uint32_t frames, BufferList *io)
{
    int16_t *s = io->buf[0].data;

    if (click_wanted) {
        click_wanted = 0;
        click_left = CLICK;
    }
    for (uint32_t i = 0; i < frames; i++) {
        int16_t v = 0;

        if (click_left > 0) {
            v = ((CLICK - click_left) / 11) & 1 ? -8000 : 8000;       /* 2 kHz, -12 dBFS */
            click_left--;
        }
        s[2 * i] = s[2 * i + 1] = v;
    }
    io->buf[0].size = frames * 4;
    return 0;
}

static void start_sound(void)
{
    void *at = dlopen("/System/Library/Frameworks/AudioToolbox.framework/AudioToolbox", 2);
    int (*session_init)(void *, const void *, void *, void *) =
        dlsym(at, "AudioSessionInitialize");
    int (*session_set)(uint32_t, uint32_t, const void *) = dlsym(at, "AudioSessionSetProperty");
    int (*session_active)(uint8_t) = dlsym(at, "AudioSessionSetActive");
    void *(*find)(void *, const uint32_t *) = dlsym(at, "AudioComponentFindNext");
    int (*instance_new)(void *, void **) = dlsym(at, "AudioComponentInstanceNew");
    int (*set)(void *, uint32_t, uint32_t, uint32_t, const void *, uint32_t) =
        dlsym(at, "AudioUnitSetProperty");
    int (*init)(void *) = dlsym(at, "AudioUnitInitialize");
    int (*start)(void *) = dlsym(at, "AudioOutputUnitStart");
    uint32_t desc[5] = { 0x61756f75 /* 'auou' */, 0x72696f63 /* 'rioc' */,
                         0x6170706c /* 'appl' */, 0, 0 };
    ASBD f = { RATE, 0x6c70636d /* 'lpcm' */, 4 | 8, 4, 1, 4, 2, 16, 0 };
    struct { RenderCB cb; void *ref; } cb = { render, NULL };
#ifndef AVSYNC_CATEGORY
#define AVSYNC_CATEGORY 0x6d656469      /* 'medi': MediaPlayback */
#endif
    uint32_t cat = AVSYNC_CATEGORY;     /* 'plar' (PlayAndRecord): the duplex path */
    void *unit = NULL;
    int e[6];
    char msg[96];

    e[0] = session_init(NULL, NULL, NULL, NULL);
    e[1] = session_set(0x61636174 /* 'acat' */, 4, &cat);
    e[2] = session_active(1);
    e[3] = instance_new(find(NULL, desc), &unit);
    e[4] = set(unit, 8 /* StreamFormat */, 1 /* input scope */, 0, &f, sizeof(f)) |
           set(unit, 23 /* SetRenderCallback */, 1, 0, &cb, sizeof(cb));
    e[5] = init(unit) | start(unit);
    snprintf(msg, sizeof(msg), "avsync: sound %d %d %d %d %d %d\n",
             e[0], e[1], e[2], e[3], e[4], e[5]);
    emu_log(msg);
}

/* ---- picture ---- */

static void tick(id self, SEL cmd, id link)
{
    unsigned phase = frame++ % 60;      /* once a second at 60 Hz */
    float c = phase < 6 ? 1 : 0;        /* 100 ms of white */

    if (phase == 0) {
        click_wanted = 1;
    }
    glViewport(0, 0, 640, 960);
    glClearColor(c, c, c, 1);
    glClear(0x4000);
    MSG(int, unsigned)(ctx, S("presentRenderbuffer:"), 0x8D41);
}

#define GL(name) (name = dlsym(gles, #name))

void avsync_start_in(id win)
{
    void *gles = dlopen("/System/Library/Frameworks/OpenGLES.framework/OpenGLES", 2);
    id layer, target, link;
    Class cls;
    unsigned fb, rb;

    GL(glGenFramebuffers); GL(glBindFramebuffer); GL(glGenRenderbuffers);
    GL(glBindRenderbuffer); GL(glFramebufferRenderbuffer); GL(glClearColor);
    GL(glClear); GL(glViewport);

    layer = MSG(id)(objc_getClass("CAEAGLLayer"), S("layer"));
    MSG(void, CGRect)(layer, S("setFrame:"), (CGRect){ 0, 0, 320, 480 });
    MSG(void, float)(layer, S("setContentsScale:"), 2.0f);
    MSG(void, int)(layer, S("setOpaque:"), 1);
    MSG(void, id)(MSG(id)(win, S("layer")), S("addSublayer:"), layer);
    ctx = MSG(id)(objc_getClass("EAGLContext"), S("alloc"));
    ctx = MSG(id, unsigned)(ctx, S("initWithAPI:"), 1);
    MSG(int, id)(objc_getClass("EAGLContext"), S("setCurrentContext:"), ctx);
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(0x8D40, fb);
    glGenRenderbuffers(1, &rb);
    glBindRenderbuffer(0x8D41, rb);
    MSG(int, unsigned, id)(ctx, S("renderbufferStorage:fromDrawable:"), 0x8D41, layer);
    glFramebufferRenderbuffer(0x8D40, 0x8CE0, 0x8D41, rb);

    start_sound();

    cls = objc_allocateClassPair(objc_getClass("NSObject"), "AVSyncTarget", 0);
    class_addMethod(cls, S("tick:"), (void (*)(void))tick, "v@:@");
    objc_registerClassPair(cls);
    target = MSG(id)(MSG(id)(cls, S("alloc")), S("init"));
    link = MSG(id, id, SEL)(objc_getClass("CADisplayLink"),
                            S("displayLinkWithTarget:selector:"), target, S("tick:"));
    MSG(void, id, const void *)(link, S("addToRunLoop:forMode:"),
                                MSG(id)(objc_getClass("NSRunLoop"), S("mainRunLoop")),
                                kCFRunLoopCommonModes);
    emu_log("avsync: running\n");
}
