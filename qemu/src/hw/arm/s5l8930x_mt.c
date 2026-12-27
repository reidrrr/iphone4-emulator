/*
 * iPhone 4 multi-touch controller (DT "multi-touch,n90": a Zephyr2-family
 * "N1" part driven by AppleMultitouchN1SPI on spi1), attached as an SSI
 * peripheral. Protocol recovered from AppleMultitouchSPI (kernelcache
 * 0x804c3000) and MultitouchSupport; see docs/notes/FINDINGS-20-touch.md.
 *
 * Lines: chip select (GPIO 49, active low) via SSI_GPIO_CS; reset (GPIO 34,
 * active low); host interrupt out to GPIO 21, configured falling-edge by the
 * driver.
 *
 * Two personalities:
 *
 * HBPP, the controller's boot ROM. The driver probes it, pokes registers,
 * downloads the firmware from N90.mtprops ("0x0079.bin") and calibration
 * data, then executes it. Commands: 1c 73 (read register), 1e 33 (write
 * register), 1f 01 (calibrate), 1d 53 (execute), 19 c1 (reset); every
 * ATN_ACK (1a a1 ...) clocks out the status of the last command.
 *
 * Firmware. 16-byte packets, byte-sum checksum at 0xe..0xf. Queries are sent
 * twice and answered during the second copy, rx[0] echoing the command:
 *   e2          device info: [2] interface version, [3..4] max packet size
 *   e3 id       report info: [2] error, [3..4] report length
 *   e6 id ..    short report read (<= 11 bytes): data at [3]
 *   e7 id ..    long report read: stage 2 is len + 5 bytes, data at [3],
 *               checksum after it
 *   ea / eb     frame read: a 16-byte "result length" transfer answered
 *               at once ([0] = 0xe?, [1..2] length), then a length + 5 byte
 *               transfer carrying ea xx len16 hdrsum, the frame, sum16
 * Frames use MultitouchSupport's binary format (parser type 0): a 0x18 byte
 * header then 0x1c byte path records, little endian (Endianness 1).
 *
 * Touch input comes from the host pointer: absolute events from a display,
 * or relative ones (monitor mouse_move) accumulated from the top left.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/ssi/ssi.h"
#include "ui/input.h"
#include "hw/arm/s5l8930x.h"

OBJECT_DECLARE_SIMPLE_TYPE(S5L8930XMTState, S5L8930X_MT)

#define MT_FRAME_MAX    0x2000

/* HBPP status words (0x804caf30, 0x804cb36c): idle / command accepted */
#define HBPP_IDLE       0x4bc1
#define HBPP_OK         0x4ad1
#define N1_VERSION      0x434d11a0      /* 0x10008ffc, as the driver expects */

/* Device identity (reports) */
#define MT_FAMILY_ID    0x51            /* Zephyr2, phone-sized (50 x 75 mm) */
#define MT_ROWS         15
#define MT_COLS         10
#define MT_SURFACE_W    5000            /* 1/100 mm */
#define MT_SURFACE_H    7500
#define MT_SCREEN_W     640
#define MT_SCREEN_H     960

/*
 * Path positions are in 1/100 mm from the first electrode. MultitouchSupport
 * maps them to the screen through bounds built by alg_InitRowColXYConvert
 * (0x3557fe20) from the family's electrode pitch (Z2: rows 36/7 mm, columns
 * 56/11 mm) and a 42/256-pitch margin: x -83..4664 (10 columns), y -84..7284
 * (15 rows). Normalised y runs from the bottom of the screen up.
 */
#define MT_X_MIN        (-83)
#define MT_X_MAX        4664
#define MT_Y_MIN        (-84)
#define MT_Y_MAX        7284
#define MT_MAX_PATH     11              /* path ids 1..11 */
#define MT_IFACE_VER    1
#define MT_MAX_PACKET   0x1000

/* MultitouchSupport path states */
enum { PATH_MAKE = 3, PATH_TOUCHING = 4, PATH_BREAK = 5, PATH_OUT = 7 };

#define FRAME_HDR       0x18
#define PATH_REC        0x1c
#define FRAME_PERIOD_NS (NANOSECONDS_PER_SECOND / 60)

struct S5L8930XMTState {
    SSIPeripheral parent_obj;
    qemu_irq irq;
    bool debug;

    uint8_t tx[MT_FRAME_MAX];
    uint32_t txlen;
    uint8_t resp[MT_FRAME_MAX];
    uint32_t resplen;
    uint32_t frames;
    bool fw;                        /* firmware running (else HBPP) */

