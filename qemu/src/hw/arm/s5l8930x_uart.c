/*
 * S5L8930X UART ("uart-1,samsung"), enough for AppleSamsungSerial.
 *
 * Samsung S3C-style data path (ULCON/UCON/UFCON/UMCON, UTXH at +0x20, URXH at
 * +0x24) with the S5L interrupt scheme, recovered from AppleSamsungSerial's
 * interrupt handler (0x80a0b10c) and enable paths (0x80a0b278):
 *
 *   UCON  bit 13 (0x2000)   TX interrupt enable     -> UTRSTAT 0x20 pending
 *         bit 12 (0x1000)   RX interrupt enable     -> UTRSTAT 0x08
 *         bit 11 (0x0800)   RX timeout enable       -> UTRSTAT 0x10
 *         0x14000           error/modem enables     -> UTRSTAT 0x140
 *   UTRSTAT low bits: 0 RX data ready, 1 TX buffer empty, 2 transmitter
 *         empty; pending bits above are write-one-to-clear.
 *   UFSTAT: RX count in [3:0], TX count in [7:4].
 *
 * Without the TX interrupt, the kernel's own printf works (it polls) but any
 * process writing to /dev/console blocks forever once the tty buffer fills.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/fifo8.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "chardev/char-fe.h"
#include "hw/arm/s5l8930x.h"

OBJECT_DECLARE_SIMPLE_TYPE(S5L8930XUARTState, S5L8930X_UART)

#define UCON_TX_IE      0x2000
#define UCON_RX_IE      0x1000
#define UCON_RXTO_IE    0x0800
#define ST_RX_READY     0x01
#define ST_TX_EMPTY     0x06
#define ST_RX           0x08
#define ST_RXTO         0x10
#define ST_TX           0x20
#define ST_PENDING      0x1f8

struct S5L8930XUARTState {
    SysBusDevice parent_obj;
    MemoryRegion mr;
    CharFrontend chr;
    qemu_irq irq;
    Fifo8 rx;
    uint32_t ulcon, ucon, ufcon, umcon, ubrdiv, pending;
};

static uint32_t uart_enabled(S5L8930XUARTState *s)
{
    uint32_t m = 0;

    if (s->ucon & UCON_TX_IE) {
        m |= ST_TX;
    }
    if (s->ucon & UCON_RX_IE) {
        m |= ST_RX;
    }
    if (s->ucon & UCON_RXTO_IE) {
        m |= ST_RXTO;
    }
    return m;
}

static void uart_update(S5L8930XUARTState *s)
{
    /* The transmitter drains instantly, so TX-ready is always true. */
    if (s->ucon & UCON_TX_IE) {
        s->pending |= ST_TX;
    }
    if (!fifo8_is_empty(&s->rx)) {
        s->pending |= ST_RX | ST_RXTO;
    }
    qemu_set_irq(s->irq, (s->pending & uart_enabled(s)) != 0);
}

static uint64_t uart_read(void *opaque, hwaddr off, unsigned size)
{
    S5L8930XUARTState *s = opaque;
    uint32_t v = 0;

    switch (off) {
    case 0x00: v = s->ulcon; break;
    case 0x04: v = s->ucon; break;
    case 0x08: v = s->ufcon; break;
    case 0x0c: v = s->umcon; break;
    case 0x10:
        v = ST_TX_EMPTY | (fifo8_is_empty(&s->rx) ? 0 : ST_RX_READY) |
            s->pending;
        break;
    case 0x18: v = MIN(fifo8_num_used(&s->rx), 15); break;
    case 0x24:
        if (!fifo8_is_empty(&s->rx)) {
            v = fifo8_pop(&s->rx);
            if (fifo8_is_empty(&s->rx)) {
                s->pending &= ~(ST_RX | ST_RXTO);
            }
            qemu_chr_fe_accept_input(&s->chr);
            uart_update(s);
        }
        break;
    case 0x28: v = s->ubrdiv; break;
    }
    return v;
}

static void uart_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    S5L8930XUARTState *s = opaque;
    uint8_t ch;

    switch (off) {
    case 0x00: s->ulcon = val; break;
    case 0x04: s->ucon = val; break;
    case 0x08: s->ufcon = val; break;
    case 0x0c: s->umcon = val; break;
    case 0x10: s->pending &= ~(val & ST_PENDING); break;
    case 0x20:
        ch = val;
        qemu_chr_fe_write_all(&s->chr, &ch, 1);
        break;
    case 0x28: s->ubrdiv = val; break;
    }
    uart_update(s);
}

static const MemoryRegionOps uart_ops = {
    .read = uart_read, .write = uart_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
};

static int uart_can_receive(void *opaque)
{
    S5L8930XUARTState *s = opaque;

    return fifo8_num_free(&s->rx);
}

static void uart_receive(void *opaque, const uint8_t *buf, int size)
{
    S5L8930XUARTState *s = opaque;

    fifo8_push_all(&s->rx, buf, MIN(size, fifo8_num_free(&s->rx)));
    uart_update(s);
}

static void uart_realize(DeviceState *dev, Error **errp)
{
    S5L8930XUARTState *s = S5L8930X_UART(dev);

    qemu_chr_fe_set_handlers(&s->chr, uart_can_receive, uart_receive,
                             NULL, NULL, s, NULL, true);
}

static void uart_init(Object *obj)
{
    S5L8930XUARTState *s = S5L8930X_UART(obj);

    memory_region_init_io(&s->mr, obj, &uart_ops, s, "s5l-uart", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mr);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    fifo8_create(&s->rx, 64);
}

static const Property uart_props[] = {
    DEFINE_PROP_CHR("chardev", S5L8930XUARTState, chr),
};

static void uart_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = uart_realize;
    device_class_set_props(dc, uart_props);
}

static const TypeInfo uart_info = {
    .name = TYPE_S5L8930X_UART,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(S5L8930XUARTState),
    .instance_init = uart_init,
    .class_init = uart_class_init,
};

static void uart_register_types(void)
{
    type_register_static(&uart_info);
}

type_init(uart_register_types)
