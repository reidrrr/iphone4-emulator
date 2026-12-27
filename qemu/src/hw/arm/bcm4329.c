/*
 * Broadcom BCM4329 802.11n SDIO card (the iPhone 4's Wi-Fi), modelled at its
 * host interface: the SDIO command set, CCCR/FBR/CIS, the Broadcom function-1
 * registers, and a silicon backplane (chipcommon, SB config space, SOCRAM)
 * that the host downloads firmware into. The firmware itself is not run; once
 * the host releases the ARM core, this model answers as the firmware would.
 *
 * Register layouts follow the SDIO Simplified Specification and Broadcom's
 * dongle host driver interface (as documented by Linux brcmfmac).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/arm/s5l8930x.h"
#include "net/net.h"
#include "net/checksum.h"

OBJECT_DECLARE_SIMPLE_TYPE(BCM4329State, BCM4329)

#define BCM_LOG(...) \
    do { if (s->debug) { qemu_log("bcm4329: " __VA_ARGS__); } } while (0)

/* ---- identity ---- */
#define SDIO_VENDOR_BROADCOM    0x02d0
#define CHIP_ID                 0x4329
#define CHIP_REV                2           /* 4329b1 (wifiFirmwareLoader: 3 = c0) */

/* ---- CCCR (function 0) ---- */
#define CCCR_SDIO_REV           0x00
#define CCCR_SD_REV             0x01
#define CCCR_IO_ENABLE          0x02
#define CCCR_IO_READY           0x03
#define CCCR_INT_ENABLE         0x04
#define CCCR_INT_PENDING        0x05
#define CCCR_ABORT              0x06
#define CCCR_BUS_IF             0x07
#define CCCR_CAPS               0x08
#define CCCR_CIS_PTR            0x09
#define CCCR_FN0_BLKSZ          0x10
#define CCCR_POWER              0x12
#define CCCR_SPEED              0x13
#define FBR_CIS_PTR             0x09
#define FBR_BLKSZ               0x10

#define CIS0_BASE               0x1000
#define CIS1_BASE               0x2000
#define CIS2_BASE               0x3000

/* ---- function 1: Broadcom SDIO core registers ---- */
#define SB_ACCESS_2_4B          0x8000      /* 32-bit backplane access */
#define SB_OFT_ADDR_MASK        0x7fff
#define F1_GPIO_SELECT          0x10005
#define F1_FRAMECTRL            0x10009
#define F1_SBADDRLOW            0x1000a
#define F1_SBADDRMID            0x1000b
#define F1_SBADDRHIGH           0x1000c
#define F1_CHIPCLKCSR           0x1000e
#define F1_SDIOPULLUP           0x1000f
#define F1_WFRAMEBCLO           0x10019
#define F1_WFRAMEBCHI           0x1001a
#define F1_RFRAMEBCLO           0x1001b
#define F1_RFRAMEBCHI           0x1001c
#define F1_MESBUSYCTRL          0x1001d
#define F1_SLEEPCSR             0x1001f

#define CLK_FORCE_ALP           0x01
#define CLK_FORCE_HT            0x02
#define CLK_ALP_AVAIL_REQ       0x08
#define CLK_HT_AVAIL_REQ        0x10
#define CLK_ALP_AVAIL           0x40
#define CLK_HT_AVAIL            0x80

/* ---- backplane ---- */
#define SI_ENUM_BASE            0x18000000
#define SB_CORE_SIZE            0x1000
#define SBCONFIGOFF             0xf00
#define SBTMSTATELOW            0xf98
#define SBTMSTATEHIGH           0xf9c
#define SBIDLOW                 0xff8
#define SBIDHIGH                0xffc
#define SBTML_RESET             0x0001
#define SBTML_REJ               0x0002
#define SBTML_CLK               0x10000
#define SBTML_FGC               0x20000

#define RAM_BASE                0x0
#define RAM_SIZE                0x48000     /* 288 KB SOCRAM */

enum { CORE_CC, CORE_D11, CORE_ARM, CORE_RAM, CORE_SDIO, NCORES };
static const struct { uint16_t id; uint8_t rev; uint32_t base; } cores[NCORES] = {
    [CORE_CC]   = { 0x800, 0x11, 0x18000000 },  /* chipcommon */
    [CORE_D11]  = { 0x812, 0x10, 0x18001000 },  /* 802.11 MAC */
    [CORE_ARM]  = { 0x82a, 0x07, 0x18002000 },  /* ARM Cortex-M3 */
    [CORE_RAM]  = { 0x80e, 0x03, 0x18003000 },  /* internal memory */
    [CORE_SDIO] = { 0x829, 0x07, 0x18011000 },  /* SDIO device */
};

/* SDIO device core (sdpcmd) registers */
#define SD_INTSTATUS            0x20
#define SD_HOSTINTMASK          0x24
#define SD_TOSBMAILBOX          0x40
#define SD_TOHOSTMAILBOX        0x44
#define SD_TOSBMAILBOXDATA      0x48
#define SD_TOHOSTMAILBOXDATA    0x4c

#define I_HMB_FC_STATE          (1 << 4)
#define I_HMB_FC_CHANGE         (1 << 5)
#define I_HMB_FRAME_IND         (1 << 6)
#define I_HMB_HOST_INT          (1 << 7)
#define SMB_INT_ACK             (1 << 1)
#define HMB_DATA_FWREADY        0x08
#define SDPCM_PROT_VERSION      4

/* ---- SDPCM framing (function 2) ---- */
#define SDPCM_HDRLEN            12          /* frame tag 4 + software header 8 */
#define SDPCM_CONTROL_CHANNEL   0
#define SDPCM_EVENT_CHANNEL     1
#define SDPCM_DATA_CHANNEL      2
#define SDPCM_GLOM_CHANNEL      3
#define TX_WINDOW               8           /* frames the host may have in flight */

/* BCDC control header (control channel) */
#define CDC_HDRLEN              16
#define CDCF_IOC_ERROR          0x01
#define CDCF_IOC_SET            0x02

