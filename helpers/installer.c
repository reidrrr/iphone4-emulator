/*
 * emu-install: lays iOS down on the emulated NAND, following restored's own
 * sequence (strings in the restore ramdisk's restored_external):
 *
 *   partition_nand_device       ioflashstoragetool format <platform>
 *   (FTL format)                AppleNANDLegacyFTL with nand-enable-reformat=1
 *   format_storage_for_LwVM     LwVM header on /dev/rdisk0
 *   create_filesystem_partitions  GPT with System + Data on /dev/rdisk0s1
 *   restore system image        block copy to /dev/rdisk0s1s1
 *   Data                        newfs_hfs, then fixup_var
 *   create system keybag        MKBKeyBagCreateSystem on the Data volume
 *
 * It runs from the RAM-disk root in installer mode (boot-arg emu-install=1),
 * started by the keybagd shim, and reports on /dev/console.
 *
 * Built with the macOS SDK's headers for armv7-apple-ios6.0; see Makefile.
 */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <dirent.h>
#include <spawn.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/ioctl.h>
#include <sys/disk.h>
#include <stdint.h>
#include <copyfile.h>
#include <dlfcn.h>
#include <sys/mount.h>

extern char **environ;

/* 1212 MB of root filesystem + 160 MB padding (Restore.plist, n90 16 GB) */
#define SYSTEM_BYTES (1372ull << 20)
static int con = -1;

static void say(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (con < 0) {
        con = open("/dev/console", O_WRONLY);
    }
    write(con, "emu-install: ", 13);
    write(con, buf, n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1);
    write(con, "\n", 1);
}

/* Run a program with its output on the console; returns its exit status. */
static int run(const char *path, ...)
{
    const char *argv[16];
    posix_spawn_file_actions_t fa;
    va_list ap;
    pid_t pid;
    int n = 0, st = -1;

    argv[n++] = path;
    va_start(ap, path);
    while (n < 15 && (argv[n] = va_arg(ap, const char *))) {
        n++;
    }
    va_end(ap);
    argv[n] = NULL;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/console", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/console", O_WRONLY, 0);
    if (posix_spawn(&pid, path, &fa, NULL, (char **)argv, environ)) {
        say("cannot run %s: %s", path, strerror(errno));
        return -1;
    }
    waitpid(pid, &st, 0);
    say("%s -> %d", path, WIFEXITED(st) ? WEXITSTATUS(st) : -1);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int wait_for(const char *path, int secs)
{
    struct stat st;

    while (secs-- > 0) {
        if (stat(path, &st) == 0) {
            return 0;
        }
        sleep(1);
    }
    return -1;
}

static void list_disks(void)
{
    DIR *d = opendir("/dev");
    struct dirent *e;
    char line[400] = "";

    while (d && (e = readdir(d))) {
        if (!strncmp(e->d_name, "disk", 4) || !strncmp(e->d_name, "md", 2)) {
            strlcat(line, " ", sizeof(line));
            strlcat(line, e->d_name, sizeof(line));
        }
    }
    if (d) {
        closedir(d);
    }
    say("devices:%s", line);
}


static uint32_t crc_table[256];

static uint32_t crc32(uint32_t crc, const void *buf, size_t len)
{
    const uint8_t *p = buf;

    if (!crc_table[1]) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) {
                c = c & 1 ? 0xedb88320 ^ (c >> 1) : c >> 1;
            }
            crc_table[i] = c;
        }
    }
    crc = ~crc;
    while (len--) {
        crc = crc_table[(crc ^ *p++) & 0xff] ^ (crc >> 8);
    }
    return ~crc;
}

static void random_uuid(uint8_t *u)
{
    arc4random_buf(u, 16);
    u[6] = (u[6] & 0x0f) | 0x40;
    u[8] = (u[8] & 0x3f) | 0x80;
}

