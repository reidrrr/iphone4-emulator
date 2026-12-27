/*
 * First-boot keybag provisioning for the emulator.
 *
 * On a real device restored creates the system keybag during restore, by
 * calling MobileKeyBag's MKBKeyBagCreateSystem(). We boot the root filesystem
 * directly, so nothing ever did; keybagd then finds no
 * /private/var/keybags/systembag.kb and sends the device to recovery.
 *
 * This stands in for /usr/libexec/keybagd (the real one is renamed
 * keybagd.real): if the bag is missing, have Apple's own framework create it
 * exactly as restore would -- no passcode -- then exec the real keybagd.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>

typedef void *CFDataRef;

#define BAG "/private/var/keybags/systembag.kb"

/* IOKit, declared by hand: we build without an iOS SDK. */
typedef unsigned int mach_port_t, io_object_t;
extern mach_port_t kIOMasterPortDefault, mach_task_self_;
void *IOServiceMatching(const char *);
io_object_t IOServiceGetMatchingService(mach_port_t, void *);
int IOServiceOpen(io_object_t, mach_port_t, unsigned int, mach_port_t *);
int IOConnectCallScalarMethod(mach_port_t, unsigned int, const unsigned long long *,
                              unsigned int, unsigned long long *, unsigned int *);
int IOServiceClose(mach_port_t);

/*
 * Restore formats effaceable storage before creating the keybag, whose key
 * lives in a locker there. AppleEffaceableStorageUserClient selectors
 * (externalMethod at 0x805fbac0): 3 = isFormatted, 4 = format; format is only
 * honoured when booted from a secure root, which this boot is.
 */
static void format_effaceable(void)
{
    io_object_t svc = IOServiceGetMatchingService(kIOMasterPortDefault,
                          IOServiceMatching("AppleEffaceableStorage"));
    mach_port_t conn = 0;
    unsigned long long formatted = 0;
    unsigned int n = 1;
    int r;

    if (!svc || IOServiceOpen(svc, mach_task_self_, 0, &conn)) {
        printf("keybag_bootstrap: no effaceable storage\n");
        return;
    }
    r = IOConnectCallScalarMethod(conn, 3, 0, 0, &formatted, &n);
    printf("keybag_bootstrap: effaceable isFormatted -> %x (%llu)\n", r, formatted);
    if (r == 0 && !formatted) {
        n = 0;
        r = IOConnectCallScalarMethod(conn, 4, 0, 0, 0, &n);
        printf("keybag_bootstrap: effaceable format -> %x\n", r);
    }
    IOServiceClose(conn);
}


/*
 * Debug aid (boot-arg emu-stackshot=1): every 30 s, take a kernel stackshot of every process (the
 * stack_snapshot syscall, 365, that ReportCrash's hang reports use) and
 * print it hex-encoded on /dev/console between STACKSHOT-BEGIN/END markers.
 * tools/stackshot.py decodes it from the serial log. (Files would sit in the
 * page cache, invisible to the host, which reads the RAM disk directly.)
 */
typedef const void *CFStringRef;
CFStringRef CFStringCreateWithCString(void *, const char *, unsigned int);
int IOPMAssertionCreateWithName(CFStringRef, unsigned int, CFStringRef, unsigned int *);
int IOPMCopyAssertionsByProcess(const void **);
int IOPMCopyAssertionsStatus(const void **);
void CFShow(const void *);
unsigned int IOPMFindPowerManagement(unsigned int);
int IOPMSleepSystem(unsigned int);
void CFRelease(const void *);

/* emu-assertions=1: show who keeps the system awake, once a minute */
static void assertion_loop(void)
{
    int con = open("/dev/console", 1);

    dup2(con, 2);
    for (;;) {
        const void *d = 0;
        sleep(60);
        write(con, "keybag_bootstrap: assertions by process:\n", 41);
        if (IOPMCopyAssertionsByProcess(&d) == 0 && d) {
            CFShow(d);
            CFRelease(d);
        }
        if (IOPMCopyAssertionsStatus(&d) == 0 && d) {
            CFShow(d);
            CFRelease(d);
        }
    }
}

/*
 * emu-nosleep=1: keep the system out of idle sleep (the emulator suspends
 * the machine in standby, and Home or Sleep/Wake resumes it). This is the
 * assertion a debugger or a syncing host holds on a real device; the display
 * still dims and turns off.
 */
static void hold_no_sleep(void)
{
    static unsigned int id;
    char msg[96];
    int r, tries, con = open("/dev/console", 1);

    /* powerd starts after keybagd: retry until it answers */
    for (tries = 0; tries < 120; tries++) {
        r = IOPMAssertionCreateWithName(
            CFStringCreateWithCString(0, "NoIdleSleepAssertion", 0x08000100), 255,
            CFStringCreateWithCString(0, "emulator: emu-nosleep=1",
                                      0x08000100), &id);
        if (r == 0) {
            break;
        }
        sleep(5);
    }
    r = snprintf(msg, sizeof(msg), "keybag_bootstrap: no-idle-sleep assertion -> %#x (%d tries)\n",
                 r, tries);
    write(con, msg, r);
}

/*
 * Debug aid (boot-arg emu-crashlogs=1): copy each new crash report to the
 * console. With the root filesystem on NAND the host can't read them.
 */