    /* HBPP */
    uint16_t ack;
    uint32_t read_val;
    bool read_pending;
    struct { uint32_t addr, val; } regs[32];
    int nregs;

    /* firmware: prepared answer for the next transfer */
    uint8_t next[MT_FRAME_MAX];
    uint32_t nextlen;

    /* touch */
    QEMUTimer *timer;
    int64_t next_frame;         /* deadline of the next report */
    int x, y;                       /* screen pixels */
    int wx, wy;                     /* window pixels (s5l8930x_rotation) */
    bool down;                      /* pointer button held */
    int state;                      /* path state to report, 0 = idle */
    uint8_t frame_no;
    uint8_t frame[FRAME_HDR + 4 * PATH_REC];
    uint32_t framelen;              /* pending frame, 0 = none */
    uint8_t path_id;
    int reset_level;                /* last level on the reset line */
};

static uint16_t sum16(const uint8_t *p, uint32_t n)
{
    uint32_t s = 0;

    while (n--) {
        s += *p++;
    }
    return s;
}

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = v;
    p[1] = v >> 8;
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, v);
    put16(p + 2, v >> 16);
}

/* ---- HBPP ---- */

/* addresses and values go as two big-endian halfwords, low half first */
static uint32_t hbpp_word(const uint8_t *p)
{
    return (p[0] << 8 | p[1]) | (uint32_t)(p[2] << 8 | p[3]) << 16;
}

static uint32_t *hbpp_reg(S5L8930XMTState *s, uint32_t addr)
{
    int i;

    for (i = 0; i < s->nregs; i++) {
        if (s->regs[i].addr == addr) {
            return &s->regs[i].val;
        }
    }
    if (s->nregs == ARRAY_SIZE(s->regs)) {
        return NULL;
    }
    s->regs[s->nregs].addr = addr;
    s->regs[s->nregs].val = addr == 0x10008ffc ? N1_VERSION : 0;
    return &s->regs[s->nregs++].val;
}

static void hbpp_command(S5L8930XMTState *s)
{
    const uint8_t *t = s->tx;
    uint32_t *r;

    if (s->txlen >= 2 && t[0] == 0x1a && t[1] == 0xa1) {
        s->read_pending = false;        /* ATN_ACK: status already sent */
        s->ack = HBPP_IDLE;
        return;
    }
    s->ack = HBPP_OK;
    s->read_pending = false;
    if (s->txlen >= 8 && t[0] == 0x1c && t[1] == 0x73) {          /* read */
        r = hbpp_reg(s, hbpp_word(t + 2));
        s->read_val = r ? *r : 0;
        s->read_pending = true;
    } else if (s->txlen >= 16 && t[0] == 0x1e && t[1] == 0x33) {  /* write */
        uint32_t mask = hbpp_word(t + 6), val = hbpp_word(t + 10);
        r = hbpp_reg(s, hbpp_word(t + 2));
        if (r) {
            *r = (*r & ~mask) | (val & mask);
        }
    } else if (s->txlen >= 12 && t[0] == 0x1d && t[1] == 0x53) {  /* execute */
        s->fw = true;
        s->nextlen = 0;
    }
}

static void hbpp_prepare(S5L8930XMTState *s)
{
    uint32_t i;

    for (i = 0; i < 64; i += 2) {
        s->resp[i] = s->ack >> 8;
        s->resp[i + 1] = s->ack;
    }
    if (s->read_pending) {
        s->resp[2] = s->read_val >> 8;
        s->resp[3] = s->read_val;
        s->resp[4] = s->read_val >> 24;
        s->resp[5] = s->read_val >> 16;
    }
    s->resplen = 64;
}

/* ---- firmware: reports ---- */

