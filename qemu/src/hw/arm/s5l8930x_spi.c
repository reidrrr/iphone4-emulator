/*
 * S5L8930X SPI controller ("spi-1,samsung", spi-version 1), as driven by
 * AppleSamsungSPIController (kernelcache 0x803fd000):
 *
 *   +0x00 control      written with the start value per transfer
 *   +0x04 setup        interrupt enables: 0x80 TX, 0x100 RX (0x200000 on v1)
 *   +0x08 status       [10:6] TX FIFO level, [15:11] RX FIFO level,
 *                      bits 0-3 and 22 events, write 1 to clear
 *   +0x0c pin          bit 1 drives the internal chip select
 *   +0x10 TX FIFO      +0x20 RX FIFO (16 entries each)
 *   +0x34 / +0x4c      transfer length
 *
 * The driver fills the TX FIFO, enables interrupts and, from its interrupt
 * handler, reads what came back and tops the TX FIFO up. Here every byte
 * written to the TX FIFO is clocked out to the attached device at once and
 * its reply lands in the RX FIFO; the interrupt is asserted while RX data is
 * waiting and RX/TX interrupts are enabled.
 *
 * Chip select is a GPIO on the n90 (function-spi_cs0), so the device sees it
 * through its own GPIO line rather than through this controller.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/fifo8.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/ssi/ssi.h"
#include "hw/arm/s5l8930x.h"

OBJECT_DECLARE_SIMPLE_TYPE(S5L8930XSPIState, S5L8930X_SPI)

#define SPI_FIFO        16
#define SPI_SETUP_INTS  (0x80 | 0x100 | 0x200000)

struct S5L8930XSPIState {
    SysBusDevice parent_obj;
    MemoryRegion mr;
    qemu_irq irq;
    SSIBus *bus;
    uint32_t regs[0x80 / 4];
    Fifo8 rx;
};

static void spi_update(S5L8930XSPIState *s)
{
    qemu_set_irq(s->irq, (s->regs[0x04 / 4] & SPI_SETUP_INTS) &&
                         !fifo8_is_empty(&s->rx));
}

static uint64_t spi_read(void *opaque, hwaddr off, unsigned size)
{
    S5L8930XSPIState *s = opaque;
    uint32_t v;

    switch (off) {
    case 0x08:
        v = s->regs[0x08 / 4] | (fifo8_num_used(&s->rx) << 11);
        return v;
    case 0x20:
        v = fifo8_is_empty(&s->rx) ? 0 : fifo8_pop(&s->rx);
        spi_update(s);
        return v;
    default:
        return off < sizeof(s->regs) ? s->regs[off / 4] : 0;
    }
}

static void spi_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    S5L8930XSPIState *s = opaque;

    switch (off) {
    case 0x08:
        s->regs[0x08 / 4] &= ~val;
        break;
    case 0x10: {
        uint8_t in = ssi_transfer(s->bus, val & 0xff);
        if (!fifo8_is_full(&s->rx)) {
            fifo8_push(&s->rx, in);
        }
        s->regs[0x08 / 4] |= 0x1;
        break;
    }
    default:
        if (off < sizeof(s->regs)) {
            s->regs[off / 4] = val;
        }
        if (off == 0x00 && (val & 0xc)) {       /* FIFO resets */
            fifo8_reset(&s->rx);
        }
        break;
    }
    spi_update(s);
}

static const MemoryRegionOps spi_ops = {
    .read = spi_read,
    .write = spi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void spi_reset(DeviceState *dev)
{
    S5L8930XSPIState *s = S5L8930X_SPI(dev);

    memset(s->regs, 0, sizeof(s->regs));
    fifo8_reset(&s->rx);
}

static void spi_init(Object *obj)
{
    S5L8930XSPIState *s = S5L8930X_SPI(obj);

    memory_region_init_io(&s->mr, obj, &spi_ops, s, "spi", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mr);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->bus = ssi_create_bus(DEVICE(obj), "ssi");
    fifo8_create(&s->rx, SPI_FIFO);
}

static void spi_class_init(ObjectClass *klass, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), spi_reset);
}

static const TypeInfo spi_info = {
    .name = TYPE_S5L8930X_SPI,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(S5L8930XSPIState),
    .instance_init = spi_init,
    .class_init = spi_class_init,
};

static void spi_register_types(void)
{
    type_register_static(&spi_info);
}

type_init(spi_register_types)