struct BCM4329State {
    DeviceState parent_obj;
    qemu_irq irq;                       /* card interrupt (DAT1), level */
    bool debug;

    /* SDIO */
    uint16_t rca;
    bool selected;
    uint8_t cccr[0x100];
    uint8_t fbr[3][0x100];
    uint8_t cis[0x3000];                /* CIS0_BASE .. CIS2_BASE + 0x1000 */

    /* function 1 */
    uint32_t sbwindow;
    uint8_t clkcsr;
    uint8_t f1regs[0x40];

    /* backplane */
    uint8_t *ram;
    uint32_t core_regs[NCORES][SB_CORE_SIZE / 4];
    bool arm_running;
    uint32_t sd_intstatus_before;

    /* the firmware, as seen by the host */
    QEMUTimer *fw_timer;
    GQueue rxq;                         /* GByteArray frames for the host */
    uint32_t rx_off;                    /* bytes of the head frame read */
    uint8_t rx_seq;                     /* next sequence number we send */
    uint8_t tx_seq;                     /* last sequence the host sent + 1 */
    uint8_t tx_max;                     /* credit last advertised */
    bool up;
    bool scan_done;
    QEMUTimer *scan_timer;
    bool associated;
    QEMUTimer *join_timer;

    /* the access point's side of the link: a QEMU network backend */
    NICState *nic;
    NICConf conf;
};

static void log_packet(BCM4329State *s, const char *dir, const uint8_t *e,
                       uint32_t len);

#define SDREG(s, r)     ((s)->core_regs[CORE_SDIO][(r) / 4])

/*
 * The card interrupt: pending while the SDIO core has an unmasked host
 * interrupt. It is signalled on function 1, as the host driver claims it.
 */
static void bcm_update_irq(BCM4329State *s)
{
    bool fire = SDREG(s, SD_INTSTATUS) & SDREG(s, SD_HOSTINTMASK);

    s->cccr[CCCR_INT_PENDING] = fire ? 0x02 : 0;
    qemu_set_irq(s->irq, fire && (s->cccr[CCCR_INT_ENABLE] & 0x3) == 0x3);
}

static void sd_raise(BCM4329State *s, uint32_t bits)
{
    SDREG(s, SD_INTSTATUS) |= bits;
    bcm_update_irq(s);
}

/* ---- frames to the host ---- */

static void queue_frame(BCM4329State *s, int chan, const void *data, size_t len)
{
    GByteArray *f = g_byte_array_sized_new(SDPCM_HDRLEN + len);
    uint8_t h[SDPCM_HDRLEN] = { 0 };
    uint16_t total = SDPCM_HDRLEN + len;

    stw_le_p(h, total);
    stw_le_p(h + 2, ~total);
    h[4] = s->rx_seq++;
    h[5] = chan;
    h[7] = SDPCM_HDRLEN;                            /* data offset */
    s->tx_max = s->tx_seq + TX_WINDOW;
    h[9] = s->tx_max;                               /* max sequence (credit) */
    g_byte_array_append(f, h, sizeof(h));
    g_byte_array_append(f, data, len);
    g_queue_push_tail(&s->rxq, f);
    sd_raise(s, I_HMB_FRAME_IND);
}

/* The host reads the next frame from function 2, possibly in pieces. */
static void read_frames(BCM4329State *s, uint8_t *buf, uint32_t len)
{
    GByteArray *f = g_queue_peek_head(&s->rxq);
    uint32_t n;

    memset(buf, 0, len);
    if (!f) {
        BCM_LOG("fn2 read of %u bytes with nothing queued\n", len);
        return;
    }
    n = MIN(len, f->len - s->rx_off);
    memcpy(buf, f->data + s->rx_off, n);
    s->rx_off += len;
    if (s->rx_off >= f->len) {
        g_byte_array_unref(g_queue_pop_head(&s->rxq));
        s->rx_off = 0;
        if (!g_queue_is_empty(&s->rxq)) {
            sd_raise(s, I_HMB_FRAME_IND);
        }
        if (s->nic) {
            qemu_flush_queued_packets(qemu_get_queue(s->nic));
        }
    }
}

uint32_t bcm4329_next_frame_len(DeviceState *dev)
{
    BCM4329State *s = BCM4329(dev);
    GByteArray *f = g_queue_peek_head(&s->rxq);

    return f ? f->len - s->rx_off : 0;
}

/* ---- the simulated radio environment: one open access point ---- */

#define AP_SSID         "QEMU"
#define AP_CHANNEL      6
static const uint8_t ap_bssid[6] = { 0x52, 0x54, 0x00, 0x12, 0x69, 0xff };
static const uint8_t sta_mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x69, 0x01 };

/* 2.4 GHz, 20 MHz, no sideband (the chanspec format of this firmware) */
#define CHANSPEC(ch)    (0x2000 | 0x1000 | 0x0300 | (ch))

/* ---- events (event channel: BDC + Ethernet + bcmeth + wl_event_msg) ---- */

enum {
    WLC_E_SET_SSID = 0, WLC_E_JOIN = 1, WLC_E_AUTH = 3, WLC_E_DEAUTH = 5,
    WLC_E_ASSOC = 7, WLC_E_DISASSOC = 11, WLC_E_LINK = 16,
    WLC_E_SCAN_COMPLETE = 26,
};

#define EVENT_MSG_LEN   48

