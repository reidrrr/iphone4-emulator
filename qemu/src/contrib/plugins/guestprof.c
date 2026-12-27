/*
 * Guest instruction profile by translation block, with external control.
 *
 * Counts instructions executed per block (inline, cheap). A thread of the
 * plugin polls dir= for two flag files: "reset" zeroes the counters, "dump"
 * writes "pc insns executed" for every block that ran, most
 * executed instructions first, to dir/prof.txt. Both files are removed once
 * handled. Profile a stretch of activity with
 *   touch DIR/reset; <do things>; touch DIR/dump
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <glib.h>
#include <stdio.h>
#include <unistd.h>
#include <qemu-plugin.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

typedef struct {
    uint64_t pc;
    unsigned insns;
    struct qemu_plugin_scoreboard *count;   /* instructions executed */
} Block;

static GHashTable *blocks;
static uint64_t watch_pc[8];
static int n_watch;
static GHashTable *chains;          /* "lr ret1 ret2 ..." -> count */
static struct qemu_plugin_register *reg_r7, *reg_lr;
static GMutex lock;
static const char *dir = ".";

static guint block_hash(gconstpointer p)
{
    const Block *b = p;
    return g_int64_hash(&b->pc) ^ b->insns;
}

static gboolean block_equal(gconstpointer a, gconstpointer b)
{
    const Block *x = a, *y = b;
    return x->pc == y->pc && x->insns == y->insns;
}

static uint64_t block_count(Block *b)
{
    return qemu_plugin_u64_sum(qemu_plugin_scoreboard_u64(b->count));
}

static gint by_count(gconstpointer a, gconstpointer b)
{
    uint64_t x = block_count((Block *)a), y = block_count((Block *)b);
    return x > y ? -1 : x < y;
}

static bool take_flag(const char *name)
{
    g_autofree char *path = g_build_filename(dir, name, NULL);

    if (access(path, F_OK) != 0) {
        return false;
    }
    unlink(path);
    return true;
}

static void dump(void)
{
    g_autofree char *path = g_build_filename(dir, "prof.txt", NULL);
    GList *list, *it;
    FILE *f = fopen(path, "w");

    if (!f) {
        return;
    }
    g_mutex_lock(&lock);
    list = g_list_sort(g_hash_table_get_values(blocks), by_count);
    for (it = list; it; it = it->next) {
        Block *b = it->data;
        uint64_t n = block_count(b);

        if (!n) {
            break;
        }
        fprintf(f, "%08" PRIx64 " %u %" PRIu64 "\n", b->pc, b->insns, n);
    }
    g_list_free(list);
    g_mutex_unlock(&lock);
    fclose(f);
}

static uint32_t read_u32(struct qemu_plugin_register *r)
{
    g_autoptr(GByteArray) b = g_byte_array_new();
    uint32_t v = 0;

    if (qemu_plugin_read_register(r, b) && b->len >= 4) {
        memcpy(&v, b->data, 4);
    }
    return v;
}

static void watch_hit(unsigned int vcpu, void *udata)
{
    GString *key = g_string_new(NULL);
    uint32_t fp = read_u32(reg_r7);
    gpointer old;

    g_string_append_printf(key, "%08" PRIx64 " lr=%08x",
                           (uint64_t)(uintptr_t)udata, read_u32(reg_lr));
    for (int i = 0; i < 10 && fp; i++) {
        g_autoptr(GByteArray) b = g_byte_array_new();
        uint32_t fr[2];

        if (!qemu_plugin_read_memory_vaddr(fp, b, 8) || b->len < 8) {
            break;
        }
        memcpy(fr, b->data, 8);
        g_string_append_printf(key, " %08x", fr[1]);
        if (fr[0] <= fp) {
            break;
        }
        fp = fr[0];
    }
    g_mutex_lock(&lock);
    old = g_hash_table_lookup(chains, key->str);
    g_hash_table_insert(chains, g_strdup(key->str),
                        GUINT_TO_POINTER(GPOINTER_TO_UINT(old) + 1));
    g_mutex_unlock(&lock);
    g_string_free(key, true);
}

