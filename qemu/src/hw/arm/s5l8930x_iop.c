/*
 * S5L8930X IOP co-processor ("iop,s5l8930x"), modelled at the level of its
 * host interface rather than by running its firmware.
 *
 * Host interface (from EmbeddedIOP.kext, AppleARM7M.kext and the firmware
 * image embedded in the kernelcache):
 *   ctrl  +0x100  0x10 = stop (acked by bit 1), 1 = run
 *         +0x110  physical address of the firmware image
 *   The image's configuration block ("ncfg") is at image + 0x17000:
 *         +0x10 + 8n  ring address of endpoint n (IOP view)
 *         +0x14 + 8n  slot count of endpoint n
 *   IOP view of host memory: host physical ^ 0x80000000.
 *   Ring slot n is at ring + 64n; word 0 = message address | owner bit.
 *   Doorbell host->IOP: IOP VIC SOFTINT (+0x18). IOP->host: IRQ 3, pulsed
 *   (edge-latched in the VIC).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "system/address-spaces.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "system/block-backend.h"
#include "block/block_int.h"
#include "qapi/error.h"
#include "hw/arm/s5l8930x.h"

OBJECT_DECLARE_SIMPLE_TYPE(S5L8930XIOPState, S5L8930X_IOP)

#define IOP_ENDPOINTS   10
#define NCFG_OFFSET     0x17000

struct S5L8930XIOPState {
    SysBusDevice parent_obj;
    MemoryRegion ctrl_mr, vic_mr;
    qemu_irq irq;
    uint32_t ctrl[0x400];
    uint32_t vic[0x400];
    /* last word 0 seen per slot, to notice newly posted messages */
    uint32_t slot_seen[IOP_ENDPOINTS][16];

    /* NAND */
    BlockBackend *blk;
    int raw_fd;                 /* direct fd for raw local image (skips aio_poll) */
    uint32_t nand_ces, nand_blocks, nand_block_pages, nand_page_bytes;
    uint32_t spare_bytes, meta_bytes;
    uint8_t nand_id[8];
    uint8_t *pagebuf, *xferbuf, *batchbuf;

    /* SDIO service (endpoint 3) */
    DeviceState *sdio_card;
    uint8_t *sdiobuf;
    unsigned sdio_logged;
};

/* Message tracing: set IOP_DEBUG in the environment (output goes to -D). */
static bool iop_debug;
#define IOP_LOG(...) do { if (iop_debug) { qemu_log(__VA_ARGS__); } } while (0)

static uint32_t rd32(hwaddr a)
{
    return ldl_le_phys(&address_space_memory, a);
}

static void wr32(hwaddr a, uint32_t v)
{
    stl_le_phys(&address_space_memory, a, v);
}

/*
 * IOP addresses for host DRAM have bit 31 set (host physical ^ 0x80000000).
 * Some endpoints post host physical addresses as-is.
 */
static hwaddr to_host(uint32_t iop_addr)
{
    return iop_addr & 0x80000000u ? iop_addr ^ 0x80000000u : iop_addr;
}

static hwaddr iop_ncfg(S5L8930XIOPState *s)
{
    return (hwaddr)s->ctrl[0x110 / 4] + NCFG_OFFSET;
}