static void send_event(BCM4329State *s, uint32_t type, uint32_t status,
                       uint32_t reason, uint16_t flags, const uint8_t *addr,
                       const void *data, uint32_t datalen)
{
    uint32_t len = 4 + 14 + 10 + EVENT_MSG_LEN + datalen;
    g_autofree uint8_t *f = g_malloc0(len);
    uint8_t *e = f + 4, *b = e + 14, *m = b + 10;

    f[0] = 2 << 4;                              /* BDC version 2 */
    memcpy(e, sta_mac, 6);
    memcpy(e + 6, sta_mac, 6);
    stw_be_p(e + 12, 0x886c);                   /* ETHER_TYPE_BRCM */
    stw_be_p(b, 0x8001);                        /* BCMILCP_SUBTYPE_VENDOR_LONG */
    stw_be_p(b + 2, 10 + EVENT_MSG_LEN + datalen - 4);
    b[4] = 0;
    b[5] = 0x00; b[6] = 0x10; b[7] = 0x18;      /* Broadcom OUI */
    stw_be_p(b + 8, 1);                         /* BCMILCP_BCM_SUBTYPE_EVENT */
    stw_be_p(m, 2);                             /* version */
    stw_be_p(m + 2, flags);
    stl_be_p(m + 4, type);
    stl_be_p(m + 8, status);
    stl_be_p(m + 12, reason);
    stl_be_p(m + 16, 0);                        /* auth type */
    stl_be_p(m + 20, datalen);
    if (addr) {
        memcpy(m + 24, addr, 6);
    }
    pstrcpy((char *)m + 30, 16, "eth0");
    if (datalen) {
        memcpy(m + EVENT_MSG_LEN, data, datalen);
    }
    BCM_LOG("event %u status %u reason %u flags %#x\n", type, status, reason,
            flags);
    queue_frame(s, SDPCM_EVENT_CHANNEL, f, len);
}

/* One wl_bss_info (version 108) describing the access point, IEs included. */
static uint32_t put_bss_info(uint8_t *p)
{
    static const uint8_t rates[] = { 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12,
                                     0x18, 0x24 };
    uint8_t *ie = p + 128;
    uint32_t ielen = 0, len;

    memset(p, 0, 128);
    stl_le_p(p + 0, 108);                       /* version */
    memcpy(p + 8, ap_bssid, 6);
    stw_le_p(p + 14, 100);                      /* beacon period */
    stw_le_p(p + 16, 0x0401);                   /* ESS, short slot */
    p[18] = strlen(AP_SSID);
    memcpy(p + 19, AP_SSID, strlen(AP_SSID));
    stl_le_p(p + 52, sizeof(rates));
    memcpy(p + 56, rates, sizeof(rates));
    stw_le_p(p + 72, CHANSPEC(AP_CHANNEL));
    p[76] = 1;                                  /* DTIM period */
    stw_le_p(p + 78, (uint16_t)-45);            /* RSSI, dBm */
    p[80] = (uint8_t)-92;                       /* noise */
    p[88] = AP_CHANNEL;                         /* control channel */

    ie[ielen++] = 0;                            /* SSID */
    ie[ielen++] = strlen(AP_SSID);
    memcpy(ie + ielen, AP_SSID, strlen(AP_SSID));
    ielen += strlen(AP_SSID);
    ie[ielen++] = 1;                            /* supported rates */
    ie[ielen++] = sizeof(rates);
    memcpy(ie + ielen, rates, sizeof(rates));
    ielen += sizeof(rates);
    ie[ielen++] = 3;                            /* DS parameter set */
    ie[ielen++] = 1;
    ie[ielen++] = AP_CHANNEL;

    stw_le_p(p + 116, 128);                     /* ie_offset */
    stl_le_p(p + 120, ielen);                   /* ie_length */
    stw_le_p(p + 124, 45);                      /* SNR */
    len = ROUND_UP(128 + ielen, 4);
    stl_le_p(p + 4, len);
    return len;
}

/* Association with the access point completes a moment after SET_SSID. */
static void join_complete(void *opaque)
{
    BCM4329State *s = opaque;

    s->associated = true;
    send_event(s, WLC_E_AUTH, 0, 0, 0, ap_bssid, NULL, 0);
    send_event(s, WLC_E_ASSOC, 0, 0, 0, ap_bssid, NULL, 0);
    send_event(s, WLC_E_LINK, 0, 0, 1, ap_bssid, NULL, 0);    /* link up */
    send_event(s, WLC_E_SET_SSID, 0, 0, 0, ap_bssid, NULL, 0);
}

static void scan_complete(void *opaque)
{
    BCM4329State *s = opaque;

    s->scan_done = true;
    send_event(s, WLC_E_SCAN_COMPLETE, 0, 0, 0, NULL, NULL, 0);
}

/* ---- the network backend ---- */

static bool bcm_can_receive(NetClientState *nc)
{
    BCM4329State *s = qemu_get_nic_opaque(nc);

    /* hold packets back while the host has plenty queued */
    return g_queue_get_length(&s->rxq) < 64;
}

static ssize_t bcm_receive(NetClientState *nc, const uint8_t *buf, size_t size)
{
    BCM4329State *s = qemu_get_nic_opaque(nc);
    g_autofree uint8_t *f = NULL;

    if (!s->associated || !s->up || size > 2048) {
        return size;                            /* dropped over the air */
    }
    log_packet(s, "rx", buf, size);
    f = g_malloc0(4 + size);
    f[0] = 2 << 4;                              /* BDC version 2 */
    memcpy(f + 4, buf, size);
    queue_frame(s, SDPCM_DATA_CHANNEL, f, 4 + size);
    return size;
}

static NetClientInfo bcm_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .can_receive = bcm_can_receive,
    .receive = bcm_receive,
};

/* ---- the firmware's ioctl interface ---- */

enum {
    WLC_GET_VERSION = 1, WLC_UP = 2, WLC_DOWN = 3, WLC_GET_RATE = 12,
    WLC_GET_BSSID = 23, WLC_GET_SSID = 25, WLC_SET_SSID = 26,
    WLC_GET_CHANNEL = 29, WLC_DISASSOC = 52, WLC_GET_REVINFO = 98,
    WLC_GET_RSSI = 127, WLC_GET_BSS_INFO = 136, WLC_GET_VAR = 262,
    WLC_SET_VAR = 263,
};

static const char fw_version[] =
    "wl0: Nov  9 2012 11:08:16 version 4.221.54.26 FWID 01-700c2783";

/*
 * Handle one ioctl. buf holds the request data and receives the response
 * (outlen bytes available). Returns the firmware's status (0 = ok, negative
 * BCME_* codes otherwise).
 */