static int disk_geometry(const char *dev, uint64_t *size, uint32_t *bs)
{
    uint64_t count = 0;
    int fd = open(dev, O_RDONLY);

    if (fd < 0 || ioctl(fd, DKIOCGETBLOCKSIZE, bs) || ioctl(fd, DKIOCGETBLOCKCOUNT, &count)) {
        say("%s: geometry: %s", dev, strerror(errno));
        if (fd >= 0) {
            close(fd);
        }
        return -1;
    }
    close(fd);
    *size = count * *bs;
    return 0;
}

static int write_at(const char *dev, uint64_t off, const void *buf, size_t len)
{
    int fd = open(dev, O_RDWR);
    ssize_t n;

    if (fd < 0) {
        say("open %s: %s", dev, strerror(errno));
        return -1;
    }
    n = pwrite(fd, buf, len, off);
    if (n != (ssize_t)len) {
        say("write %s @%llu: %s", dev, off, strerror(errno));
    }
    ioctl(fd, DKIOCSYNCHRONIZECACHE);
    close(fd);          /* last writer closing the whole disk re-probes it */
    return n == (ssize_t)len ? 0 : -1;
}

/*
 * The empty LwVM layout restored's format_storage_for_LwVM writes, built the
 * way the kernel's own copy of lwvmInitMediaGeometry/lwvmCreateHeader does
 * (LightweightVolumeManager 0x806026f0/0x806027d0): chunks are the smallest
 * power of two that splits the media into at most 1024; one HFS partition
 * named "LwVM" spans all but the last 8 chunks; chunk 0 (0xf000) holds this
 * header; free chunks are 0xf111, entries past the media 0xf3ff; CRC32 of the
 * 4 KB header with its CRC field zero.
 */
static const uint8_t lwvm_type[16] = {
    0x6a, 0x90, 0x88, 0xcf, 0x8a, 0xfd, 0x63, 0x0a,
    0xe3, 0x51, 0xe2, 0x48, 0x87, 0xe0, 0xb9, 0x8b };
static const uint8_t hfs_type[16] = {       /* 48465300-0000-11AA-AA11-00306543ECAC */
    0x00, 0x53, 0x46, 0x48, 0x00, 0x00, 0xaa, 0x11,
    0xaa, 0x11, 0x00, 0x30, 0x65, 0x43, 0xec, 0xac };

static int format_lwvm(const char *dev)
{
    static uint8_t h[16384];                    /* header, padded to a block */
    uint64_t size, usable, begin;
    uint32_t bs, shift, count, crc, i;

    if (disk_geometry(dev, &size, &bs)) {
        return -1;
    }
    shift = 32 - __builtin_clz((uint32_t)((size - 1) >> 10));
    count = size >> shift;
    usable = (uint64_t)(count - 8) << shift;
    begin = 0x4000 + 2 * bs;
    say("LwVM: media %llu bytes, block %u, chunk %u bytes x %u", size, bs, 1u << shift, count);

    if (bs > sizeof(h)) {
        return -1;
    }
    memset(h, 0, sizeof(h));
    memcpy(h, lwvm_type, 16);
    random_uuid(h + 0x10);
    memcpy(h + 0x20, &size, 8);
    h[0x28] = 1;                                /* one partition */
    memcpy(h + 0x200, hfs_type, 16);
    random_uuid(h + 0x210);
    memcpy(h + 0x220, &begin, 8);
    usable += begin;
    memcpy(h + 0x228, &usable, 8);
    memcpy(h + 0x238, "L\0w\0V\0M\0", 8);
    for (i = 0; i < 1024; i++) {
        uint16_t v = i == 0 ? 0xf000 : i >= count ? 0xf3ff :
                     i <= count - 8 ? i - 1 : 0xf111;
        memcpy(h + 0x800 + 2 * i, &v, 2);
    }
    crc = crc32(0, h, 4096);
    memcpy(h + 0x2c, &crc, 4);
    return write_at(dev, 0, h, bs);
}

/*
 * Partitions go in the way create_filesystem_partitions does it: write a GPT
 * to the LwVM volume; LwVM presents a synthesised GPT there and turns writes
 * of it into its own partition table (_gptLazyRepartition).
 */