/* Returns the report's length, filling data if non-NULL; -1 if unknown. */
static int mt_report(S5L8930XMTState *s, uint8_t id, uint8_t *d)
{
    uint8_t buf[16] = { 0 };
    int n;

    switch (id) {
    case 0xd1:                          /* Family ID */
        buf[0] = MT_FAMILY_ID;
        n = 1;
        break;
    case 0xd3:                          /* sensor info */
        buf[0] = 1;                     /* Endianness: little */
        buf[1] = MT_ROWS;
        buf[2] = MT_COLS;
        buf[3] = 0x01;                  /* bcdVersion 1.00 */
        buf[4] = 0x00;
        n = 5;
        break;
    case 0xd9:                          /* surface dimensions */
        put32(buf, MT_SURFACE_W);
        put32(buf + 4, MT_SURFACE_H);
        n = 8;
        break;
    case 0xd7:                          /* buttons */
        n = 1;
        break;
    case 0xd0:
        /*
         * Sensor regions: count, then 7-byte entries {type, first row, rows,
         * 1, first column, columns, 0}, the layout MultitouchSupport
         * synthesises itself when a device reports none (0x35580af2).
         */
        buf[0] = 1;
        buf[1] = 1;                     /* type: Multitouch */
        buf[2] = 0;
        buf[3] = MT_ROWS;
        buf[4] = 1;
        buf[5] = 0;
        buf[6] = MT_COLS;
        n = 8;
        break;
    case 0xa1:                          /* sensor region parameters */
        n = 6;
        break;
    default:
        return -1;
    }
    if (d) {
        memcpy(d, buf, n);
    }
    return n;
}

static void fw_answer16(S5L8930XMTState *s)
{
    put16(s->next + 0xe, sum16(s->next, 0xe));
    s->nextlen = 16;
}

static void fw_command(S5L8930XMTState *s)
{
    const uint8_t *t = s->tx;
    int n;

    if (s->txlen < 16) {
        return;
    }
    memset(s->next, 0, 64);
    switch (t[0]) {
    case 0xe2:                          /* device info */
        s->next[0] = 0xe2;
        s->next[2] = MT_IFACE_VER;
        put16(s->next + 3, MT_MAX_PACKET);
        fw_answer16(s);
        break;
    case 0xe3:                          /* report info */
        n = mt_report(s, t[1], NULL);
        s->next[0] = 0xe3;
        s->next[1] = t[1];
        s->next[2] = n < 0 ? 1 : 0;
        put16(s->next + 3, MAX(n, 0));
        fw_answer16(s);
        break;
    case 0xe6:                          /* short report read */
        if (t[2] == 0) {
            s->next[0] = 0xe6;
            s->next[1] = t[1];
            mt_report(s, t[1], s->next + 3);
            fw_answer16(s);
        }
        break;
    case 0xe7:                          /* long report read */
        if (t[2] == 0) {
            uint16_t len = t[3] | t[4] << 8;
            if (len + 5 > MT_FRAME_MAX) {
                break;
            }
            memset(s->next, 0, len + 5);
            s->next[0] = 0xe7;
            s->next[1] = t[1];
            mt_report(s, t[1], s->next + 3);
            put16(s->next + len + 3, sum16(s->next, len + 3));
            s->nextlen = len + 5;
        }
        break;
    case 0xea:
    case 0xeb:
        if (t[2] == 0 && s->framelen) {
            /* the frame itself, for the length + 5 byte transfer */
            uint32_t len = s->framelen + 2;     /* payload + its checksum */
            uint8_t *p = s->next;
            p[0] = t[0];
            p[1] = t[1];
            put16(p + 2, len);
            p[4] = -(p[0] + p[1] + p[2] + p[3]);
            memcpy(p + 5, s->frame, s->framelen);
            put16(p + 5 + s->framelen, sum16(s->frame, s->framelen));
            s->nextlen = 5 + len;
        } else if (t[2] == 1) {
            s->framelen = 0;                    /* frame delivered */
            qemu_set_irq(s->irq, 1);
        }
        break;
    default:
        if (s->debug) {
            qemu_log("mt: firmware command %#x not handled\n", t[0]);
        }
        break;
    }
}

static void fw_prepare(S5L8930XMTState *s)
{
    if (s->nextlen) {
        memcpy(s->resp, s->next, s->nextlen);
        s->resplen = s->nextlen;
        s->nextlen = 0;
        return;
    }
    memset(s->resp, 0, 16);
    if (s->framelen) {
        /* result length, answered in the same transfer */
        s->resp[0] = 0xea;
        put16(s->resp + 1, s->framelen + 2);
        put16(s->resp + 0xe, sum16(s->resp, 0xe));
    }
    s->resplen = 16;
}

/* ---- touch frames ---- */