static int fw_ioctl(BCM4329State *s, uint32_t cmd, bool set, uint8_t *buf,
                    uint32_t inlen, uint32_t outlen)
{
    const char *var = (const char *)buf;

    switch (cmd) {
    case WLC_GET_VERSION:
        stl_le_p(buf, 1);
        return 0;
    case WLC_UP:
        s->up = true;
        return 0;
    case WLC_DOWN:
        s->up = false;
    s->associated = false;
        return 0;
    case WLC_SET_SSID:
        if (inlen >= 4 && ldl_le_p(buf) == strlen(AP_SSID) &&
            !memcmp(buf + 4, AP_SSID, strlen(AP_SSID))) {
            timer_mod(s->join_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 100);
        } else {
            BCM_LOG("  join of an unknown network\n");
            send_event(s, WLC_E_SET_SSID, 1, 0, 0, NULL, NULL, 0); /* failed */
        }
        return 0;
    case WLC_DISASSOC:
        if (s->associated) {
            s->associated = false;
            send_event(s, WLC_E_DISASSOC, 0, 0, 0, ap_bssid, NULL, 0);
            send_event(s, WLC_E_LINK, 0, 0, 0, ap_bssid, NULL, 0);
        }
        return 0;
    case WLC_GET_BSSID:
        if (!s->associated) {
            return -17;                         /* BCME_NOTASSOCIATED */
        }
        memcpy(buf, ap_bssid, 6);
        return 0;
    case WLC_GET_SSID:                          /* wlc_ssid */
        memset(buf, 0, outlen);
        if (s->associated && outlen >= 36) {
            stl_le_p(buf, strlen(AP_SSID));
            memcpy(buf + 4, AP_SSID, strlen(AP_SSID));
        }
        return 0;
    case WLC_GET_CHANNEL:                       /* channel_info */
        memset(buf, 0, outlen);
        stl_le_p(buf, AP_CHANNEL);
        stl_le_p(buf + 4, AP_CHANNEL);
        return 0;
    case WLC_GET_RSSI:
        memset(buf, 0, outlen);
        stl_le_p(buf, s->associated ? (uint32_t)-45 : 0);
        return 0;
    case WLC_GET_RATE:
        stl_le_p(buf, 108);                     /* 54 Mb/s, in 500 kb/s */
        return 0;
    case WLC_GET_BSS_INFO:                      /* { buflen, wl_bss_info } */
        memset(buf, 0, outlen);
        if (!s->associated) {
            return -17;
        }
        if (outlen < 4 + 256) {
            return -14;
        }
        stl_le_p(buf, outlen);
        put_bss_info(buf + 4);
        return 0;
    case WLC_GET_REVINFO:
        memset(buf, 0, outlen);
        stl_le_p(buf + 0x00, 0x14e4);           /* vendorid */
        stl_le_p(buf + 0x04, 0x432f);           /* deviceid */
        stl_le_p(buf + 0x08, 0x2d0);            /* radiorev */
        stl_le_p(buf + 0x0c, CHIP_REV);         /* chiprev */
        stl_le_p(buf + 0x10, cores[CORE_D11].rev); /* corerev */
        stl_le_p(buf + 0x14, 0x50b);            /* boardid */
        stl_le_p(buf + 0x18, 0x14e4);           /* boardvendor */
        stl_le_p(buf + 0x1c, 0x15);             /* boardrev */
        stl_le_p(buf + 0x20, 0x04dc0000);       /* driverrev */
        stl_le_p(buf + 0x24, 0x04dc0000);       /* ucoderev */
        stl_le_p(buf + 0x28, 0);                /* bus */
        stl_le_p(buf + 0x2c, CHIP_ID);          /* chipnum */
        return 0;
    case WLC_GET_VAR:
        BCM_LOG("  get \"%.32s\"\n", var);
        if (!strcmp(var, "ver")) {
            memset(buf, 0, outlen);
            pstrcpy((char *)buf, outlen, fw_version);
            return 0;
        }
        if (!strcmp(var, "cap")) {
            /* the build: sdio-g-cdc-full11n-...-wme-apsta-...-pno-aoe-
             * pktfilter-minioctl-proptxstatus-n90-keepalive */
            memset(buf, 0, outlen);
            pstrcpy((char *)buf, outlen, "ap sta wme 802.11d 802.11h rm cqa "
                    "cac pno aoe pktfilter keepalive");
            return 0;
        }
        if (!strcmp(var, "cur_etheraddr")) {
            memset(buf, 0, outlen);
            memcpy(buf, sta_mac, 6);
            return 0;
        }
        if (!strcmp(var, "chanspec")) {
            memset(buf, 0, outlen);
            stl_le_p(buf, CHANSPEC(AP_CHANNEL));
            return 0;
        }
        if (!strcmp(var, "chanspecs")) {            /* wl_uint32_list */
            uint32_t ch, n = 0;
            memset(buf, 0, outlen);
            for (ch = 1; ch <= 11 && 8 + 4 * n < outlen; ch++, n++) {
                stl_le_p(buf + 4 + 4 * n, CHANSPEC(ch));
            }
            stl_le_p(buf, n);
            return 0;
        }
        if (!strcmp(var, "iscanresults")) {         /* wl_iscan_results */
            memset(buf, 0, outlen);
            if (outlen < 12 + 256) {
                return -14;                         /* BCME_BUFTOOSHORT */
            }
            stl_le_p(buf + 0, 0);                   /* WL_SCAN_RESULTS_SUCCESS */
            stl_le_p(buf + 8, 108);                 /* version */
            stl_le_p(buf + 12, s->scan_done ? 1 : 0);
            stl_le_p(buf + 4, 12 + (s->scan_done ? put_bss_info(buf + 16) : 0));
            return 0;
        }
        memset(buf, 0, outlen);
        return 0;
    case WLC_SET_VAR:
        BCM_LOG("  set \"%.32s\"\n", var);
        if (!strcmp(var, "iscan") || !strcmp(var, "escan")) {
            /* the scan completes shortly after the request is answered */
            s->scan_done = false;
            timer_mod(s->scan_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 100);
        }
        return 0;
    default:
        if (!set) {
            memset(buf, 0, outlen);
        }
        return 0;
    }
}

