/*
 * gltest: an OpenGL ES app view for testing GL forwarding in apps. Copy
 * helpers/gltest.dylib to helpers/inject-MobileNotes.dylib and libemuload
 * loads it into Notes (any inject-<process>.dylib in helpers/ is loaded
 * into that process); remove the copy to stop.
 *
 * Three seconds after launch it covers Notes' window with a CAEAGLLayer
 * and animates it from a CADisplayLink, the way GL apps and games draw:
 * renderbufferStorage:fromDrawable:, then clears and presentRenderbuffer:
 * every frame. What it draws checks the path: the background cycles
 * colour, a white square sits at the top left (orientation), a green one
 * moves across (frame pacing), all with glClear and glScissor; then, with
 * OpenGL ES 1.1's fixed-function pipeline and client-side arrays (as many
 * games of the time), a rotating triangle with per-vertex colours and a
 * textured quad. Written against the Objective-C runtime in C: no iOS SDK
 * here.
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

struct dispatch_queue_s;
extern struct dispatch_queue_s _dispatch_main_q;
uint64_t dispatch_time(uint64_t when, int64_t delta);
void dispatch_after_f(uint64_t when, struct dispatch_queue_s *q, void *ctx,
                      void (*work)(void *));
extern const void *kCFRunLoopCommonModes;

#define MSG(ret, ...) ((ret (*)(id, SEL, ##__VA_ARGS__))objc_msgSend)
#define S(name) sel_registerName(name)

static void (*glGenFramebuffers)(int, unsigned *);
static void (*glBindFramebuffer)(unsigned, unsigned);
static void (*glGenRenderbuffers)(int, unsigned *);
static void (*glBindRenderbuffer)(unsigned, unsigned);
static void (*glFramebufferRenderbuffer)(unsigned, unsigned, unsigned, unsigned);
static unsigned (*glCheckFramebufferStatus)(unsigned);
static void (*glClearColor)(float, float, float, float);
static void (*glClear)(unsigned);
static void (*glEnable)(unsigned);
static void (*glDisable)(unsigned);
static void (*glScissor)(int, int, int, int);
static void (*glViewport)(int, int, int, int);
static void (*glMatrixMode)(unsigned);
static void (*glLoadIdentity)(void);
static void (*glOrthof)(float, float, float, float, float, float);
static void (*glRotatef)(float, float, float, float);
static void (*glTranslatef)(float, float, float);
static void (*glEnableClientState)(unsigned);
static void (*glDisableClientState)(unsigned);
static void (*glVertexPointer)(int, unsigned, int, const void *);
static void (*glColorPointer)(int, unsigned, int, const void *);
static void (*glTexCoordPointer)(int, unsigned, int, const void *);
static void (*glDrawArrays)(unsigned, int, int);
static void (*glGenTextures)(int, unsigned *);
static void (*glBindTexture)(unsigned, unsigned);
static void (*glTexImage2D)(unsigned, int, int, int, int, int, unsigned,
                            unsigned, const void *);
static void (*glTexParameteri)(unsigned, unsigned, int);
static void (*glColor4f)(float, float, float, float);

static unsigned tex;

static id ctx;
static unsigned frame;

static void logf2(const char *fmt, unsigned a, unsigned b)
{
    char buf[160];

    snprintf(buf, sizeof(buf), fmt, a, b);
    emu_log(buf);
}

static void rect(int x, int y, int w, int h, float r, float g, float b)
{
    glScissor(x, 960 - y - h, w, h);        /* top-left origin, like UIKit */
    glClearColor(r, g, b, 1);
    glClear(0x4000);
}

static void tick(id self, SEL cmd, id link)
{
    float t = (frame % 180) / 180.0f;

    frame++;
    glViewport(0, 0, 640, 960);
    glDisable(0x0C11);
    glClearColor(0.2f + 0.6f * t, 0.2f, 0.8f - 0.6f * t, 1);
    glClear(0x4000);
    glEnable(0x0C11);                       /* SCISSOR_TEST */
    rect(0, 0, 200, 200, 1, 1, 1);          /* top left: white */
    rect((frame * 8) % 540, 480, 100, 100, 0, 1, 0);
    rect(540, 860, 100, 100, 1, 0, 0);      /* bottom right: red */
    glDisable(0x0C11);

    /* ES 1.1: points in UIKit's 320x480, y down */
    {
        static const float tri[] = { 0, -80, 70, 40, -70, 40 };
        static const unsigned char col[] = { 255, 0, 0, 255, 0, 255, 0, 255,
                                             0, 0, 255, 255 };
        static const float quad[] = { 0, 0, 120, 0, 0, 120, 120, 120 };
        static const float uv[] = { 0, 0, 2, 0, 0, 2, 2, 2 };

        glMatrixMode(0x1701);               /* PROJECTION */
        glLoadIdentity();
        glOrthof(0, 320, 480, 0, -1, 1);
        glMatrixMode(0x1700);               /* MODELVIEW */
        glLoadIdentity();
        glTranslatef(160, 300, 0);
        glRotatef(frame * 2.0f, 0, 0, 1);
        glEnableClientState(0x8074);        /* VERTEX_ARRAY */
        glEnableClientState(0x8076);        /* COLOR_ARRAY */
        glVertexPointer(2, 0x1406, 0, tri);
        glColorPointer(4, 0x1401, 0, col);
        glDrawArrays(0x0004, 0, 3);         /* TRIANGLES */
        glDisableClientState(0x8076);

        glLoadIdentity();
        glTranslatef(180, 20, 0);
        glColor4f(1, 1, 1, 1);
        glEnable(0x0DE1);                   /* TEXTURE_2D */
        glBindTexture(0x0DE1, tex);
        glEnableClientState(0x8078);        /* TEXTURE_COORD_ARRAY */
        glVertexPointer(2, 0x1406, 0, quad);
        glTexCoordPointer(2, 0x1406, 0, uv);
        glDrawArrays(0x0005, 0, 4);         /* TRIANGLE_STRIP */
        glDisableClientState(0x8078);
        glDisableClientState(0x8074);
        glDisable(0x0DE1);
    }
    MSG(int, unsigned)(ctx, S("presentRenderbuffer:"), 0x8D41);
    if (frame == 1 || frame % 600 == 0) {
        logf2("gltest: frame %u\n", frame, 0);
    }
}

