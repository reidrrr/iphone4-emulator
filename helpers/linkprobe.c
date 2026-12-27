/*
 * linkprobe: logs every CADisplayLink callback a process gets, with the
 * link's timestamp, from a display link of its own on the main run loop.
 * Shows whether the process is offered every vblank (frame pacing,
 * FINDINGS-32). Copy helpers/linkprobe.dylib to
 * helpers/inject-<process>.dylib; remove the copy to stop.
 */
#include <stddef.h>
#include <stdint.h>
#include "emu.h"

typedef void *id;
typedef void *SEL;
typedef void *Class;

id objc_msgSend(id self, SEL op, ...);
id objc_getClass(const char *name);
SEL sel_registerName(const char *name);
Class objc_allocateClassPair(Class super, const char *name, size_t extra);
int class_addMethod(Class c, SEL name, void (*imp)(void), const char *types);
void objc_registerClassPair(Class c);
int snprintf(char *str, size_t size, const char *format, ...);
uint64_t mach_absolute_time(void);
void dispatch_async_f(void *queue, void *ctx, void (*fn)(void *));
extern char _dispatch_main_q;
extern const void *kCFRunLoopCommonModes;

#define MSG(ret, ...) ((ret (*)(id, SEL, ##__VA_ARGS__))objc_msgSend)
#define S(name) sel_registerName(name)

static uint64_t last;

static void tick(id self, SEL cmd, id link)
{
    double ts = MSG(double)(link, S("timestamp"));
    uint64_t now = mach_absolute_time();       /* 24 MHz ticks */
    char buf[96];

    snprintf(buf, sizeof(buf), "linkprobe: ts %.3f ms, +%.2f ms\n",
             ts * 1000, last ? (now - last) / 24000.0 : 0.0);
    last = now;
    emu_log(buf);
}

static void start(void *unused)
{
    Class c = objc_allocateClassPair(objc_getClass("NSObject"), "LinkProbe", 0);
    id probe, link;

    class_addMethod(c, S("tick:"), (void (*)(void))tick, "v@:@");
    objc_registerClassPair(c);
    probe = MSG(id)(MSG(id)((id)c, S("alloc")), S("init"));
    link = MSG(id, id, SEL)(objc_getClass("CADisplayLink"),
                            S("displayLinkWithTarget:selector:"), probe, S("tick:"));
    MSG(void, id, id)(link, S("addToRunLoop:forMode:"),
                      MSG(id)(objc_getClass("NSRunLoop"), S("mainRunLoop")),
                      (id)kCFRunLoopCommonModes);
    emu_log("linkprobe: display link started\n");
}

__attribute__((constructor))
static void linkprobe_init(void)
{
    dispatch_async_f(&_dispatch_main_q, NULL, start);   /* once the app runs */
}