static void control_frame(BCM4329State *s, const uint8_t *p, uint32_t len)
{
    uint32_t cmd, clen, flags, outlen;
    g_autofree uint8_t *rsp = NULL;
    int status;

    if (len < CDC_HDRLEN) {
        return;
    }
    cmd = ldl_le_p(p);
    clen = ldl_le_p(p + 4);
    flags = ldl_le_p(p + 8);
    outlen = MIN(clen & 0xffff, 8192);
    rsp = g_malloc0(CDC_HDRLEN + MAX(outlen, len - CDC_HDRLEN));
    memcpy(rsp + CDC_HDRLEN, p + CDC_HDRLEN, len - CDC_HDRLEN);
    BCM_LOG("ioctl %u %s len %u id %u\n", cmd,
            (flags & CDCF_IOC_SET) ? "set" : "get", outlen, flags >> 16);
    status = fw_ioctl(s, cmd, flags & CDCF_IOC_SET, rsp + CDC_HDRLEN,
                      len - CDC_HDRLEN, outlen);
    stl_le_p(rsp, cmd);
    stl_le_p(rsp + 4, outlen);
    stl_le_p(rsp + 8, (flags & ~CDCF_IOC_ERROR) | (status ? CDCF_IOC_ERROR : 0));
    stl_le_p(rsp + 12, status);
    queue_frame(s, SDPCM_CONTROL_CHANNEL, rsp, CDC_HDRLEN + outlen);
}

/* One-line summary of an Ethernet frame, for BCM_DEBUG. */
static void log_packet(BCM4329State *s, const char *dir, const uint8_t *e,
                       uint32_t len)
{
    uint16_t type = len >= 14 ? lduw_be_p(e + 12) : 0;

    if (!s->debug) {
        return;
    }
    if (type == 0x0800 && len >= 34) {
        const uint8_t *ip = e + 14;
        uint32_t ihl = (ip[0] & 0xf) * 4;
        uint16_t sp = 0, dp = 0;
        if ((ip[9] == 6 || ip[9] == 17) && len >= 14 + ihl + 4) {
            sp = lduw_be_p(ip + ihl);
            dp = lduw_be_p(ip + ihl + 2);
        }
        qemu_log("bcm4329: %s ip proto %u %d.%d.%d.%d:%u -> %d.%d.%d.%d:%u len %u"
                 "%s\n", dir, ip[9], ip[12], ip[13], ip[14], ip[15], sp,
                 ip[16], ip[17], ip[18], ip[19], dp, len,
                 ip[9] == 6 ? (ip[ihl + 13] & 2 ? " SYN" : "") : "");
    } else {
        qemu_log("bcm4329: %s ethertype %#06x len %u\n", dir, type, len);
    }
}

/*
 * QEMU's user network forwards 10.0.2.2 to the host machine's own localhost.
 * iOS 6 is long unpatched; don't let the guest reach services listening on
 * the host. Internet traffic is addressed elsewhere and is unaffected.
 */
static bool to_host_loopback(const uint8_t *eth, uint32_t len)
{
    return len >= 34 && lduw_be_p(eth + 12) == 0x0800 &&
           ldl_be_p(eth + 30) == 0x0a000202;
}

/* A frame from the host on function 2. */
static void host_frame(BCM4329State *s, const uint8_t *f, uint32_t len)
{
    uint16_t flen = lduw_le_p(f), chk = lduw_le_p(f + 2);
    uint8_t chan, doff;

    if (len < SDPCM_HDRLEN || !flen || (uint16_t)(flen ^ chk) != 0xffff ||
        flen > len) {
        BCM_LOG("fn2: bad frame tag %04x/%04x (%u bytes)\n", flen, chk, len);
        return;
    }
    s->tx_seq = f[4] + 1;
    chan = f[5] & 0xf;
    doff = f[7];
    if (doff < SDPCM_HDRLEN || doff > flen) {
        return;
    }
    switch (chan) {
    case SDPCM_CONTROL_CHANNEL:
        control_frame(s, f + doff, flen - doff);
        break;
    case SDPCM_DATA_CHANNEL: {
        /* BDC header (4 bytes, then data offset * 4 bytes of signalling) */
        const uint8_t *p = f + doff;
        uint32_t plen = flen - doff, hdr;

        if (plen < 4) {
            break;
        }
        hdr = 4 + p[3] * 4;
        if (hdr >= plen) {
            break;
        }
        log_packet(s, "tx", p + hdr, plen - hdr);
        if (s->associated && s->nic && !to_host_loopback(p + hdr, plen - hdr)) {
            /*
             * The driver turns on the firmware's checksum offload ("toe",
             * "toe_ol"), so outgoing TCP/UDP checksums are ours to fill in.
             */
            g_autofree uint8_t *pkt = g_memdup2(p + hdr, plen - hdr);
            net_checksum_calculate(pkt, plen - hdr, CSUM_ALL);
            qemu_send_packet(qemu_get_queue(s->nic), pkt, plen - hdr);
        }
        break;
    }
    default:
        BCM_LOG("fn2: frame on channel %d, %u bytes\n", chan, flen - doff);
        break;
    }
    /*
     * The host may only send while its sequence number is below the credit
     * we advertise, and credit rides on frames we send. When it has used
     * half of it with nothing coming back, send an empty frame (header only)
     * that just carries new credit, as the firmware does when buffers free.
     */
    if ((uint8_t)(s->tx_max - s->tx_seq) < TX_WINDOW / 2) {
        queue_frame(s, SDPCM_DATA_CHANNEL, NULL, 0);
    }
}

/* ---- CIS ---- */

static uint32_t cis_put(uint8_t *p, uint8_t code, const uint8_t *body, uint8_t n)
{
    p[0] = code;
    p[1] = n;
    memcpy(p + 2, body, n);
    return n + 2;
}