struct gpt_hdr {
    char sig[8];
    uint32_t rev, hsize, hcrc, rsv;
    uint64_t my_lba, alt_lba, first_lba, last_lba;
    uint8_t guid[16];
    uint64_t entries_lba;
    uint32_t nentries, esize, ecrc;
} __attribute__((packed));

struct gpt_ent {
    uint8_t type[16], uniq[16];
    uint64_t first, last, attr;
    uint16_t name[36];
} __attribute__((packed));

static void utf16(uint16_t *d, const char *s)
{
    while (*s) {
        *d++ = (uint8_t)*s++;
    }
}

static int write_gpt(const char *dev, uint64_t system_bytes)
{
    uint64_t size, nblk, eblk;
    uint32_t bs;
    uint8_t *buf;
    struct gpt_hdr *hd;
    struct gpt_ent *e;
    int r;

    if (disk_geometry(dev, &size, &bs)) {
        return -1;
    }
    nblk = size / bs;
    eblk = (128 * sizeof(struct gpt_ent) + bs - 1) / bs;
    buf = calloc(2 + eblk, bs);

    /* protective MBR */
    buf[446 + 4] = 0xee;
    buf[446 + 1] = 0; buf[446 + 2] = 2;
    *(uint32_t *)(buf + 446 + 8) = 1;
    *(uint32_t *)(buf + 446 + 12) = nblk - 1 > 0xffffffffu ? 0xffffffffu : nblk - 1;
    buf[510] = 0x55; buf[511] = 0xaa;

    e = (struct gpt_ent *)(buf + 2 * bs);
    memcpy(e[0].type, hfs_type, 16);
    random_uuid(e[0].uniq);
    e[0].first = 2 + eblk;
    e[0].last = e[0].first + system_bytes / bs - 1;
    utf16(e[0].name, "System");
    memcpy(e[1].type, hfs_type, 16);
    random_uuid(e[1].uniq);
    e[1].first = e[0].last + 1;
    e[1].last = nblk - 2 - eblk;
    utf16(e[1].name, "Data");

    hd = (struct gpt_hdr *)(buf + bs);
    memcpy(hd->sig, "EFI PART", 8);
    hd->rev = 0x00010000;
    hd->hsize = 92;
    hd->my_lba = 1;
    hd->alt_lba = nblk - 1;
    hd->first_lba = 2 + eblk;
    hd->last_lba = nblk - 2 - eblk;
    random_uuid(hd->guid);
    hd->entries_lba = 2;
    hd->nentries = 128;
    hd->esize = sizeof(struct gpt_ent);
    hd->ecrc = crc32(0, e, 128 * sizeof(struct gpt_ent));
    hd->hcrc = crc32(0, hd, 92);
    say("GPT on %s: %llu blocks of %u; System %llu-%llu, Data %llu-%llu", dev, nblk, bs,
        e[0].first, e[0].last, e[1].first, e[1].last);
    r = write_at(dev, 0, buf, (2 + eblk) * bs);
    free(buf);
    return r;
}


/*
 * The system image arrives through the installer window QEMU maps after the
 * RAM disk (-M iphone4,install-image=...): md0's last 1 MB is a control page,
 * the 64 MB before it a window onto the image. See s5l8930x.c.
 */
#define WINDOW_BYTES    (64u << 20)
#define CTRL_BYTES      (1u << 20)

struct window_ctrl {
    uint32_t magic, pad;
    uint64_t size, offset;
    uint32_t cmd, pad2;
    uint64_t loaded_offset;
    uint32_t loaded_len, count;
};