static void mt_make_frame(S5L8930XMTState *s)
{
    uint8_t *h = s->frame, *p = s->frame + FRAME_HDR;
    uint32_t ms = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);

    memset(s->frame, 0, sizeof(s->frame));
    h[0] = 0x44;
    h[1] = s->frame_no++;
    h[2] = FRAME_HDR;
    h[3] = 2;                           /* header version */
    put32(h + 4, ms);
    h[0x10] = 1;                        /* paths */
    h[0x11] = PATH_REC;

    p[0] = s->path_id;
    p[1] = s->state;
    p[2] = 2;                           /* finger identity: index */
    p[3] = 1;                           /* hand */
    put16(p + 4, MT_X_MIN + s->x * (MT_X_MAX - MT_X_MIN) / (MT_SCREEN_W - 1));
    /* the sensor's rows count up from the bottom of the screen */
    put16(p + 6, MT_Y_MIN + (MT_SCREEN_H - 1 - s->y) * (MT_Y_MAX - MT_Y_MIN) /
                 (MT_SCREEN_H - 1));
    put16(p + 0xc, 900);                /* contact size: ~9 mm finger */
    put16(p + 0xe, 800);
    put16(p + 0x12, s->state == PATH_OUT ? 0 : 400);   /* pressure / density */
    s->framelen = FRAME_HDR + PATH_REC;
    if (s->debug) {
        qemu_log("mt: frame %u state %d at %d,%d\n", h[1], s->state, s->x, s->y);
    }
    qemu_set_irq(s->irq, 0);            /* falling edge: frame ready */
}

static void mt_tick(void *opaque)
{
    S5L8930XMTState *s = opaque;

    if (!s->fw || !s->state) {
        return;
    }
    if (!s->framelen) {
        mt_make_frame(s);
        if (s->state == PATH_MAKE) {
            s->state = PATH_TOUCHING;
        } else if (s->state == PATH_BREAK) {
            s->state = PATH_OUT;
        } else if (s->state == PATH_OUT) {
            s->state = 0;
            return;
        }
    }
    /* a steady 60 Hz: step from the last deadline, not from now */
    {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

        s->next_frame = s->next_frame > now - FRAME_PERIOD_NS ?
                        s->next_frame + FRAME_PERIOD_NS : now + FRAME_PERIOD_NS;
        timer_mod(s->timer, s->next_frame);
    }
}

static void mt_input(DeviceState *dev, QemuConsole *src, InputEvent *evt)
{
    S5L8930XMTState *s = S5L8930X_MT(dev);

    switch (evt->type) {
    case INPUT_EVENT_KIND_ABS: {
        /* the window's pixels, turned back onto the portrait screen */
        InputMoveEvent *m = evt->u.abs.data;
        int r = s5l8930x_rotation, ww = r ? MT_SCREEN_H : MT_SCREEN_W;
        int wh = r ? MT_SCREEN_W : MT_SCREEN_H;
        int max = m->axis == INPUT_AXIS_X ? ww - 1 : wh - 1;
        int v = qemu_input_scale_axis(m->value, INPUT_EVENT_ABS_MIN,
                                      INPUT_EVENT_ABS_MAX, 0, max);
        if (m->axis == INPUT_AXIS_X) {
            s->wx = v;
        } else {
            s->wy = v;
        }
        if (r == 1) {                       /* the screen's top at the right */
            s->x = s->wy;
            s->y = MT_SCREEN_H - 1 - s->wx;
        } else if (r == 3) {                /* at the left */
            s->x = MT_SCREEN_W - 1 - s->wy;
            s->y = s->wx;
        } else {
            s->x = s->wx;
            s->y = s->wy;
        }
        break;
    }
    case INPUT_EVENT_KIND_REL: {
        InputMoveEvent *m = evt->u.rel.data;
        /* one pointer unit = one screen pixel */
        if (m->axis == INPUT_AXIS_X) {
            s->x = MIN(MAX(s->x + m->value, 0), MT_SCREEN_W - 1);
        } else {
            s->y = MIN(MAX(s->y + m->value, 0), MT_SCREEN_H - 1);
        }
        break;
    }
    case INPUT_EVENT_KIND_BTN: {
        InputBtnEvent *b = evt->u.btn.data;
        if (b->button != INPUT_BUTTON_LEFT || b->down == s->down) {
            break;
        }
        s->down = b->down;
        if (b->down) {
            s->path_id = s->path_id % MT_MAX_PATH + 1;
            s->state = PATH_MAKE;
        } else if (s->state) {
            s->state = PATH_BREAK;
        }
        break;
    }
    default:
        break;
    }
}

static void mt_input_sync(DeviceState *dev)
{
    S5L8930XMTState *s = S5L8930X_MT(dev);

    if (s->debug) {
        qemu_log("mt: input %d,%d down %d state %d fw %d\n",
                 s->x, s->y, s->down, s->state, s->fw);
    }
    if (s->state && !timer_pending(s->timer)) {
        mt_tick(s);
    }
}