static void bcm_build_cis(BCM4329State *s)
{
    static const uint8_t manfid[] = {
        SDIO_VENDOR_BROADCOM & 0xff, SDIO_VENDOR_BROADCOM >> 8,
        CHIP_ID & 0xff, CHIP_ID >> 8,
    };
    static const uint8_t funcid[] = { 0x0c, 0x00 };             /* SDIO */
    static const uint8_t funce0[] = { 0x00, 0x00, 0x02, 0x32 }; /* blk 512, 25 MHz */
    uint8_t funce[0x2a];
    uint8_t *p;
    int fn;

    /*
     * CISTPL_VERS_1 strings, which IOSDIOFamily publishes as
     * IOSDIOManufacturer, IOSDIOProduct, IOSDIOProductInfo0 and ...Info1.
     * AppleBCMWLANBusInterfaceSDIO picks its personality (and so the firmware
     * and NVRAM files) with IOSDIOStringContains: Info0 "s=B1", Info1 "P=N90"
     * and "V=m" selects "N90 Bachelor - 4329b1 - Murata". Real modules carry
     * these in OTP.
     */
    static const char vers1[] = "\x01\x00" "Broadcom\0" "BCM4329\0"
                                "s=B1\0" "P=N90 V=m\0" "\xff";

    memset(s->cis, 0xff, sizeof(s->cis));
    p = s->cis;
    p += cis_put(p, 0x15, (const uint8_t *)vers1, sizeof(vers1) - 1);
    p += cis_put(p, 0x21, funcid, sizeof(funcid));
    p += cis_put(p, 0x22, funce0, sizeof(funce0));
    p += cis_put(p, 0x20, manfid, sizeof(manfid));
    *p = 0xff;

    for (fn = 1; fn <= 2; fn++) {
        memset(funce, 0, sizeof(funce));
        funce[0] = 0x01;                            /* TPLFE_TYPE: function */
        funce[1] = 0x01;                            /* FUNCTION_INFO */
        funce[0x0c] = 0x00;                         /* max block size */
        funce[0x0d] = fn == 1 ? 0x02 : 0x02;        /* 512 */
        p = s->cis + (fn == 1 ? CIS1_BASE : CIS2_BASE) - CIS0_BASE;
        p += cis_put(p, 0x21, funcid, sizeof(funcid));
        p += cis_put(p, 0x22, funce, sizeof(funce));
        p += cis_put(p, 0x20, manfid, sizeof(manfid));
        *p = 0xff;
    }
}

/* ---- backplane ---- */

static int core_at(uint32_t addr)
{
    int i;

    for (i = 0; i < NCORES; i++) {
        if (addr >= cores[i].base && addr < cores[i].base + SB_CORE_SIZE) {
            return i;
        }
    }
    return -1;
}

static void arm_release(BCM4329State *s)
{
    uint32_t nvlen = ldl_le_p(s->ram + RAM_SIZE - 4);

    s->arm_running = true;
    BCM_LOG("ARM released; firmware %s, nvram token %#x\n",
            memmem(s->ram, RAM_SIZE, "Version:", 8) ? "present" : "missing",
            nvlen);
    /* the firmware comes up and says so through the host mailbox */
    timer_mod(s->fw_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 20);
}

static void fw_ready(void *opaque)
{
    BCM4329State *s = opaque;

    SDREG(s, SD_TOHOSTMAILBOXDATA) = HMB_DATA_FWREADY | (SDPCM_PROT_VERSION << 16);
    sd_raise(s, I_HMB_HOST_INT);
}

static uint32_t bp_read(BCM4329State *s, uint32_t addr, int size)
{
    int c = core_at(addr);
    uint32_t off, v;

    if (addr < RAM_BASE + RAM_SIZE) {
        v = size == 4 ? ldl_le_p(s->ram + addr) :
            size == 2 ? lduw_le_p(s->ram + addr) : s->ram[addr];
        return v;
    }
    if (c < 0) {
        BCM_LOG("bp read %#x (no core)\n", addr);
        return 0xffffffff;
    }
    off = addr - cores[c].base;
    switch (off & ~3) {
    case SBIDHIGH:
        v = (0x4243 << 16) | (cores[c].id << 4) | (cores[c].rev & 0xf) |
            ((cores[c].rev & 0x30) << 8);
        break;
    case SBIDLOW:
        v = 0;
        break;
    default:
        v = s->core_regs[c][off / 4];
        if (c == CORE_CC && off == 0) {
            v = CHIP_ID | (CHIP_REV << 16) | (NCORES << 24);    /* SB chip */
        } else if (c == CORE_CC && off == 0x04) {
            v = 0x10000000 | 0x00400000;    /* capabilities: PMU present */
        } else if (c == CORE_CC && off == 0x61c) {
            v = 0x0000000f;                 /* pmustatus: clocks up */
        } else if (c == CORE_CC && off == 0x604) {
            v = 0x00000000;                 /* pmucapabilities */
        }
        break;
    }
    v >>= (addr & 3) * 8;
    if (size < 4) {
        v &= (1u << (size * 8)) - 1;
    }
    BCM_LOG("bp read  %#010x/%d -> %#x\n", addr, size, v);
    return v;
}

static void bp_write(BCM4329State *s, uint32_t addr, uint32_t val, int size)
{
    int c = core_at(addr);
    uint32_t off, *r, shift, mask;

    if (addr < RAM_BASE + RAM_SIZE) {
        if (size == 4) {
            stl_le_p(s->ram + addr, val);
        } else if (size == 2) {
            stw_le_p(s->ram + addr, val);
        } else {
            s->ram[addr] = val;
        }
        return;
    }
    BCM_LOG("bp write %#010x/%d <- %#x\n", addr, size, val);
    if (c < 0) {
        return;
    }
    off = addr - cores[c].base;
    r = &s->core_regs[c][off / 4];
    s->sd_intstatus_before = SDREG(s, SD_INTSTATUS);
    shift = (addr & 3) * 8;
    mask = size == 4 ? 0xffffffff : ((1u << (size * 8)) - 1) << shift;
    *r = (*r & ~mask) | ((val << shift) & mask);

    if (c == CORE_SDIO) {
        switch (off & ~3) {
        case SD_INTSTATUS:                  /* write 1 to clear */
            *r = s->sd_intstatus_before & ~val;
            break;
        case SD_TOSBMAILBOX:
            *r = 0;
            break;
        }
        bcm_update_irq(s);
    }
    if (c == CORE_ARM && (off & ~3) == SBTMSTATELOW) {
        /* core out of reset with its clock on: the firmware starts */
        if (!(*r & (SBTML_RESET | SBTML_REJ)) && (*r & SBTML_CLK) &&
            !s->arm_running) {
            arm_release(s);
        } else if (*r & SBTML_RESET) {
            s->arm_running = false;
        }
    }
}