/* Is the window at `off` already on the destination? */
static int same_as_window(int in, int out, uint64_t ctrl, uint64_t win,
                          uint8_t *sector, uint8_t *buf, uint64_t off)
{
    struct window_ctrl *c = (struct window_ctrl *)sector;
    static uint8_t *cmp;
    uint64_t k;

    if (!cmp) {
        cmp = valloc(1 << 20);
    }
    memset(sector, 0, 512);
    c->offset = off;
    c->cmd = 1;
    if (pwrite(in, sector, 512, ctrl) != 512 || pread(in, sector, 512, ctrl) != 512) {
        return 0;
    }
    for (k = 0; k + (1 << 20) <= c->loaded_len; k += 1 << 20) {
        if (pread(in, buf, 1 << 20, win + k) != 1 << 20 ||
            pread(out, cmp, 1 << 20, off + k) != 1 << 20 || memcmp(buf, cmp, 1 << 20)) {
            return 0;
        }
    }
    return 1;
}

static int copy_system_image(const char *md, const char *dst)
{
    static uint8_t sector[512] __attribute__((aligned(4096)));
    struct window_ctrl *c = (struct window_ctrl *)sector;
    uint64_t mdsize, ctrl, win, size, off;
    uint32_t mdbs, bs;
    uint8_t *buf;
    int in, out;
    uint64_t dsize;

    if (disk_geometry(md, &mdsize, &mdbs) || disk_geometry(dst, &dsize, &bs)) {
        return -1;
    }
    ctrl = mdsize - CTRL_BYTES;
    win = ctrl - WINDOW_BYTES;
    in = open(md, O_RDWR);
    out = open(dst, O_RDWR);
    if (in < 0 || out < 0 || pread(in, sector, 512, ctrl) != 512 || c->magic != 0x57554d45) {
        say("no installer window on %s (boot with -M iphone4,install-image=...)", md);
        return -1;
    }
    size = c->size;
    if (size > dsize) {
        say("system image (%llu bytes) larger than %s (%llu)", size, dst, dsize);
        return -1;
    }
    buf = valloc(1 << 20);
    if (same_as_window(in, out, ctrl, win, sector, buf, 0) &&
        same_as_window(in, out, ctrl, win, sector, buf, (size - 1) / WINDOW_BYTES * WINDOW_BYTES)) {
        say("system image already on %s", dst);
        return 0;
    }
    say("copying %llu-byte system image to %s", size, dst);
    for (off = 0; off < size; off += WINDOW_BYTES) {
        uint64_t n, k;

        memset(sector, 0, sizeof(sector));
        c->offset = off;
        c->cmd = 1;
        if (pwrite(in, sector, 512, ctrl) != 512 || pread(in, sector, 512, ctrl) != 512 ||
            c->loaded_offset != off) {
            say("window load at %llu failed", off);
            return -1;
        }
        n = c->loaded_len;
        for (k = 0; k < n; k += 1 << 20) {
            uint32_t len = n - k < (1 << 20) ? n - k : 1 << 20;
            uint32_t padded = (len + bs - 1) / bs * bs;

            if (pread(in, buf, 1 << 20, win + k) != 1 << 20) {
                say("read window: %s", strerror(errno));
                return -1;
            }
            memset(buf + len, 0, padded - len);
            if (pwrite(out, buf, padded, off + k) != (ssize_t)padded) {
                say("write %s @%llu: %s", dst, off + k, strerror(errno));
                return -1;
            }
        }
        say("  %llu / %llu MB", (off + n) >> 20, size >> 20);
    }
    ioctl(out, DKIOCSYNCHRONIZECACHE);
    close(out);
    close(in);
    free(buf);
    return 0;
}

/* fixup_var: the Data volume starts as a copy of the system's /private/var */
static int fixup_var(const char *from, const char *to)
{
    DIR *d = opendir(from);
    struct dirent *e;
    struct stat st;
    char a[1024], b[1024];
    int bad = 0;

    if (!d) {
        say("%s: %s", from, strerror(errno));
        return -1;
    }
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) {
            continue;
        }
        snprintf(a, sizeof(a), "%s/%s", from, e->d_name);
        snprintf(b, sizeof(b), "%s/%s", to, e->d_name);
        if (copyfile(a, b, NULL, COPYFILE_ALL | COPYFILE_RECURSIVE | COPYFILE_NOFOLLOW) < 0) {
            say("copy %s: %s", a, strerror(errno));
            bad++;
        }
    }
    closedir(d);
    if (stat(from, &st) == 0) {
        chown(to, st.st_uid, st.st_gid);
        chmod(to, st.st_mode & 07777);
    }
    return bad ? -1 : 0;
}