static void iop_dump(const char *what, int ep, int slot, uint32_t w0)
{
    hwaddr m = to_host(w0 & ~3u);
    uint32_t v[8];
    int i;

    for (i = 0; i < 8; i++) {
        v[i] = rd32(m + 4 * i);
    }
    IOP_LOG("iop: %s ep%d slot%d %#010x: %08x %08x %08x %08x "
             "%08x %08x %08x %08x\n", what, ep, slot, w0,
             v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
}

/*
 * NAND behind the IOP's FMI service (endpoint 5 = FMI0). The kernel's
 * AppleIOPFMI posts 0x200-byte commands; the firmware's fmi_message_process
 * (iop_fw +0x14c0) dispatches on word 0 and writes a status to word 2:
 * 1 success, 2 every page read was blank, 0x80000023 some were,
 * 0x80000013 erase failed, 0x80000004 opcode not implemented.
 *
 * Pages live in the -drive if=mtd image, one slot of page + 512 bytes each:
 *   +0          data
 *   +page       state byte: 0 erased (so a sparse, zeroed image is a blank
 *               chip), 1 programmed
 *   +page+16    metadata (up to 64 bytes)
 *   +page+128   spare, for raw access
 * Erasing a block punches a hole over its slots (discard=unmap on the
 * drive), so the image file only grows with live data.
 * FMI AES and whitening are symmetric round trips, so data is stored as the
 * host hands it over, and handed back the same way.
 */
enum {
    FMI_SET_CONFIG = 1, FMI_RESET = 2, FMI_ERASE_SINGLE = 3,
    FMI_READ_SINGLE = 4, FMI_READ_RAW = 5, FMI_WRITE_SINGLE = 6,
    FMI_WRITE_RAW = 7, FMI_READ_MULTIPLE = 8, FMI_WRITE_MULTIPLE = 9,
    FMI_WRITE_BOOTPAGE = 10, FMI_READ_BOOTPAGE = 11, FMI_ERASE_MULTIPLE = 12,
    FMI_READ_CHIP_IDS = 20,
};

#define ST_OK           1
#define ST_BLANK        2
#define ST_SOME_BLANK   0x80000023u
#define ST_ERASE_FAIL   0x80000013u
#define ST_WRITE_FAIL   0x80000015u
#define ST_UNIMPL       0x80000004u
#define ST_BAD_PARAM    0x80000005u

#define SLOT_STATE      0
#define SLOT_META       16
#define SLOT_SPARE      128
#define SLOT_EXTRA      512
#define META_MAX        64
#define BOOTPAGE_BYTES  0x600

static uint64_t nand_slot(S5L8930XIOPState *s, uint32_t ce, uint32_t page)
{
    return ((uint64_t)ce * s->nand_blocks * s->nand_block_pages + page) *
           (s->nand_page_bytes + SLOT_EXTRA);
}

static bool nand_valid(S5L8930XIOPState *s, uint32_t ce, uint32_t page)
{
    return s->blk && ce < s->nand_ces &&
           page < s->nand_blocks * s->nand_block_pages;
}

#define NAND_BATCH_MAX  16

static ssize_t iop_pread_full(int fd, uint8_t *buf, size_t len, off_t off)
{
    size_t done = 0;

    while (done < len) {
        ssize_t r = pread(fd, buf + done, len - done, off + done);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (r == 0) {
            memset(buf + done, 0, len - done);
            return len;
        }
        done += r;
    }
    return done;
}

static ssize_t iop_pwrite_full(int fd, const uint8_t *buf, size_t len, off_t off)
{
    size_t done = 0;

    while (done < len) {
        ssize_t r = pwrite(fd, buf + done, len - done, off + done);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        done += r;
    }
    return done;
}

/* Returns false for a blank page, filling data/meta with 0xff. */
static bool nand_read(S5L8930XIOPState *s, uint32_t ce, uint32_t page,
                      uint8_t *data, uint8_t *extra)
{
    uint32_t pb = s->nand_page_bytes;
    uint32_t slot_sz = pb + SLOT_EXTRA;
    bool ok;

    if (nand_valid(s, ce, page)) {
        uint64_t off = nand_slot(s, ce, page);
        if (s->raw_fd >= 0) {
            ok = iop_pread_full(s->raw_fd, s->pagebuf, slot_sz, off) >= 0;
        } else {
            ok = blk_pread(s->blk, off, slot_sz, s->pagebuf, 0) >= 0;
        }
        if (ok && s->pagebuf[pb + SLOT_STATE]) {
            memcpy(data, s->pagebuf, pb);
            memcpy(extra, s->pagebuf + pb, SLOT_EXTRA);
            return true;
        }
    }
    memset(data, 0xff, pb);
    memset(extra, 0xff, SLOT_EXTRA);
    return false;
}

static bool nand_write(S5L8930XIOPState *s, uint32_t ce, uint32_t page,
                       const uint8_t *data, const uint8_t *meta, int metalen,
                       const uint8_t *spare, int sparelen)
{
    uint32_t pb = s->nand_page_bytes;
    uint8_t *b = s->pagebuf;
    uint64_t off;

    if (!nand_valid(s, ce, page)) {
        return false;
    }
    memcpy(b, data, pb);
    memset(b + pb, 0xff, SLOT_EXTRA);
    b[pb + SLOT_STATE] = 1;
    if (meta) {
        memcpy(b + pb + SLOT_META, meta, MIN(metalen, META_MAX));
    }
    if (spare) {
        memcpy(b + pb + SLOT_SPARE, spare, MIN(sparelen, SLOT_EXTRA - SLOT_SPARE));
    }
    off = nand_slot(s, ce, page);
    if (s->raw_fd >= 0) {
        return iop_pwrite_full(s->raw_fd, b, pb + SLOT_EXTRA, off) >= 0;
    }
    return blk_pwrite(s->blk, off, pb + SLOT_EXTRA, b, 0) >= 0;
}

static bool nand_erase(S5L8930XIOPState *s, uint32_t ce, uint32_t block)
{
    uint32_t ppb = s->nand_block_pages;
    uint64_t off, len;
    uint8_t state;

    if (!nand_valid(s, ce, block * ppb)) {
        return false;
    }
    off = nand_slot(s, ce, block * ppb);
    len = (uint64_t)ppb * (s->nand_page_bytes + SLOT_EXTRA);
    /*
     * Punch a hole (-drive ...,discard=unmap): the image only holds pages
     * the FTL has live data in. Without discard, write zeroes instead,
     * which allocates the space.
     */
    if (blk_pdiscard(s->blk, off, len) == 0 &&
        blk_pread(s->blk, off + s->nand_page_bytes + SLOT_STATE, 1, &state, 0) >= 0 &&
        state == 0) {
        return true;
    }
    return blk_pwrite_zeroes(s->blk, off, len, 0) >= 0;
}

/*
 * A CDMA segment list, {address, length} pairs, walked as one byte stream.
 */
typedef struct {
    hwaddr list;
    uint32_t n, idx, used;
} SegCursor;

static void seg_init(SegCursor *c, uint32_t list, uint32_t list_bytes)
{
    c->list = to_host(list);
    c->n = list_bytes / 8;
    c->idx = c->used = 0;
}

static void seg_xfer(SegCursor *c, uint8_t *buf, uint32_t len, bool to_host_mem)
{
    while (len && c->idx < c->n) {
        uint32_t addr = rd32(c->list + 8 * c->idx);
        uint32_t seglen = rd32(c->list + 8 * c->idx + 4);
        uint32_t chunk = MIN(len, seglen - c->used);

        address_space_rw(&address_space_memory, to_host(addr) + c->used,
                         MEMTXATTRS_UNSPECIFIED, buf, chunk, to_host_mem);
        buf += chunk;
        len -= chunk;
        c->used += chunk;
        if (c->used == seglen) {
            c->idx++;
            c->used = 0;
        }
    }
}

static void host_rw(uint32_t iop_addr, void *buf, uint32_t len, bool write)
{
    address_space_rw(&address_space_memory, to_host(iop_addr),
                     MEMTXATTRS_UNSPECIFIED, buf, len, write);
}

static void fmi_log(hwaddr m, uint32_t op)
{
    int i;

    IOP_LOG("iop: fmi op %u:", op);
    for (i = 0; i < 0x28; i++) {
        IOP_LOG(" %08x", rd32(m + 4 * i));
    }
    IOP_LOG("\n");
}

static void fmi_page_status(S5L8930XIOPState *s, uint32_t corr, uint32_t idx,
                            bool clean)
{
    uint8_t v = clean ? 0xfe : 0;

    if (corr) {
        host_rw(corr + idx, &v, 1, true);
    }
}

static uint32_t fmi_read(S5L8930XIOPState *s, uint32_t count, uint32_t ces,
                         uint32_t pages, SegCursor *data, SegCursor *meta,
                         uint32_t corr, bool list)
{
    uint8_t extra[SLOT_EXTRA];
    uint32_t pb = s->nand_page_bytes;
    uint32_t slot_sz = pb + SLOT_EXTRA;
    uint32_t i = 0, clean = 0;

    if (s->raw_fd >= 0 && list) {
        uint16_t ce_arr[NAND_BATCH_MAX];
        uint32_t pg_arr[NAND_BATCH_MAX];

        while (i < count) {
            uint32_t batch = MIN(count - i, (uint32_t)NAND_BATCH_MAX);
            uint32_t k = 0;

            host_rw(ces + 2 * i, ce_arr, 2 * batch, false);
            host_rw(pages + 4 * i, pg_arr, 4 * batch, false);
            for (uint32_t j = 0; j < batch; j++) {
                ce_arr[j] = le16_to_cpu(ce_arr[j]);
                pg_arr[j] = le32_to_cpu(pg_arr[j]);
            }
            while (k < batch) {
                uint16_t ce0 = ce_arr[k];
                uint32_t pg0 = pg_arr[k];
                uint32_t run = 1;

                if (nand_valid(s, ce0, pg0)) {
                    while (k + run < batch && ce_arr[k + run] == ce0 &&
                           pg_arr[k + run] == pg0 + run &&
                           nand_valid(s, ce0, pg0 + run)) {
                        run++;
                    }
                    if (iop_pread_full(s->raw_fd, s->batchbuf,
                                       (size_t)run * slot_sz,
                                       nand_slot(s, ce0, pg0)) >= 0) {
                        for (uint32_t r = 0; r < run; r++) {
                            uint8_t *slot = s->batchbuf + (size_t)r * slot_sz;
                            if (slot[pb + SLOT_STATE]) {
                                seg_xfer(data, slot, pb, true);
                                seg_xfer(meta, slot + pb + SLOT_META,
                                         s->meta_bytes, true);
                                fmi_page_status(s, corr, i + k + r, false);
                            } else {
                                memset(s->xferbuf, 0xff, pb);
                                memset(extra, 0xff, s->meta_bytes);
                                seg_xfer(data, s->xferbuf, pb, true);
                                seg_xfer(meta, extra, s->meta_bytes, true);
                                fmi_page_status(s, corr, i + k + r, true);
                                clean++;
                            }
                        }
                        k += run;
                        continue;
                    }
                }
                bool ok = nand_read(s, ce0, pg0, s->xferbuf, extra);
                clean += !ok;
                seg_xfer(data, s->xferbuf, pb, true);
                seg_xfer(meta, extra + (ok ? SLOT_META : 0),
                         s->meta_bytes, true);
                fmi_page_status(s, corr, i + k, !ok);
                k++;
            }
            i += batch;
        }
        return !clean ? ST_OK : clean == count ? ST_BLANK : ST_SOME_BLANK;
    }

    for (i = 0; i < count; i++) {
        uint16_t ce;
        uint32_t page;
        bool ok;

        if (list) {
            host_rw(ces + 2 * i, &ce, 2, false);
            host_rw(pages + 4 * i, &page, 4, false);
            ce = le16_to_cpu(ce);
            page = le32_to_cpu(page);
        } else {
            ce = ces;
            page = pages;
        }
        ok = nand_read(s, ce, page, s->xferbuf, extra);
        clean += !ok;
        seg_xfer(data, s->xferbuf, pb, true);
        seg_xfer(meta, extra + (ok ? SLOT_META : 0), s->meta_bytes, true);
        fmi_page_status(s, corr, i, !ok);
    }
    return !clean ? ST_OK : clean == count ? ST_BLANK : ST_SOME_BLANK;
}

static uint32_t fmi_write(S5L8930XIOPState *s, uint32_t count, uint32_t ces,
                          uint32_t pages, SegCursor *data, SegCursor *meta,
                          bool list)
{
    uint8_t m[META_MAX];
    uint32_t pb = s->nand_page_bytes;
    uint32_t slot_sz = pb + SLOT_EXTRA;
    uint32_t i = 0;

    if (s->raw_fd >= 0 && list) {
        uint16_t ce_arr[NAND_BATCH_MAX];
        uint32_t pg_arr[NAND_BATCH_MAX];

        while (i < count) {
            uint32_t batch = MIN(count - i, (uint32_t)NAND_BATCH_MAX);
            uint32_t k = 0;

            host_rw(ces + 2 * i, ce_arr, 2 * batch, false);
            host_rw(pages + 4 * i, pg_arr, 4 * batch, false);
            for (uint32_t j = 0; j < batch; j++) {
                ce_arr[j] = le16_to_cpu(ce_arr[j]);
                pg_arr[j] = le32_to_cpu(pg_arr[j]);
            }
            while (k < batch) {
                uint16_t ce0 = ce_arr[k];
                uint32_t pg0 = pg_arr[k];
                uint32_t run = 1;

                if (!nand_valid(s, ce0, pg0)) {
                    return ST_WRITE_FAIL;
                }
                while (k + run < batch && ce_arr[k + run] == ce0 &&
                       pg_arr[k + run] == pg0 + run &&
                       nand_valid(s, ce0, pg0 + run)) {
                    run++;
                }
                for (uint32_t r = 0; r < run; r++) {
                    uint8_t *slot = s->batchbuf + (size_t)r * slot_sz;

                    seg_xfer(data, slot, pb, false);
                    memset(slot + pb, 0xff, SLOT_EXTRA);
                    slot[pb + SLOT_STATE] = 1;
                    seg_xfer(meta, m, s->meta_bytes, false);
                    memcpy(slot + pb + SLOT_META, m,
                           MIN(s->meta_bytes, META_MAX));
                }
                if (iop_pwrite_full(s->raw_fd, s->batchbuf,
                                    (size_t)run * slot_sz,
                                    nand_slot(s, ce0, pg0)) < 0) {
                    return ST_WRITE_FAIL;
                }
                k += run;
            }
            i += batch;
        }
        return ST_OK;
    }

    for (i = 0; i < count; i++) {
        uint16_t ce;
        uint32_t page;

        if (list) {
            host_rw(ces + 2 * i, &ce, 2, false);
            host_rw(pages + 4 * i, &page, 4, false);
            ce = le16_to_cpu(ce);
            page = le32_to_cpu(page);
        } else {
            ce = ces;
            page = pages;
        }
        seg_xfer(data, s->xferbuf, pb, false);
        seg_xfer(meta, m, s->meta_bytes, false);
        if (!nand_write(s, ce, page, s->xferbuf, m, s->meta_bytes, NULL, 0)) {
            return ST_WRITE_FAIL;
        }
    }
    return ST_OK;
}

static uint32_t fmi_command(S5L8930XIOPState *s, hwaddr m)
{
    uint32_t op = rd32(m), w[0x28];
    uint32_t pb = s->nand_page_bytes;
    SegCursor data, meta;
    uint8_t extra[SLOT_EXTRA];
    int i;

    for (i = 0; i < 0x28; i++) {
        w[i] = rd32(m + 4 * i);
    }
#define W(off) w[(off) / 4]
    if (op != FMI_READ_MULTIPLE && op != FMI_WRITE_MULTIPLE &&
        op != FMI_READ_SINGLE && op != FMI_WRITE_SINGLE) {
        fmi_log(m, op);
    }

    switch (op) {
    case FMI_SET_CONFIG:
        /* +0x2c bytes per page, +0x9c metadata bytes per page */
        s->meta_bytes = MIN(W(0x9c), META_MAX);
        IOP_LOG("iop: fmi config: page %u bytes, meta %u bytes\n",
                 W(0x2c), W(0x9c));
        return ST_OK;

    case FMI_RESET:
        return ST_OK;

    case FMI_READ_CHIP_IDS: {
        /* 16 CEs x 5 ID bytes */
        uint8_t ids[16 * 5] = { 0 };
        for (i = 0; i < s->nand_ces && i < 16; i++) {
            memcpy(ids + 5 * i, s->nand_id, 5);
        }
        host_rw(W(0x18), ids, sizeof(ids), true);
        return ST_OK;
    }

    case FMI_ERASE_SINGLE:
        wr32(m + 0x20, 0);
        wr32(m + 0x28, 0);
        return nand_erase(s, W(0x18) & 0xffff, W(0x1c)) ? ST_OK : ST_ERASE_FAIL;

    case FMI_ERASE_MULTIPLE: {
        /* +0x18 count, +0x1c CE (u16 x 16), +0x3c block (u32 x 16) */
        uint32_t n = MIN(W(0x18), 16);
        for (i = 0; i < n; i++) {
            uint16_t ce = w[0x1c / 4 + i / 2] >> (16 * (i & 1));
            if (!nand_erase(s, ce, w[0x3c / 4 + i])) {
                wr32(m + 0x7c, ce);
                return ST_ERASE_FAIL;
            }
        }
        wr32(m + 0x7c, 0);
        wr32(m + 0x88, 0);
        return ST_OK;
    }

    case FMI_READ_SINGLE: {
        /* +0x18 CE, +0x1c page, +0x20 data, +0x24 meta, +0x28 corrections */
        bool ok = nand_read(s, W(0x18) & 0xffff, W(0x1c), s->xferbuf, extra);

        host_rw(W(0x20), s->xferbuf, pb, true);
        if (W(0x24)) {
            host_rw(W(0x24), extra + (ok ? SLOT_META : 0), s->meta_bytes, true);
        }
        fmi_page_status(s, W(0x28), 0, !ok);
        return ok ? ST_OK : ST_BLANK;
    }

    case FMI_WRITE_SINGLE: {
        uint8_t mt[META_MAX] = { 0 };
        host_rw(W(0x20), s->xferbuf, pb, false);
        if (W(0x24)) {
            host_rw(W(0x24), mt, s->meta_bytes, false);
        }
        return nand_write(s, W(0x18) & 0xffff, W(0x1c), s->xferbuf, mt,
                          s->meta_bytes, NULL, 0) ? ST_OK : ST_WRITE_FAIL;
    }

    case FMI_READ_MULTIPLE: {
        /*
         * +0x18 count, +0x1c CE array (u16), +0x20 page array (u32),
         * +0x24/+0x28 data segments/bytes, +0x2c/+0x30 meta segments/bytes,
         * +0x34 per-page corrections (u8)
         */
        uint32_t st;
        seg_init(&data, W(0x24), W(0x28));
        seg_init(&meta, W(0x2c), W(0x30));
        st = fmi_read(s, W(0x18), W(0x1c), W(0x20), &data, &meta, W(0x34), true);
        wr32(m + 0x6c, 0);
        wr32(m + 0x70, 0);
        wr32(m + 0x78, 0xffffffff);
        return st;
    }

    case FMI_WRITE_MULTIPLE: {
        uint32_t st;
        seg_init(&data, W(0x24), W(0x28));
        seg_init(&meta, W(0x2c), W(0x30));
        st = fmi_write(s, W(0x18), W(0x1c), W(0x20), &data, &meta, true);
        wr32(m + 0x6c, 0);
        wr32(m + 0x78, 0xffffffff);
        return st;
    }

    case FMI_READ_RAW: {
        /* +0x20: page data followed by the spare area */
        bool ok = nand_read(s, W(0x18) & 0xffff, W(0x1c), s->xferbuf, extra);
        host_rw(W(0x20), s->xferbuf, pb, true);
        host_rw(W(0x20) + pb, extra + (ok ? SLOT_SPARE : 0), s->spare_bytes,
                true);
        return ST_OK;
    }

    case FMI_WRITE_RAW:
        host_rw(W(0x20), s->xferbuf, pb, false);
        host_rw(W(0x20) + pb, extra, s->spare_bytes, false);
        return nand_write(s, W(0x18) & 0xffff, W(0x1c), s->xferbuf, NULL, 0,
                          extra, s->spare_bytes) ? ST_OK : ST_WRITE_FAIL;

    case FMI_READ_BOOTPAGE: {
        bool ok = nand_read(s, W(0x18) & 0xffff, W(0x1c), s->xferbuf, extra);
        host_rw(W(0x20), s->xferbuf, BOOTPAGE_BYTES, true);
        return ok ? ST_OK : ST_BLANK;
    }

    case FMI_WRITE_BOOTPAGE:
        memset(s->xferbuf, 0xff, pb);
        host_rw(W(0x20), s->xferbuf, BOOTPAGE_BYTES, false);
        return nand_write(s, W(0x18) & 0xffff, W(0x1c), s->xferbuf, NULL, 0,
                          NULL, 0) ? ST_OK : ST_WRITE_FAIL;
    }
#undef W
    qemu_log_mask(LOG_UNIMP, "iop: fmi op %u not implemented\n", op);
    return ST_UNIMPL;
}

/*
 * SDIO service, endpoint 3 (the firmware's "sdio message" task, iop_fw
 * +0x18e0; host side AppleIOPSDIO). 0x200-byte messages: +0 opcode,
 * +8 status (0 ok, 0x607 command timeout), +0xc SDHC base, +0x10 slot
 * handle, then per opcode:
 *   1 ping        2 start slot (handle returned at +0x10)   3 stop slot
 *   4 reset       5 bus parameters (clock, width)
 *   6 command     +0x14 index (u16), +0x18 argument; response +0x1c..+0x28
 *   7 transfer    +0x2c index (53), +0x30 argument, +0x34 direction,
 *                 +0x36 block size, +0x38 block count, +0x3c length,
 *                 +0x44 segment count, +0x4c {address, length} segments
 */
#define SDIO_BUF_MAX    (64 * 1024)
#define SDIO_ERR_TIMEOUT 0x607
#define SDIO_MULTI_MAGIC 0x44555544     /* "DUUD": multi-frame write */

static void sdio_log_msg(S5L8930XIOPState *s, hwaddr m, const char *what)
{
    char line[32 * 9 + 1];
    int i;

    if (s->sdio_logged++ >= 400 && !iop_debug) {
        return;
    }
    for (i = 0; i < 32; i++) {
        snprintf(line + 9 * i, 10, "%08x ", rd32(m + 4 * i));
    }
    qemu_log("iop: sdio %s: %s\n", what, line);
}

#include "qemu/bswap.h"

static uint32_t sdio_message(S5L8930XIOPState *s, hwaddr m)
{
    uint32_t op = rd32(m), resp[4], status = 0;

    if (!s->sdio_card) {
        return op == 1 ? 0 : SDIO_ERR_TIMEOUT;
    }
    switch (op) {
    case 1:                                 /* ping */
    case 3:                                 /* stop slot */
    case 4:                                 /* reset */
    case 5:                                 /* bus parameters */
        break;
    case 2:                                 /* start slot */
        wr32(m + 0x10, 1);
        break;
    case 6: {                               /* command */
        uint16_t cmd = rd32(m + 0x14) & 0xffff;
        uint32_t arg = rd32(m + 0x18);
        if (bcm4329_command(s->sdio_card, cmd, arg, resp) < 0) {
            status = SDIO_ERR_TIMEOUT;
            break;
        }
        wr32(m + 0x1c, resp[0]);
        wr32(m + 0x20, resp[1]);
        wr32(m + 0x24, resp[2]);
        wr32(m + 0x28, resp[3]);
        break;
    }
    case 7: {                               /* data transfer (CMD53) */
        uint32_t arg = rd32(m + 0x30);
        bool write = arg >> 31;
        uint32_t blksz = rd32(m + 0x34) >> 16;
        uint32_t blocks = rd32(m + 0x38) & 0xffff;
        uint32_t len = (arg & (1 << 27)) ? blksz * blocks
                                         : ((arg & 0x1ff) ? (arg & 0x1ff) : 512);
        uint32_t nseg = rd32(m + 0x44);
        SegCursor c;

        if (s->sdio_logged < 60) {
            sdio_log_msg(s, m, "transfer");
        }
        if (len > SDIO_BUF_MAX || nseg > 0x36) {
            qemu_log("iop: sdio transfer too large: %u bytes, %u segments\n",
                     len, nseg);
            status = SDIO_ERR_TIMEOUT;
            break;
        }
        c.list = m + 0x4c;                  /* the list is inline */
        c.n = nseg;
        c.idx = c.used = 0;
        if (write) {
            seg_xfer(&c, s->sdiobuf, len, false);
        }
        if (write && (arg & (1 << 27)) && blksz &&
            ldl_le_p(s->sdiobuf) == SDIO_MULTI_MAGIC) {
            /*
             * Several frames in one request (iop_fw +0x211c): the first
             * block lists each frame's block count from +8, zero-terminated;
             * the frames follow, block-aligned, each its own CMD53.
             */
            uint32_t off = blksz, i, n;
            for (i = 0; 8 + 4 * i + 4 <= blksz; i++) {
                n = ldl_le_p(s->sdiobuf + 8 + 4 * i);
                if (!n || off + n * blksz > len) {
                    break;
                }
                bcm4329_extended(s->sdio_card, (arg & ~0x1ffu) | (n & 0x1ff),
                                 s->sdiobuf + off, n * blksz);
                off += n * blksz;
            }
        } else {
            bcm4329_extended(s->sdio_card, arg, s->sdiobuf, len);
        }
        if (!write) {
            seg_xfer(&c, s->sdiobuf, len, true);
        }
        wr32(m + 0x1c, 0x1000);
        break;
    }
    default:
        sdio_log_msg(s, m, "unknown op");
        status = 2;
        break;
    }
    if (op != 7 && s->sdio_logged < 60) {
        sdio_log_msg(s, m, "done");
    }
    return status;
}

/* Returns true if the message is complete and goes back to the host. */
static bool iop_handle(S5L8930XIOPState *s, int ep, uint32_t w0)
{
    hwaddr m = to_host(w0 & ~3u);

    if (ep == 0) {
        /* control channel: acknowledge everything for now */
        wr32(m + 4, 0);
        return true;
    }
    if (ep == 5) {
        wr32(m + 8, fmi_command(s, m));
        return true;
    }
    if (ep == 3) {
        wr32(m + 8, sdio_message(s, m));
        return true;
    }
    return false;
}

/* The VIC latches this line (edge-mask), so a pulse is never lost. */
static void iop_raise(S5L8930XIOPState *s)
{
    qemu_irq_pulse(s->irq);
}

static void iop_scan(S5L8930XIOPState *s)
{
    hwaddr cfg = iop_ncfg(s);
    bool returned = false;
    int ep, n;

    if (rd32(cfg) != 0x636e6667) {          /* "gfnc": not configured yet */
        return;
    }
    for (ep = 0; ep < IOP_ENDPOINTS; ep++) {
        uint32_t ring = rd32(cfg + 0x10 + 8 * ep);
        uint32_t count = rd32(cfg + 0x14 + 8 * ep);

        if (!ring || count > 16) {
            continue;
        }
        for (n = 0; n < count; n++) {
            hwaddr slot = to_host(ring) + 64 * n;
            uint32_t w0 = rd32(slot);

            if (w0 == s->slot_seen[ep][n]) {
                continue;
            }
            s->slot_seen[ep][n] = w0;
            if (w0 & ~3u) {
                iop_dump("post", ep, n, w0);
                if (iop_handle(s, ep, w0)) {
                    w0 ^= 1;
                    wr32(slot, w0);
                    s->slot_seen[ep][n] = w0;
                    returned = true;
                }
            } else {
                IOP_LOG("iop: ep%d slot%d -> %#x\n", ep, n, w0);
            }
        }
    }
    if (returned) {
        iop_raise(s);
    }
}

static uint64_t iop_ctrl_read(void *opaque, hwaddr off, unsigned size)
{
    S5L8930XIOPState *s = opaque;

    return s->ctrl[off / 4];
}

static void iop_ctrl_write(void *opaque, hwaddr off, uint64_t val,
                           unsigned size)
{
    S5L8930XIOPState *s = opaque;

    /*
     * +0x100 bit 0 runs the core; stopping it (bit 4 at boot, clearing bit 0
     * on the way into system sleep) is acknowledged by bit 1.
     */
    if (off == 0x100 && ((val & 0x10) || !(val & 1))) {
        val |= 0x2;                         /* stopped */
    }
    s->ctrl[off / 4] = val;
    qemu_log_mask(LOG_UNIMP, "iop: ctrl %#x <- %#x\n", (int)off, (unsigned)val);
}

static uint64_t iop_vic_read(void *opaque, hwaddr off, unsigned size)
{
    S5L8930XIOPState *s = opaque;

    return s->vic[off / 4];
}

static void iop_vic_write(void *opaque, hwaddr off, uint64_t val,
                          unsigned size)
{
    S5L8930XIOPState *s = opaque;

    if (off == 0x18) {                      /* SOFTINT: doorbell */
        IOP_LOG("iop: doorbell %#x\n", (unsigned)val);
        iop_scan(s);
        return;
    }
    s->vic[off / 4] = val;
}

static const MemoryRegionOps iop_ctrl_ops = {
    .read = iop_ctrl_read, .write = iop_ctrl_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4, .valid.max_access_size = 4,
};

static const MemoryRegionOps iop_vic_ops = {
    .read = iop_vic_read, .write = iop_vic_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4, .valid.max_access_size = 4,
};

static void iop_init(Object *obj)
{
    S5L8930XIOPState *s = S5L8930X_IOP(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->ctrl_mr, obj, &iop_ctrl_ops, s, "iop", 0x1000);
    memory_region_init_io(&s->vic_mr, obj, &iop_vic_ops, s, "iop-vic", 0x1000);
    sysbus_init_mmio(sbd, &s->ctrl_mr);
    sysbus_init_mmio(sbd, &s->vic_mr);
    sysbus_init_irq(sbd, &s->irq);
}

static void iop_realize(DeviceState *dev, Error **errp)
{
    S5L8930XIOPState *s = S5L8930X_IOP(dev);
    static const uint8_t toshiba[8] = { 0x98, 0xd7, 0x94, 0x32, 0x76, 0x56 };

    iop_debug = getenv("IOP_DEBUG") != NULL;
    s->raw_fd = -1;
    memcpy(s->nand_id, toshiba, sizeof(toshiba));
    s->meta_bytes = 12;
    s->pagebuf = g_malloc(s->nand_page_bytes + SLOT_EXTRA);
    s->xferbuf = g_malloc(s->nand_page_bytes);
    s->batchbuf = g_malloc((size_t)NAND_BATCH_MAX *
                           (s->nand_page_bytes + SLOT_EXTRA));
    s->sdiobuf = g_malloc0(SDIO_BUF_MAX);
    if (s->blk) {
        uint64_t perm = BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE;
        uint64_t need = (uint64_t)s->nand_ces * s->nand_blocks *
                        s->nand_block_pages * (s->nand_page_bytes + SLOT_EXTRA);

        if (blk_set_perm(s->blk, perm, BLK_PERM_ALL, errp) < 0) {
            return;
        }
        if (blk_getlength(s->blk) < need) {
            error_setg(errp, "NAND image must be at least %" PRIu64 " bytes "
                       "(truncate -s %" PRIu64 " FILE makes a sparse one)",
                       need, need);
            return;
        }
        BlockDriverState *bs = blk_bs(s->blk);
        BlockDriverState *fbs = bs ? bdrv_primary_bs(bs) : NULL;
        if (bs && fbs &&
            bdrv_get_format_name(bs) && !strcmp(bdrv_get_format_name(bs), "raw") &&
            bdrv_get_format_name(fbs) && !strcmp(bdrv_get_format_name(fbs), "file") &&
            !(fbs->open_flags & BDRV_O_NOCACHE) &&
            !bdrv_is_read_only(bs) && fbs->exact_filename[0]) {
            s->raw_fd = open(fbs->exact_filename, O_RDWR | O_CLOEXEC);
        }
    }
}

static const Property iop_props[] = {
    DEFINE_PROP_DRIVE("drive", S5L8930XIOPState, blk),
    DEFINE_PROP_LINK("sdio-card", S5L8930XIOPState, sdio_card, TYPE_DEVICE,
                     DeviceState *),
    DEFINE_PROP_UINT32("nand-ces", S5L8930XIOPState, nand_ces, 4),
    DEFINE_PROP_UINT32("nand-blocks", S5L8930XIOPState, nand_blocks, 4148),
    DEFINE_PROP_UINT32("nand-block-pages", S5L8930XIOPState, nand_block_pages, 128),
    DEFINE_PROP_UINT32("nand-page-bytes", S5L8930XIOPState, nand_page_bytes, 8192),
    DEFINE_PROP_UINT32("nand-spare-bytes", S5L8930XIOPState, spare_bytes, 376),
};

static void iop_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = iop_realize;
    device_class_set_props(dc, iop_props);
}

static const TypeInfo iop_info = {
    .name = TYPE_S5L8930X_IOP,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(S5L8930XIOPState),
    .instance_init = iop_init,
    .class_init = iop_class_init,
};

static void iop_register_types(void)
{
    type_register_static(&iop_info);
}

type_init(iop_register_types)