/* ---- function 1 ---- */

static uint8_t f1_read_byte(BCM4329State *s, uint32_t addr)
{
    if (addr < 0x10000) {
        return bp_read(s, s->sbwindow | (addr & SB_OFT_ADDR_MASK), 1);
    }
    switch (addr) {
    case F1_SBADDRLOW:
        return (s->sbwindow >> 8) & 0x80;
    case F1_SBADDRMID:
        return s->sbwindow >> 16;
    case F1_SBADDRHIGH:
        return s->sbwindow >> 24;
    case F1_CHIPCLKCSR: {
        uint8_t v = s->clkcsr;
        if (v & (CLK_ALP_AVAIL_REQ | CLK_FORCE_ALP | CLK_HT_AVAIL_REQ |
                 CLK_FORCE_HT)) {
            v |= CLK_ALP_AVAIL;
        }
        if (v & (CLK_HT_AVAIL_REQ | CLK_FORCE_HT)) {
            v |= CLK_HT_AVAIL;
        }
        return v;
    }
    default:
        return addr - 0x10000 < sizeof(s->f1regs) ? s->f1regs[addr - 0x10000] : 0;
    }
}

static void f1_write_byte(BCM4329State *s, uint32_t addr, uint8_t v)
{
    if (addr < 0x10000) {
        bp_write(s, s->sbwindow | (addr & SB_OFT_ADDR_MASK), v, 1);
        return;
    }
    switch (addr) {
    case F1_SBADDRLOW:
        s->sbwindow = (s->sbwindow & ~0xff00) | ((v & 0x80) << 8);
        break;
    case F1_SBADDRMID:
        s->sbwindow = (s->sbwindow & ~0xff0000) | (v << 16);
        break;
    case F1_SBADDRHIGH:
        s->sbwindow = (s->sbwindow & ~0xff000000) | (v << 24);
        break;
    case F1_CHIPCLKCSR:
        s->clkcsr = v & 0x3f;
        break;
    default:
        if (addr - 0x10000 < sizeof(s->f1regs)) {
            s->f1regs[addr - 0x10000] = v;
        }
        break;
    }
    BCM_LOG("f1 write %#x <- %#x\n", addr, v);
}

/* ---- function 0 ---- */

static uint8_t f0_read(BCM4329State *s, uint32_t addr)
{
    if (addr < 0x100) {
        return s->cccr[addr];
    }
    if (addr < 0x300) {
        return s->fbr[addr >> 8][addr & 0xff];
    }
    if (addr >= CIS0_BASE && addr < CIS0_BASE + sizeof(s->cis)) {
        return s->cis[addr - CIS0_BASE];
    }
    return 0;
}

static void f0_write(BCM4329State *s, uint32_t addr, uint8_t v)
{
    BCM_LOG("f0 write %#x <- %#x\n", addr, v);
    if (addr < 0x100) {
        switch (addr) {
        case CCCR_IO_ENABLE:
            s->cccr[CCCR_IO_ENABLE] = v & 0x6;
            s->cccr[CCCR_IO_READY] = v & 0x6;   /* functions ready at once */
            break;
        case CCCR_INT_ENABLE:
            s->cccr[CCCR_INT_ENABLE] = v & 0x7;
            bcm_update_irq(s);
            break;
        case CCCR_ABORT:
            break;
        case CCCR_BUS_IF:
        case CCCR_FN0_BLKSZ:
        case CCCR_FN0_BLKSZ + 1:
        case CCCR_POWER:
        case CCCR_SPEED:
            s->cccr[addr] = v;
            break;
        default:
            break;
        }
    } else if (addr < 0x300) {
        uint8_t *f = s->fbr[addr >> 8];
        if ((addr & 0xff) == FBR_BLKSZ || (addr & 0xff) == FBR_BLKSZ + 1) {
            f[addr & 0xff] = v;
        }
    }
}

/* ---- SDIO commands ---- */

static uint8_t io_rw(BCM4329State *s, int fn, uint32_t addr, bool write,
                     uint8_t v)
{
    switch (fn) {
    case 0:
        if (write) {
            f0_write(s, addr, v);
        }
        return f0_read(s, addr);
    case 1:
        if (write) {
            f1_write_byte(s, addr, v);
            return v;
        }
        return f1_read_byte(s, addr);
    default:
        BCM_LOG("fn%d byte %s %#x\n", fn, write ? "write" : "read", addr);
        return 0;
    }
}

/*
 * Run one SD command. Returns 0 with the response in resp[0] (R4/R5/R6/R1),
 * or -1 if the card doesn't answer (the host sees a command timeout).
 */
int bcm4329_command(DeviceState *dev, uint8_t cmd, uint32_t arg, uint32_t *resp)
{
    BCM4329State *s = BCM4329(dev);

    resp[0] = resp[1] = resp[2] = resp[3] = 0;
    switch (cmd) {
    case 0:                                 /* GO_IDLE_STATE */
        s->selected = false;
        return 0;
    case 5:                                 /* IO_SEND_OP_COND: R4 */
        resp[0] = (1u << 31) | (2 << 28) | 0x00ff8000;
        return 0;
    case 3:                                 /* SEND_RELATIVE_ADDR: R6 */
        s->rca = 0x0001;
        resp[0] = (s->rca << 16);
        return 0;
    case 7:                                 /* SELECT_CARD: R1b */
        s->selected = (arg >> 16) == s->rca;
        resp[0] = 0x00000700;
        return 0;
    case 52: {                              /* IO_RW_DIRECT: R5 */
        bool write = arg >> 31;
        int fn = (arg >> 28) & 7;
        uint32_t addr = (arg >> 9) & 0x1ffff;
        uint8_t v = io_rw(s, fn, addr, write, arg & 0xff);

        if (write && (arg & (1 << 27))) {   /* read after write */
            v = io_rw(s, fn, addr, false, 0);
        }
        resp[0] = 0x1000 | v;               /* state: CMD */
        return 0;
    }
    default:
        BCM_LOG("unhandled CMD%d arg %#x\n", cmd, arg);
        return -1;
    }
}

