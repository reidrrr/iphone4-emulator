/*
 * exclog: logs every Objective-C exception a process throws, caught or not,
 * with its name, reason and the return addresses of the throw. For apps
 * that quit without saying why (Plague Inc. wraps UIApplicationMain in
 * @try and exits with status 47). Copy helpers/exclog.dylib to
 * helpers/inject-<process>.dylib and libemuload loads it into <process>;
 * remove the copy to stop.
 */
#include <stddef.h>
#include <stdint.h>
#include "emu.h"

typedef void *id;
typedef void *SEL;
typedef id (*objc_exception_preprocessor)(id exception);

id objc_msgSend(id self, SEL op, ...);
SEL sel_registerName(const char *name);
objc_exception_preprocessor objc_setExceptionPreprocessor(
    objc_exception_preprocessor fn);
int snprintf(char *str, size_t size, const char *format, ...);
const char *getprogname(void);

#define MSG(ret, ...) ((ret (*)(id, SEL, ##__VA_ARGS__))objc_msgSend)
#define S(name) sel_registerName(name)

static objc_exception_preprocessor previous;

static const char *utf8(id s)
{
    const char *c = s ? MSG(const char *)(s, S("UTF8String")) : NULL;

    return c ? c : "(nil)";
}

static id preprocess(id e)
{
    char buf[1024];
    id frames = MSG(id)(e, S("callStackReturnAddresses"));
    unsigned n = frames ? (unsigned)(uintptr_t)MSG(id)(frames, S("count")) : 0;
    int len;

    len = snprintf(buf, sizeof(buf), "exclog: %s threw %s: %s\n",
                   getprogname(), utf8(MSG(id)(e, S("name"))),
                   utf8(MSG(id)(e, S("reason"))));
    emu_log(buf);
    for (unsigned i = 0; i < n && i < 24 && len > 0; i++) {
        id num = MSG(id, unsigned)(frames, S("objectAtIndex:"), i);

        snprintf(buf, sizeof(buf), "exclog:   %#lx\n",
                 (unsigned long)MSG(id)(num, S("unsignedLongValue")));
        emu_log(buf);
    }
    return previous ? previous(e) : e;
}

__attribute__((constructor))
static void exclog_init(void)
{
    previous = objc_setExceptionPreprocessor(preprocess);
    emu_log("exclog: watching exceptions\n");
}