#define GL(name) (name = dlsym(gles, #name))

/* cover @win with the GL view and start animating it */
void gltest_start_in(id win)
{
    void *gles = dlopen("/System/Library/Frameworks/OpenGLES.framework/OpenGLES", 2);
    id layer, target, link;
    Class cls;
    unsigned fb, rb, ok;

    GL(glGenFramebuffers); GL(glBindFramebuffer); GL(glGenRenderbuffers);
    GL(glBindRenderbuffer); GL(glFramebufferRenderbuffer);
    GL(glCheckFramebufferStatus); GL(glClearColor); GL(glClear);
    GL(glEnable); GL(glDisable); GL(glScissor); GL(glViewport);
    GL(glMatrixMode); GL(glLoadIdentity); GL(glOrthof); GL(glRotatef);
    GL(glTranslatef); GL(glEnableClientState); GL(glDisableClientState);
    GL(glVertexPointer); GL(glColorPointer); GL(glTexCoordPointer);
    GL(glDrawArrays); GL(glGenTextures); GL(glBindTexture);
    GL(glTexImage2D); GL(glTexParameteri); GL(glColor4f);

    layer = MSG(id)(objc_getClass("CAEAGLLayer"), S("layer"));
    MSG(void, CGRect)(layer, S("setFrame:"), (CGRect){ 0, 0, 320, 480 });
#ifndef GLTEST_SCALE1
    MSG(void, float)(layer, S("setContentsScale:"), 2.0f);
#endif
    MSG(void, int)(layer, S("setOpaque:"), 1);
    MSG(void, id)(MSG(id)(win, S("layer")), S("addSublayer:"), layer);

    ctx = MSG(id)(objc_getClass("EAGLContext"), S("alloc"));
    ctx = MSG(id, unsigned)(ctx, S("initWithAPI:"), 1);  /* ES 1.1 */
    MSG(int, id)(objc_getClass("EAGLContext"), S("setCurrentContext:"), ctx);
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(0x8D40, fb);
    glGenRenderbuffers(1, &rb);
    glBindRenderbuffer(0x8D41, rb);
    ok = MSG(int, unsigned, id)(ctx, S("renderbufferStorage:fromDrawable:"),
                                0x8D41, layer);
    glFramebufferRenderbuffer(0x8D40, 0x8CE0, 0x8D41, rb);
    logf2("gltest: storage %u, framebuffer status %#x\n", ok,
          glCheckFramebufferStatus(0x8D40));
    {                                       /* 8x8 checkerboard */
        static unsigned px[64];

        for (int i = 0; i < 64; i++) {
            px[i] = ((i / 8 + i % 8) & 1) ? 0xff00ffff : 0xff202020;
        }
        glGenTextures(1, &tex);
        glBindTexture(0x0DE1, tex);
        glTexParameteri(0x0DE1, 0x2801, 0x2600);    /* MIN: NEAREST */
        glTexParameteri(0x0DE1, 0x2800, 0x2600);    /* MAG: NEAREST */
        glTexImage2D(0x0DE1, 0, 0x1908, 8, 8, 0, 0x1908, 0x1401, px);
    }

    cls = objc_allocateClassPair(objc_getClass("NSObject"), "GLTestTarget", 0);
    class_addMethod(cls, S("tick:"), (void (*)(void))tick, "v@:@");
    objc_registerClassPair(cls);
    target = MSG(id)(MSG(id)(cls, S("alloc")), S("init"));
    link = MSG(id, id, SEL)(objc_getClass("CADisplayLink"),
                            S("displayLinkWithTarget:selector:"), target,
                            S("tick:"));
    MSG(void, id, const void *)(link, S("addToRunLoop:forMode:"),
                                MSG(id)(objc_getClass("NSRunLoop"),
                                        S("mainRunLoop")),
                                kCFRunLoopCommonModes);
    emu_log("gltest: running\n");
}

static void start(void *unused)
{
    id app = MSG(id)(objc_getClass("UIApplication"), S("sharedApplication"));
    id win = MSG(id)(app, S("keyWindow"));

    if (!win) {
        emu_log("gltest: no window yet\n");
        dispatch_after_f(dispatch_time(0, 1000000000LL), &_dispatch_main_q,
                         NULL, start);
        return;
    }
    gltest_start_in(win);
}

/*
 * Injected, or in the plain test app: start three seconds after launch.
 * GLTEST_EARLY (the "GL Early" test app): the app starts it itself during
 * launch, before its window is visible, as games do.
 */
#ifndef GLTEST_EARLY
__attribute__((constructor))
static void gltest_init(void)
{
    dispatch_after_f(dispatch_time(0, 3000000000LL), &_dispatch_main_q, NULL,
                     start);
}
#endif