/* ramrod_update_fstab_with_devnodes */
/*
 * Files tools/mksystem.sh adds to the System image are new there, and the
 * Mac creates them as its user (it can't make root-owned files without
 * sudo); files it replaces keep Apple's ownership. launchctl skips job
 * plists not owned by root ("Dubious ownership"), so give them to root.
 */
static void fix_owners(const char *root)
{
    static const char *const added[] = {
        "/usr/lib/libemuload.dylib",
        "/usr/libexec/emu-appd",
        "/System/Library/LaunchDaemons/com.emu.appd.plist",
        "/private/etc/launchd.conf",
        "/Applications/Store.app",
    };
    char path[512], file[768];
    unsigned i;
    DIR *d;
    struct dirent *e;

    for (i = 0; i < sizeof(added) / sizeof(added[0]); i++) {
        snprintf(path, sizeof(path), "%s%s", root, added[i]);
        chown(path, 0, 0);
    }
    /* the Store app's bundle is flat: its files too */
    snprintf(path, sizeof(path), "%s/Applications/Store.app", root);
    if ((d = opendir(path))) {
        while ((e = readdir(d))) {
            snprintf(file, sizeof(file), "%s/%s", path, e->d_name);
            chown(file, 0, 0);
        }
        closedir(d);
    }
}

/*
 * installd keeps a cache of the apps it knows (system and user) and hands
 * SpringBoard that; it doesn't look at /Applications again while the cache
 * exists. After a new System image, drop it: installd rebuilds it at boot
 * from /Applications and the user apps' containers, so new system apps (the
 * Store) show up. Nothing else is in it. SpringBoard's icon image caches
 * go too (it redraws them).
 */
/* rm -r, at most depth levels down (caches are shallow) */
static int remove_tree(const char *path, int depth)
{
    struct stat st;
    DIR *d;
    struct dirent *e;
    char sub[1024];

    if (lstat(path, &st)) {
        return -1;
    }
    if (!S_ISDIR(st.st_mode)) {
        return unlink(path);
    }
    if (depth > 0 && (d = opendir(path))) {
        while ((e = readdir(d))) {
            if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) {
                snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
                remove_tree(sub, depth - 1);
            }
        }
        closedir(d);
    }
    return rmdir(path);
}

static void drop_app_cache(void)
{
    static const char cache[] =
        "/private/var/mnt2/mobile/Library/Caches/com.apple.mobile.installation.plist";

    mkdir("/private/var/mnt2", 0755);
    if (run("/sbin/mount_hfs", "/dev/disk0s1s2", "/private/var/mnt2", NULL)) {
        say("Data volume not mounted; installd's app cache kept");
        return;
    }
    say("dropping installd's app cache: %s", unlink(cache) ? strerror(errno) : "done");
    /*
     * and SpringBoard's rendered icons, so changed icons show: whatever in
     * Caches is an image or icon cache (a file, or a folder of them). The
     * rest is listed, to know what's there.
     */
    static const char caches[] = "/private/var/mnt2/mobile/Library/Caches";
    DIR *d = opendir(caches);
    struct dirent *e;
    char path[512];
    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.') {
            continue;
        }
        if (!strstr(e->d_name, "imagecache") && !strstr(e->d_name, "IconCache")) {
            say("  Caches/%s", e->d_name);
            continue;
        }
        snprintf(path, sizeof(path), "%s/%s", caches, e->d_name);
        say("dropping Caches/%s: %s", e->d_name, remove_tree(path, 4) ? strerror(errno) : "done");
    }
    if (d) {
        closedir(d);
    }
    sync();
    unmount("/private/var/mnt2", 0);
}