static void crashlog_loop(void)
{
    static const char *dirs[] = { "/private/var/mobile/Library/Logs/CrashReporter",
                                  "/private/var/root/Library/Logs/CrashReporter",
                                  "/private/var/logs/CrashReporter" };
    static char seen[64][128];
    static int nseen;
    char path[512], *buf = malloc(1 << 16);
    int con = open("/dev/console", 1), i, k;

    for (;;) {
        sleep(20);
        for (i = 0; i < 3; i++) {
            DIR *d = opendir(dirs[i]);
            struct dirent *e;
            while (d && (e = readdir(d))) {
                int fd, n, known = 0;
                if (e->d_name[0] == '.' || !strstr(e->d_name, ".plist")) {
                    continue;
                }
                for (k = 0; k < nseen; k++) {
                    known |= !strcmp(seen[k], e->d_name);
                }
                if (known || nseen == 64) {
                    continue;
                }
                snprintf(seen[nseen++], 128, "%s", e->d_name);
                snprintf(path, sizeof(path), "%s/%s", dirs[i], e->d_name);
                fd = open(path, 0);
                n = snprintf(buf, 600, "\nCRASHLOG-BEGIN %s\n", path);
                write(con, buf, n);
                while (fd >= 0 && (n = read(fd, buf, 1 << 16)) > 0) {
                    write(con, buf, n);
                }
                write(con, "\nCRASHLOG-END\n", 14);
                close(fd);
            }
            if (d) {
                closedir(d);
            }
        }
    }
}

static void stackshot_loop(void)
{
    static const char hx[] = "0123456789abcdef";
    unsigned size = 4 << 20, n = 0;
    char *buf = malloc(size), *line = malloc(8192);
    int con = open("/dev/console", 1);

    for (;;) {
        int len, i, k;

        sleep(30);
        len = syscall(365, -1, buf, size, 0x6, 0);
        if (len <= 0 || con < 0) {
            continue;
        }
        k = snprintf(line, 64, "\nSTACKSHOT-BEGIN %u %d\n", n++, len);
        write(con, line, k);
        for (i = 0; i < len; i += 2048) {
            int j, m = len - i < 2048 ? len - i : 2048;
            for (j = 0; j < m; j++) {
                line[2 * j] = hx[(unsigned char)buf[i + j] >> 4];
                line[2 * j + 1] = hx[buf[i + j] & 15];
            }
            line[2 * m] = '\n';
            write(con, line, 2 * m + 1);
        }
        write(con, "STACKSHOT-END\n", 14);
    }
}


static int bootarg(const char *arg)
{
    char args[1024] = "";
    size_t len = sizeof(args) - 1;

    return sysctlbyname("kern.bootargs", args, &len, 0, 0) == 0 && strstr(args, arg);
}

/*
 * Installer mode (boot-arg emu-install=1, or =system to replace only the
 * System partition): become the NAND installer instead.
 * keybagd never starts, so the rest of the system waits on it and stays out
 * of the installer's way.
 */
static void maybe_install(void)
{
    char *argv[] = { "/usr/local/bin/emu-install", 0 };

    if (!bootarg("emu-install=")) {
        return;
    }
    execv(argv[0], argv);
    printf("keybag_bootstrap: cannot run %s\n", argv[0]);
    _exit(1);
}

int main(int argc, char **argv)
{
    maybe_install();
    if (fork() == 0) {
        setsid();       /* survive launchd reaping keybagd's process group */
        if (bootarg("emu-nosleep=1")) {
            hold_no_sleep();
        }
        if (bootarg("emu-assertions=1") && fork() == 0) {
            assertion_loop();
        }
        if (bootarg("emu-sleepnow=1") && fork() == 0) {
            /* debug aid: put the system to sleep a minute after boot */
            int con = open("/dev/console", 1), r;
            char m[80];
            sleep(60);
            r = IOPMSleepSystem(IOPMFindPowerManagement(0));
            r = snprintf(m, sizeof(m), "keybag_bootstrap: IOPMSleepSystem -> %#x\n", r);
            write(con, m, r);
            _exit(0);
        }
        if (bootarg("emu-crashlogs=1") && fork() == 0) {
            crashlog_loop();
        }
        if (bootarg("emu-stackshot=1")) {
            stackshot_loop();
        }
        return 0;
    }
    if (access(BAG, 0) != 0) {
        format_effaceable();
        void *h = dlopen("/System/Library/PrivateFrameworks/MobileKeyBag.framework/MobileKeyBag", 1);
        int (*create)(CFDataRef, const char *) =
            h ? (int (*)(CFDataRef, const char *))dlsym(h, "MKBKeyBagCreateSystem") : 0;
        printf("keybag_bootstrap: no system keybag; MobileKeyBag %p create %p\n", h, create);
        if (create) {
            mkdir("/private/var/keybags", 0700);
            int r = create(0, "/private/var");
            printf("keybag_bootstrap: MKBKeyBagCreateSystem -> %d\n", r);
            sync();
        } else {
            printf("keybag_bootstrap: %s\n", dlerror());
        }
    }
    argv[0] = "/usr/libexec/keybagd.real";
    execv(argv[0], argv);
    printf("keybag_bootstrap: exec keybagd.real failed\n");
    return 1;
}
