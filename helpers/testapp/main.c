/*
 * GL Test: a minimal iOS 6 app, for trying app installation
 * (tools/ipa.sh) and apps' OpenGL ES. It opens a window; gltest.c, built
 * in, then covers it with its animated OpenGL ES 1.1 view. Written against
 * the Objective-C runtime in C (no iOS SDK here). tools/mkgltest.sh builds
 * GLTest.ipa.
 */
#include <stddef.h>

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
int UIApplicationMain(int argc, char **argv, id principal, id delegate);
const void *CFStringCreateWithCString(const void *a, const char *s,
                                      unsigned enc);

#define MSG(ret, ...) ((ret (*)(id, SEL, ##__VA_ARGS__))objc_msgSend)
#define S(name) sel_registerName(name)

static id window;
void gltest_start_in(id win);
void avsync_start_in(id win);

static int did_finish(id self, SEL cmd, id app, id options)
{
    id ctl = MSG(id)(MSG(id)(objc_getClass("UIViewController"), S("alloc")),
                     S("init"));

    window = MSG(id)(objc_getClass("UIWindow"), S("alloc"));
    window = MSG(id, CGRect)(window, S("initWithFrame:"),
                             (CGRect){ 0, 0, 320, 480 });
    MSG(void, id)(window, S("setRootViewController:"), ctl);
#ifdef GLTEST_EARLY
    gltest_start_in(window);        /* GL before the window is visible */
#endif
    MSG(void)(window, S("makeKeyAndVisible"));
#ifdef AVSYNC
    avsync_start_in(window);        /* the AV Sync app (helpers/avsync.c) */
#endif
    return 1;
}

int main(int argc, char **argv)
{
    Class cls = objc_allocateClassPair(objc_getClass("UIResponder"),
                                       "GLTestAppDelegate", 0);

    class_addMethod(cls, S("application:didFinishLaunchingWithOptions:"),
                    (void (*)(void))did_finish, "c@:@@");
    objc_registerClassPair(cls);
    return UIApplicationMain(argc, argv, NULL,
                             (id)CFStringCreateWithCString(NULL,
                                                           "GLTestAppDelegate",
                                                           0x08000100));
}
