/*
 * emu-appd: installs apps the host leaves in QEMU's inbox (tools/ipa.sh).
 * A launchd daemon (com.emu.appd, root; tools/mksystem.sh) that checks the
 * inbox every two seconds with one hypercall:
 *
 *   NAME.ipa   copied to /var/mobile/Media/PublicStaging and installed with
 *              MobileInstallationInstall, as iTunes did through installd
 *   NAME.cmd   "uninstall <bundle id>", or "list" (installed user apps)
 *
 * The outcome goes back as NAME.result ("<status> <message>"). installd
 * checks app signatures through libmis; libemuload lets the host's
 * inject-installd.dylib decide those (helpers/appsync.c).
 */
#include <stddef.h>
#include <stdint.h>
#include "emu.h"

typedef const void *CFTypeRef;
typedef const struct __CFString *CFStringRef;
typedef const struct __CFDictionary *CFDictionaryRef;
typedef const struct __CFAllocator *CFAllocatorRef;
typedef unsigned long CFTypeID;
typedef long CFIndex;
typedef struct { CFIndex version; void *retain, *release, *copyDescription,
                 *equal, *hash; } CFDictionaryKeyCallBacks;
typedef struct { CFIndex version; void *retain, *release, *copyDescription,
                 *equal; } CFDictionaryValueCallBacks;

extern const CFDictionaryKeyCallBacks kCFTypeDictionaryKeyCallBacks;
extern const CFDictionaryValueCallBacks kCFTypeDictionaryValueCallBacks;
CFStringRef CFStringCreateWithCString(CFAllocatorRef a, const char *s,
                                      uint32_t enc);
CFDictionaryRef CFDictionaryCreate(CFAllocatorRef a, const void **keys,
                                   const void **values, CFIndex n,
                                   const CFDictionaryKeyCallBacks *kcb,
                                   const CFDictionaryValueCallBacks *vcb);
CFTypeRef CFDictionaryGetValue(CFDictionaryRef d, const void *key);
CFIndex CFDictionaryGetCount(CFDictionaryRef d);
void CFDictionaryGetKeysAndValues(CFDictionaryRef d, const void **keys,
                                  const void **values);
int CFStringGetCString(CFStringRef s, char *buf, CFIndex size, uint32_t enc);
CFTypeID CFGetTypeID(CFTypeRef t);
CFTypeID CFStringGetTypeID(void);
CFTypeID CFDictionaryGetTypeID(void);
void CFRelease(CFTypeRef t);
#define UTF8 0x08000100u

void *dlopen(const char *path, int mode);
void *dlsym(void *h, const char *name);
int snprintf(char *str, size_t size, const char *format, ...);
int open(const char *path, int flags, ...);
long write(int fd, const void *buf, size_t n);
int close(int fd);
int unlink(const char *path);
int mkdir(const char *path, unsigned short mode);
int chown(const char *path, unsigned uid, unsigned gid);
int chmod(const char *path, unsigned short mode);
void *malloc(size_t n);
void free(void *p);
unsigned sleep(unsigned s);
int strncmp(const char *a, const char *b, size_t n);
size_t strcspn(const char *s, const char *reject);

#define O_WRONLY 0x0001
#define O_CREAT  0x0200
#define O_TRUNC  0x0400
#define STAGING "/var/mobile/Media/PublicStaging"
#define CHUNK (4u << 20)

typedef int (*MICallback)(CFDictionaryRef status, void *ctx);
static int (*mi_install)(CFStringRef path, CFDictionaryRef opts, MICallback cb,
                         void *ctx);
static int (*mi_uninstall)(CFStringRef id, CFDictionaryRef opts, MICallback cb,
                           void *ctx);
static CFDictionaryRef (*mi_lookup)(CFDictionaryRef opts);

static CFStringRef str(const char *s)
{
    return CFStringCreateWithCString(NULL, s, UTF8);
}

static CFDictionaryRef user_apps_options(void)
{
    const void *k[] = { str("ApplicationType") }, *v[] = { str("User") };
    CFDictionaryRef d = CFDictionaryCreate(NULL, k, v, 1,
                                           &kCFTypeDictionaryKeyCallBacks,
                                           &kCFTypeDictionaryValueCallBacks);

    CFRelease(k[0]);
    CFRelease(v[0]);
    return d;
}

static int progress(CFDictionaryRef status, void *ctx)
{
    return 0;
}

/* copy the job from the host into the staging directory */
static int stage(const char *name, const char *path)
{
    uint32_t size = emu_inbox_size(name), off = 0;
    char *buf = malloc(CHUNK);
    int fd, ok = 1;

    mkdir(STAGING, 0777);
    chown(STAGING, 501, 501);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || !buf || size == ~0u) {
        ok = 0;
    }
    while (ok && off < size) {
        uint32_t n = size - off < CHUNK ? size - off : CHUNK;

        ok = emu_inbox_read(name, off, buf, n) == n &&
             write(fd, buf, n) == (long)n;
        off += n;
    }
    if (fd >= 0) {
        close(fd);
    }
    free(buf);
    chown(path, 501, 501);
    return ok;
}