/*
 * CMD53 data phase. buf holds len bytes (written by the host, or to be filled
 * for it). Function 1 addresses the registers/backplane; function 2 carries
 * frames (added with the firmware protocol).
 */
int bcm4329_extended(DeviceState *dev, uint32_t arg, uint8_t *buf, uint32_t len)
{
    BCM4329State *s = BCM4329(dev);
    bool write = arg >> 31;
    int fn = (arg >> 28) & 7;
    bool incr = arg & (1 << 26);
    uint32_t addr = (arg >> 9) & 0x1ffff, i;

    if (fn == 1 && addr < 0x10000) {
        /* backplane: 32-bit accesses where the host asked for them */
        uint32_t base = s->sbwindow | (addr & SB_OFT_ADDR_MASK);
        for (i = 0; i < len; ) {
            uint32_t a = base + (incr ? i : 0);
            int n = (len - i >= 4 && !(a & 3)) ? 4 : 1;
            if (write) {
                bp_write(s, a, n == 4 ? ldl_le_p(buf + i) : buf[i], n);
            } else if (n == 4) {
                stl_le_p(buf + i, bp_read(s, a, 4));
            } else {
                buf[i] = bp_read(s, a, 1);
            }
            i += n;
        }
        return 0;
    }
    if (fn <= 1) {
        for (i = 0; i < len; i++) {
            uint32_t a = addr + (incr ? i : 0);
            if (write) {
                io_rw(s, fn, a, true, buf[i]);
            } else {
                buf[i] = io_rw(s, fn, a, false, 0);
            }
        }
        return 0;
    }
    if (fn == 2) {
        if (write) {
            host_frame(s, buf, len);
        } else {
            read_frames(s, buf, len);
        }
        return 0;
    }
    BCM_LOG("fn%d CMD53 %s %u bytes at %#x\n", fn, write ? "write" : "read",
            len, addr);
    if (!write) {
        memset(buf, 0, len);
    }
    return 0;
}

static void bcm_reset(DeviceState *dev)
{
    BCM4329State *s = BCM4329(dev);
    int fn;

    s->rca = 0;
    s->selected = false;
    memset(s->cccr, 0, sizeof(s->cccr));
    memset(s->fbr, 0, sizeof(s->fbr));
    s->cccr[CCCR_SDIO_REV] = 0x32;          /* CCCR 1.20, SDIO 2.00 */
    s->cccr[CCCR_SD_REV] = 0x02;
    s->cccr[CCCR_CAPS] = 0x12;              /* SMB, 4-bit int */
    s->cccr[CCCR_CIS_PTR] = CIS0_BASE & 0xff;
    s->cccr[CCCR_CIS_PTR + 1] = (CIS0_BASE >> 8) & 0xff;
    s->cccr[CCCR_CIS_PTR + 2] = CIS0_BASE >> 16;
    s->cccr[CCCR_SPEED] = 0x01;             /* high speed supported */
    for (fn = 1; fn <= 2; fn++) {
        uint32_t cis = fn == 1 ? CIS1_BASE : CIS2_BASE;
        s->fbr[fn][0x00] = 0x00;            /* no standard interface */
        s->fbr[fn][FBR_CIS_PTR] = cis & 0xff;
        s->fbr[fn][FBR_CIS_PTR + 1] = (cis >> 8) & 0xff;
        s->fbr[fn][FBR_CIS_PTR + 2] = cis >> 16;
    }
    s->sbwindow = SI_ENUM_BASE;
    s->clkcsr = 0;
    memset(s->f1regs, 0, sizeof(s->f1regs));
    memset(s->core_regs, 0, sizeof(s->core_regs));
    s->core_regs[CORE_ARM][SBTMSTATELOW / 4] = SBTML_RESET;
    s->arm_running = false;
    while (!g_queue_is_empty(&s->rxq)) {
        g_byte_array_unref(g_queue_pop_head(&s->rxq));
    }
    s->rx_off = 0;
    s->rx_seq = s->tx_seq = 0;
    s->tx_max = TX_WINDOW;
    s->up = false;
    s->associated = false;
    bcm_update_irq(s);
}

static void bcm_realize(DeviceState *dev, Error **errp)
{
    BCM4329State *s = BCM4329(dev);

    s->debug = getenv("BCM_DEBUG") != NULL;
    s->ram = g_malloc0(RAM_SIZE);
    g_queue_init(&s->rxq);
    s->fw_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, fw_ready, s);
    s->scan_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, scan_complete, s);
    s->join_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, join_complete, s);
    qdev_init_gpio_out_named(dev, &s->irq, "irq", 1);
    bcm_build_cis(s);
    if (s->conf.peers.ncs[0]) {
        s->nic = qemu_new_nic(&bcm_net_info, &s->conf,
                              object_get_typename(OBJECT(dev)), dev->id,
                              &dev->mem_reentrancy_guard, s);
    }
    bcm_reset(dev);         /* not on a bus: nothing else resets it */
}

static const Property bcm_props[] = {
    DEFINE_NIC_PROPERTIES(BCM4329State, conf),
};

static void bcm_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = bcm_realize;
    device_class_set_props(dc, bcm_props);
    device_class_set_legacy_reset(dc, bcm_reset);
}

static const TypeInfo bcm_info = {
    .name = TYPE_BCM4329,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(BCM4329State),
    .class_init = bcm_class_init,
};

static void bcm_register_types(void)
{
    type_register_static(&bcm_info);
}

type_init(bcm_register_types)