static void dump_chains(void)
{
    g_autofree char *path = g_build_filename(dir, "callers.txt", NULL);
    GHashTableIter it;
    gpointer k, v;
    FILE *f;

    if (!chains || !(f = fopen(path, "w"))) {
        return;
    }
    g_mutex_lock(&lock);
    g_hash_table_iter_init(&it, chains);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        fprintf(f, "%u %s\n", GPOINTER_TO_UINT(v), (char *)k);
    }
    g_mutex_unlock(&lock);
    fclose(f);
}

static void vcpu_init(qemu_plugin_id_t id, unsigned int vcpu)
{
    g_autoptr(GArray) regs = qemu_plugin_get_registers();

    for (guint i = 0; i < regs->len; i++) {
        qemu_plugin_reg_descriptor *d =
            &g_array_index(regs, qemu_plugin_reg_descriptor, i);

        if (!strcmp(d->name, "r7")) {
            reg_r7 = d->handle;
        } else if (!strcmp(d->name, "lr") || !strcmp(d->name, "r14")) {
            reg_lr = d->handle;
        }
    }
}

static void reset(void)
{
    GHashTableIter iter;
    gpointer v;

    g_mutex_lock(&lock);
    g_hash_table_iter_init(&iter, blocks);
    while (g_hash_table_iter_next(&iter, NULL, &v)) {
        Block *b = v;
        qemu_plugin_u64_set(qemu_plugin_scoreboard_u64(b->count), 0, 0);
    }
    g_mutex_unlock(&lock);
}

/* Polls from its own thread: a busy vCPU may never go idle. */
static gpointer poll_flags(gpointer unused)
{
    for (;;) {
        if (take_flag("reset")) {
            reset();
            if (chains) {
                g_mutex_lock(&lock);
                g_hash_table_remove_all(chains);
                g_mutex_unlock(&lock);
            }
        }
        if (take_flag("dump")) {
            dump();
            dump_chains();
        }
        g_usleep(100 * 1000);
    }
    return NULL;
}

static void vcpu_tb_trans(qemu_plugin_id_t id, struct qemu_plugin_tb *tb)
{
    Block key = { .pc = qemu_plugin_tb_vaddr(tb),
                  .insns = qemu_plugin_tb_n_insns(tb) };
    Block *b;

    g_mutex_lock(&lock);
    b = g_hash_table_lookup(blocks, &key);
    if (!b) {
        b = g_new0(Block, 1);
        *b = key;
        b->count = qemu_plugin_scoreboard_new(sizeof(uint64_t));
        g_hash_table_insert(blocks, b, b);
    }
    g_mutex_unlock(&lock);
    qemu_plugin_register_vcpu_tb_exec_inline_per_vcpu(
        tb, QEMU_PLUGIN_INLINE_ADD_U64,
        qemu_plugin_scoreboard_u64(b->count), b->insns);
    for (int i = 0; i < n_watch; i++) {
        if (key.pc == watch_pc[i] && reg_r7 && reg_lr) {
            qemu_plugin_register_vcpu_tb_exec_cb(tb, watch_hit,
                                                 QEMU_PLUGIN_CB_R_REGS,
                                                 (void *)(uintptr_t)key.pc);
        }
    }
}

QEMU_PLUGIN_EXPORT
int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info,
                        int argc, char **argv)
{
    for (int i = 0; i < argc; i++) {
        if (g_str_has_prefix(argv[i], "dir=")) {
            dir = g_strdup(argv[i] + 4);
        } else if (g_str_has_prefix(argv[i], "watch=")) {
            g_auto(GStrv) pcs = g_strsplit(argv[i] + 6, ":", 8);

            for (int j = 0; pcs[j] && n_watch < 8; j++) {
                watch_pc[n_watch++] = g_ascii_strtoull(pcs[j], NULL, 16);
            }
            chains = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                           NULL);
        }
    }
    blocks = g_hash_table_new(block_hash, block_equal);
    qemu_plugin_register_vcpu_init_cb(id, vcpu_init);
    qemu_plugin_register_vcpu_tb_trans_cb(id, vcpu_tb_trans);
    g_thread_new("guestprof", poll_flags, NULL);
    return 0;
}