static int write_fstab(const char *root)
{
    static const char fstab[] =
        "/dev/disk0s1s1 / hfs ro 0 1\n"
        "/dev/disk0s1s2 /private/var hfs rw,nosuid,nodev 0 2\n";
    char path[256];
    int fd;

    snprintf(path, sizeof(path), "%s/private/etc/fstab", root);
    fd = open(path, O_WRONLY | O_TRUNC | O_CREAT, 0644);
    if (fd < 0 || write(fd, fstab, sizeof(fstab) - 1) != sizeof(fstab) - 1) {
        say("%s: %s", path, strerror(errno));
        return -1;
    }
    close(fd);
    return 0;
}

/*
 * IOKit, declared by hand (the macOS SDK's IOKit headers don't target iOS).
 * AppleEffaceableStorageUserClient: selector 3 isFormatted, 4 format.
 */
typedef unsigned int io_obj;
extern unsigned int kIOMasterPortDefault;
void *IOServiceMatching(const char *);
io_obj IOServiceGetMatchingService(unsigned int, void *);
int IOServiceOpen(io_obj, unsigned int, unsigned int, unsigned int *);
int IOConnectCallScalarMethod(unsigned int, unsigned int, const uint64_t *, uint32_t,
                              uint64_t *, uint32_t *);
int IOServiceClose(unsigned int);
extern unsigned int mach_task_self_;

static int format_effaceable(void)
{
    io_obj svc = IOServiceGetMatchingService(kIOMasterPortDefault,
                                             IOServiceMatching("AppleEffaceableStorage"));
    unsigned int conn = 0;
    uint64_t formatted = 0;
    uint32_t n = 1;
    int r;

    if (!svc || IOServiceOpen(svc, mach_task_self_, 0, &conn)) {
        say("no effaceable storage");
        return -1;
    }
    r = IOConnectCallScalarMethod(conn, 3, NULL, 0, &formatted, &n);
    if (r == 0 && !formatted) {
        n = 0;
        r = IOConnectCallScalarMethod(conn, 4, NULL, 0, NULL, &n);
        say("effaceable storage format -> %#x", r);
    } else {
        say("effaceable storage formatted: %llu (%#x)", formatted, r);
    }
    IOServiceClose(conn);
    return r ? -1 : 0;
}

/* create_system_keybag, the way restored does it */
static int create_keybag(const char *var)
{
    void *h = dlopen("/System/Library/PrivateFrameworks/MobileKeyBag.framework/MobileKeyBag", 1);
    int (*create)(void *, const char *) = h ? dlsym(h, "MKBKeyBagCreateSystem") : NULL;
    char dir[256];
    int r;

    if (!create) {
        say("MobileKeyBag: %s", dlerror());
        return -1;
    }
    snprintf(dir, sizeof(dir), "%s/keybags", var);
    mkdir(dir, 0700);
    r = create(NULL, var);
    say("MKBKeyBagCreateSystem(%s) -> %d", var, r);
    return r;
}

static int bootarg(const char *arg)
{
    char args[1024] = "";
    size_t len = sizeof(args) - 1;

    return sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 && strstr(args, arg);
}

/* emu-install=logs: print the crash reports on the installed Data volume */
static void cat_dir(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    char path[1024], buf[4096];

    say("listing %s: %s", dir, d ? "ok" : strerror(errno));
    while (d && (e = readdir(d))) {
        int fd;
        ssize_t n;

        if (e->d_name[0] == '.') {
            continue;
        }
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        if (e->d_type == DT_DIR) {
            cat_dir(path);
            continue;
        }
        if (!strstr(e->d_name, ".plist") && !strstr(e->d_name, ".crash") &&
            !strstr(e->d_name, ".ips")) {
            say("  %s", path);
            continue;
        }
        fd = open(path, O_RDONLY);
        say("CRASHLOG-BEGIN %s (%s)", path, fd < 0 ? strerror(errno) : "ok");
        while (fd >= 0 && (n = read(fd, buf, sizeof(buf))) > 0) {
            write(con, buf, n);
        }
        say("CRASHLOG-END");
        if (fd >= 0) {
            close(fd);
        }
    }
    if (d) {
        closedir(d);
    }
}

