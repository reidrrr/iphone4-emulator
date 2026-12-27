/*
 * S5L8930X SDIO host ("sdio,s5l8930x", irq 38), as far as the kernel touches
 * it. Commands and data go through the IOP (endpoint 3, s5l8930x_iop.c); the
 * kernel's AppleIOPSDIO only uses this SDHCI-layout register block for the
 * card interrupt (DAT1): normal interrupt status +0x30 bit 8, status enable
 * +0x34, signal enable +0x38.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/arm/s5l8930x.h"

OBJECT_DECLARE_SIMPLE_TYPE(S5L8930XSDIOState, S5L8930X_SDIO)

#define SDHCI_NORMAL_INT_STATUS   0x30
#define SDHCI_ERROR_INT_STATUS    0x32
#define SDHCI_NORMAL_INT_ENABLE   0x34
#define SDHCI_NORMAL_SIGNAL       0x38
#define SDHCI_CARD_INT            0x0100

struct S5L8930XSDIOState {
    SysBusDevice parent_obj;
    MemoryRegion mr;
    qemu_irq irq;
    uint8_t regs[0x100];
    bool card_irq;
};

static uint16_t sdio_status(S5L8930XSDIOState *s)
{
    uint16_t st = lduw_le_p(s->regs + SDHCI_NORMAL_INT_STATUS);

    if (s->card_irq &&
        (lduw_le_p(s->regs + SDHCI_NORMAL_INT_ENABLE) & SDHCI_CARD_INT)) {
        st |= SDHCI_CARD_INT;
    }
    return st;
}

static void sdio_update(S5L8930XSDIOState *s)
{
    qemu_set_irq(s->irq, sdio_status(s) &
                         lduw_le_p(s->regs + SDHCI_NORMAL_SIGNAL));
}

static uint64_t sdio_read(void *opaque, hwaddr off, unsigned size)
{
    S5L8930XSDIOState *s = opaque;
    uint8_t tmp[4];
    uint64_t v;

    if (off + size > sizeof(s->regs)) {
        return 0;
    }
    memcpy(tmp, s->regs + off, size);
    if (off <= SDHCI_NORMAL_INT_STATUS && off + size > SDHCI_NORMAL_INT_STATUS) {
        stw_le_p(tmp + SDHCI_NORMAL_INT_STATUS - off, sdio_status(s));
    }
    v = ldn_le_p(tmp, size);
    return v;
}

static void sdio_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    S5L8930XSDIOState *s = opaque;
    unsigned i;

    if (off + size > sizeof(s->regs)) {
        return;
    }
    for (i = 0; i < size; i++) {
        uint8_t b = val >> (8 * i);
        hwaddr a = off + i;
        if (a >= SDHCI_NORMAL_INT_STATUS && a < SDHCI_NORMAL_INT_STATUS + 4) {
            s->regs[a] &= ~b;               /* write 1 to clear */
        } else {
            s->regs[a] = b;
        }
    }
    sdio_update(s);
}

static const MemoryRegionOps sdio_ops = {
    .read = sdio_read,
    .write = sdio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void sdio_card_irq(void *opaque, int n, int level)
{
    S5L8930XSDIOState *s = opaque;

    s->card_irq = level;
    sdio_update(s);
}

static void sdio_reset(DeviceState *dev)
{
    S5L8930XSDIOState *s = S5L8930X_SDIO(dev);

    memset(s->regs, 0, sizeof(s->regs));
    sdio_update(s);
}

static void sdio_init(Object *obj)
{
    S5L8930XSDIOState *s = S5L8930X_SDIO(obj);

    memory_region_init_io(&s->mr, obj, &sdio_ops, s, "sdio", S5L8930X_SDIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mr);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_in_named(DEVICE(obj), sdio_card_irq, "card-irq", 1);
}

static void sdio_class_init(ObjectClass *klass, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), sdio_reset);
}

static const TypeInfo sdio_info = {
    .name = TYPE_S5L8930X_SDIO,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(S5L8930XSDIOState),
    .instance_init = sdio_init,
    .class_init = sdio_class_init,
};

static void sdio_register_types(void)
{
    type_register_static(&sdio_info);
}

type_init(sdio_register_types)