static const QemuInputHandler mt_input_handler = {
    .name  = "iPhone multi-touch",
    .mask  = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS | INPUT_EVENT_MASK_REL,
    .event = mt_input,
    .sync  = mt_input_sync,
};

/* ---- SPI ---- */

/*
 * Back to the boot ROM, as after a reset: the driver does this (19 c1) each
 * time the display wakes, then reloads the firmware. Any undelivered frame is
 * dropped and the interrupt line released, or the falling-edge interrupt for
 * the next frame would never come.
 */
static void mt_boot_rom(S5L8930XMTState *s)
{
    s->fw = false;
    s->ack = HBPP_IDLE;
    s->read_pending = false;
    s->nextlen = 0;
    s->framelen = 0;
    s->state = 0;
    qemu_set_irq(s->irq, 1);
}

static void mt_log_frame(S5L8930XMTState *s)
{
    char line[3 * 48 + 1];
    uint32_t i, n = MIN(s->txlen, 48);

    for (i = 0; i < n; i++) {
        snprintf(line + 3 * i, 4, "%02x ", s->tx[i]);
    }
    line[3 * n] = 0;
    qemu_log("mt: %s frame %u len %u: %s\n", s->fw ? "fw" : "hbpp",
             s->frames, s->txlen, line);
}

/* The SSI core passes the line level; chip select is active low. */
static int mt_set_cs(SSIPeripheral *dev, bool level)
{
    S5L8930XMTState *s = S5L8930X_MT(dev);

    if (!level) {
        s->txlen = 0;
        if (s->fw) {
            fw_prepare(s);
        } else {
            hbpp_prepare(s);
        }
    } else if (s->txlen) {
        if (s->debug) {
            mt_log_frame(s);
        }
        if (s->txlen == 2 && s->tx[0] == 0x19 && s->tx[1] == 0xc1) {
            mt_boot_rom(s);
        } else if (s->fw) {
            fw_command(s);
        } else {
            hbpp_command(s);
        }
        s->frames++;
    }
    return 0;
}

static uint32_t mt_transfer(SSIPeripheral *dev, uint32_t val)
{
    S5L8930XMTState *s = S5L8930X_MT(dev);
    uint32_t i = s->txlen;

    if (s->txlen < MT_FRAME_MAX) {
        s->tx[s->txlen++] = val;
    }
    return i < s->resplen ? s->resp[i] : 0;
}

/*
 * Reset line (device tree function-reset: GPIO 20, active low). The driver
 * drives it low to reset the controller, around every display power-up and
 * power-down, and releases it by making the pin an input again. Entering
 * reset returns the controller to its boot ROM.
 */
static void mt_reset_in(void *opaque, int n, int level)
{
    S5L8930XMTState *s = opaque;

    if (s->debug && level != s->reset_level) {
        qemu_log("mt: reset line %d -> %d (fw %d)\n", s->reset_level, level,
                 s->fw);
    }
    if (!level && s->reset_level) {
        mt_boot_rom(s);
    }
    s->reset_level = level;
}

static void mt_realize(SSIPeripheral *dev, Error **errp)
{
    S5L8930XMTState *s = S5L8930X_MT(dev);

    s->debug = getenv("MT_DEBUG") != NULL;
    s->ack = HBPP_IDLE;
    qdev_init_gpio_out_named(DEVICE(dev), &s->irq, "irq", 1);
    qdev_init_gpio_in_named(DEVICE(dev), mt_reset_in, "reset", 1);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, mt_tick, s);
    qemu_input_handler_register(DEVICE(dev), &mt_input_handler);
}

static void mt_reset(DeviceState *dev)
{
    S5L8930XMTState *s = S5L8930X_MT(dev);

    qemu_set_irq(s->irq, 1);            /* interrupt line idles high */
    s->reset_level = 1;                 /* reset released (pulled up) */
}

static void mt_class_init(ObjectClass *klass, const void *data)
{
    SSIPeripheralClass *k = SSI_PERIPHERAL_CLASS(klass);

    k->realize = mt_realize;
    k->transfer = mt_transfer;
    k->set_cs = mt_set_cs;
    k->cs_polarity = SSI_CS_LOW;
    device_class_set_legacy_reset(DEVICE_CLASS(klass), mt_reset);
}

static const TypeInfo mt_info = {
    .name = TYPE_S5L8930X_MT,
    .parent = TYPE_SSI_PERIPHERAL,
    .instance_size = sizeof(S5L8930XMTState),
    .class_init = mt_class_init,
};

static void mt_register_types(void)
{
    type_register_static(&mt_info);
}

type_init(mt_register_types)