static int dump_logs(void)
{
    mkdir("/private/var/mnt2", 0755);
    if (run("/sbin/mount_hfs", "/dev/disk0s1s2", "/private/var/mnt2", NULL)) {
        return 1;
    }
    cat_dir("/private/var/mnt2/mobile/Library/Logs/CrashReporter");
    cat_dir("/private/var/mnt2/root/Library/Logs/CrashReporter");
    cat_dir("/private/var/mnt2/logs");
    unmount("/private/var/mnt2", 0);
    say("complete");
    return 0;
}

static int system_only(void)
{
    char args[1024] = "";
    size_t len = sizeof(args) - 1;

    return sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 &&
           strstr(args, "emu-install=system");
}

int main(int argc, char **argv)
{
    say("starting");
    if (bootarg("emu-install=logs")) {
        wait_for("/dev/disk0s1s2", 60);
        return dump_logs();
    }
    list_disks();

    if (wait_for("/dev/disk0", 5) != 0) {
        say("partitioning NAND");
        run("/usr/local/bin/ioflashstoragetool", "--verbose", "format",
            "s5l8930x", NULL);
        if (wait_for("/dev/disk0", 120) != 0) {
            say("no /dev/disk0 after partitioning");
        }
    }
    list_disks();

    if (wait_for("/dev/disk0s1", 10) != 0) {
        say("writing LwVM header");
        format_lwvm("/dev/rdisk0");
        if (wait_for("/dev/disk0s1", 60) != 0) {
            say("no /dev/disk0s1 after LwVM format");
        }
        list_disks();
    }
    if (wait_for("/dev/disk0s1s2", 10) != 0) {
        say("creating System and Data partitions");
        write_gpt("/dev/rdisk0s1", SYSTEM_BYTES);
        if (wait_for("/dev/disk0s1s2", 60) != 0) {
            say("no /dev/disk0s1s2 after GPT");
        }
        list_disks();
    }
    /* restored: format_effaceable_storage right after partitioning */
    format_effaceable();
    if (copy_system_image("/dev/rmd0", "/dev/rdisk0s1s1")) {
        say("FAILED: system image");
        return 1;
    }
    if (system_only()) {
        /* emu-install=system: new System image, Data (user state) kept */
        mkdir("/private/var/mnt1", 0755);
        if (run("/sbin/mount_hfs", "/dev/disk0s1s1", "/private/var/mnt1", NULL) ||
            write_fstab("/private/var/mnt1")) {
            say("FAILED: fstab");
            return 1;
        }
        fix_owners("/private/var/mnt1");
        sync();
        unmount("/private/var/mnt1", 0);
        drop_app_cache();
        say("complete");
        return 0;
    }
    if (run("/sbin/newfs_hfs", "-s", "-J", "-P", "-b", "8192", "-n",
            "a=8192,c=8192,e=8192", "-v", "Data", "/dev/rdisk0s1s2", NULL)) {
        say("FAILED: newfs Data");
        return 1;
    }
    mkdir("/private/var/mnt1", 0755);
    mkdir("/private/var/mnt2", 0755);
    if (run("/sbin/mount_hfs", "/dev/disk0s1s1", "/private/var/mnt1", NULL) ||
        run("/sbin/mount_hfs", "/dev/disk0s1s2", "/private/var/mnt2", NULL)) {
        say("FAILED: mount");
        return 1;
    }
    if (fixup_var("/private/var/mnt1/private/var", "/private/var/mnt2") ||
        write_fstab("/private/var/mnt1")) {
        say("FAILED: fixup");
    }
    fix_owners("/private/var/mnt1");
    create_keybag("/private/var/mnt2");
    sync();
    unmount("/private/var/mnt2", 0);
    unmount("/private/var/mnt1", 0);
    sync();
    say("complete");
    return 0;
}