static void install(const char *name)
{
    char path[512], msg[128];
    CFDictionaryRef opts;
    CFStringRef p;
    int r;

    snprintf(path, sizeof(path), "%s/%s", STAGING, name);
    emu_log("emu-appd: installing ");
    emu_log(name);
    emu_log("\n");
    /*
     * Right after boot installd empties the staging directory as it starts
     * up, which can take a copy away from under a job already waiting;
     * stage again and retry a few times.
     */
    for (int attempt = 0; attempt < 4; attempt++) {
        if (attempt) {
            sleep(10);
        }
        if (!stage(name, path)) {
            unlink(path);
            emu_inbox_done(name, -1, "could not copy the app into the phone");
            return;
        }
        opts = user_apps_options();
        p = str(path);
        r = mi_install(p, opts, progress, NULL);
        CFRelease(p);
        CFRelease(opts);
        unlink(path);
        if (r == 0) {
            break;
        }
    }
    snprintf(msg, sizeof(msg), r ? "installd refused it (error %d, see the "
             "log for installd's reason)" : "installed", r);
    emu_inbox_done(name, r, msg);
}

/* "list": bundle id and name of each installed user app */
static void list(const char *name)
{
    CFDictionaryRef opts = user_apps_options();
    CFDictionaryRef apps = mi_lookup(opts);
    CFIndex n = apps ? CFDictionaryGetCount(apps) : 0, i;
    const void **keys = malloc(sizeof(void *) * (n + 1));
    const void **vals = malloc(sizeof(void *) * (n + 1));
    char *out = malloc(4000), id[128], label[128];
    size_t len = 0;

    out[0] = 0;
    if (n) {
        CFDictionaryGetKeysAndValues(apps, keys, vals);
    }
    for (i = 0; i < n && len < 3800; i++) {
        CFStringRef k = str("CFBundleDisplayName");
        CFTypeRef v = CFGetTypeID(vals[i]) == CFDictionaryGetTypeID() ?
                      CFDictionaryGetValue(vals[i], k) : NULL;

        CFRelease(k);
        id[0] = label[0] = 0;
        CFStringGetCString(keys[i], id, sizeof(id), UTF8);
        if (v && CFGetTypeID(v) == CFStringGetTypeID()) {
            CFStringGetCString(v, label, sizeof(label), UTF8);
        }
        len += snprintf(out + len, 4000 - len, "\n  %s  %s", id, label);
    }
    emu_inbox_done(name, 0, n ? out : "\n  (no user apps)");
    free(out);
    free(keys);
    free(vals);
    if (apps) {
        CFRelease(apps);
    }
    CFRelease(opts);
}

static void command(const char *name)
{
    uint32_t size = emu_inbox_size(name);
    char cmd[256] = { 0 };

    if (size == ~0u || size >= sizeof(cmd)) {
        emu_inbox_done(name, -1, "bad command");
        return;
    }
    emu_inbox_read(name, 0, cmd, size);
    cmd[strcspn(cmd, "\r\n")] = 0;
    if (!strncmp(cmd, "uninstall ", 10)) {
        CFDictionaryRef opts = user_apps_options();
        CFStringRef id = str(cmd + 10);
        int r = mi_uninstall(id, opts, progress, NULL);

        CFRelease(id);
        CFRelease(opts);
        emu_inbox_done(name, r, r ? "installd refused (not installed?)" :
                                    "uninstalled");
    } else if (!strncmp(cmd, "list", 4)) {
        list(name);
    } else {
        emu_inbox_done(name, -1, "unknown command");
    }
}

int main(void)
{
    void *mi = dlopen("/System/Library/PrivateFrameworks/MobileInstallation."
                      "framework/MobileInstallation", 2);
    char name[256];
    uint32_t n;

    if (emu_query(EMU_Q_VERSION) != 1 || !mi) {
        return 0;               /* not under the emulator: nothing to do */
    }
    mi_install = dlsym(mi, "MobileInstallationInstall");
    mi_uninstall = dlsym(mi, "MobileInstallationUninstall");
    mi_lookup = dlsym(mi, "MobileInstallationLookup");
    for (;;) {
        n = emu_inbox_next(name, sizeof(name));
        if (n > 4 && !strncmp(name + n - 4, ".ipa", 4)) {
            install(name);
        } else if (n > 4 && !strncmp(name + n - 4, ".cmd", 4)) {
            command(name);
        } else {
            sleep(2);
        }
    }
}
