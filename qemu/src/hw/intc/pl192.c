/*
 * ARM PrimeCell PL192 Vectored Interrupt Controller.
 *
 * The S5L8930X device tree describes its interrupt controller as "vic,pl192"
 * and instantiates four banks at 0x10000 intervals, giving 128 lines. PL190
 * (which QEMU already has) only implements 16 vector-address registers and
 * lacks VICSWPRIORITYMASK, so iBoot's programming of VECTADDR16..31 and
 * offset 0x24 is rejected by it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qom/object.h"
#include "hw/core/qdev-properties.h"

#define PL192_NUM_IRQS 32

#define TYPE_PL192 "pl192"
OBJECT_DECLARE_SIMPLE_TYPE(PL192State, PL192)

struct PL192State {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t level;          /* raw input state                    */
    uint32_t soft_level;     /* software-asserted interrupts       */
    uint32_t irq_enable;
    uint32_t fiq_select;     /* 1 = route to FIQ                   */
    uint32_t protection;
    uint32_t sw_priority_mask;
    uint32_t priority_daisy;
    uint32_t vect_addr[PL192_NUM_IRQS];
    uint32_t vect_priority[PL192_NUM_IRQS];
    uint32_t address;        /* vector of the interrupt being served */
    uint32_t edge_mask;      /* lines latched on a rising edge       */
    int      current;        /* index being served, -1 if none       */
    qemu_irq irq;
    qemu_irq fiq;
    /*
     * Next VIC in the daisy chain. When this bank has nothing of its own to
     * serve, a read of VICADDRESS returns the chained bank's vector: Apple's
     * AppleARMPL192VIC reads only VIC0's ADDRESS for every interrupt below 64
     * and expects, e.g., 0x8000002a for line 42 on VIC1.
     */
    struct PL192State *daisy;
};

static const unsigned char pl192_id[] = {
    0x92, 0x11, 0x04, 0x00, 0x0d, 0xf0, 0x05, 0xb1
};

static inline uint32_t pl192_raw(PL192State *s)
{
    return s->level | s->soft_level;
}

static inline uint32_t pl192_irq_pending(PL192State *s)
{
    return pl192_raw(s) & s->irq_enable & ~s->fiq_select;
}

static inline uint32_t pl192_fiq_pending(PL192State *s)
{
    return pl192_raw(s) & s->irq_enable & s->fiq_select;
}

static void pl192_update(PL192State *s)
{
    qemu_set_irq(s->irq, pl192_irq_pending(s) != 0);
    qemu_set_irq(s->fiq, pl192_fiq_pending(s) != 0);
}

static void pl192_set_irq(void *opaque, int irq, int level)
{
    PL192State *s = opaque;

    if (level) {
        s->level |= 1u << irq;
    } else if (!(s->edge_mask & (1u << irq))) {
        s->level &= ~(1u << irq);
    }
    pl192_update(s);
}

/*
 * Pick the highest-priority pending interrupt. PL192 gives each source a
 * 4-bit priority; ties break towards the lower interrupt number.
 */
static int pl192_best_pending(PL192State *s)
{
    uint32_t pending = pl192_irq_pending(s);
    int best = -1;
    uint32_t best_prio = 0x10;
    int i;

    for (i = 0; i < PL192_NUM_IRQS; i++) {
        if (!(pending & (1u << i))) {
            continue;
        }
        if (s->vect_priority[i] < best_prio) {
            best_prio = s->vect_priority[i];
            best = i;
        }
    }
    return best;
}

static uint64_t pl192_read(void *opaque, hwaddr offset, unsigned size)
{
    PL192State *s = opaque;

    if (offset >= 0xfe0 && offset < 0x1000) {
        return pl192_id[(offset - 0xfe0) >> 2];
    }
    if (offset >= 0x100 && offset < 0x180) {
        return s->vect_addr[(offset - 0x100) >> 2];
    }
    if (offset >= 0x200 && offset < 0x280) {
        return s->vect_priority[(offset - 0x200) >> 2];
    }

    switch (offset) {
    case 0x00: /* IRQSTATUS   */ return pl192_irq_pending(s);
    case 0x04: /* FIQSTATUS   */ return pl192_fiq_pending(s);
    case 0x08: /* RAWINTR     */ return pl192_raw(s);
    case 0x0c: /* INTSELECT   */ return s->fiq_select;
    case 0x10: /* INTENABLE   */ return s->irq_enable;
    case 0x18: /* SOFTINT     */ return s->soft_level;
    case 0x20: /* PROTECTION  */ return s->protection;
    case 0x24: /* SWPRIORITYMASK */ return s->sw_priority_mask;
    case 0x28: /* PRIORITYDAISY  */ return s->priority_daisy;
    case 0xf00: /* ADDRESS */
        if (s->current < 0) {
            int best = pl192_best_pending(s);
            if (best >= 0) {
                s->current = best;
                s->address = s->vect_addr[best];
                /* acknowledging an edge-latched line clears it */
                if (s->edge_mask & (1u << best)) {
                    s->level &= ~(1u << best);
                    pl192_update(s);
                }
            } else if (s->daisy) {
                return pl192_read(s->daisy, 0xf00, 4);
            }
        }
        return s->address;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "pl192_read: bad offset 0x%x\n", (int)offset);
        return 0;
    }
}

static bool pl192_debug_on;
static bool pl192_debug_inited;

static inline bool pl192_debug(void)
{
    if (unlikely(!pl192_debug_inited)) {
        pl192_debug_on = getenv("PL192_DEBUG") != NULL;
        pl192_debug_inited = true;
    }
    return pl192_debug_on;
}

static void pl192_write(void *opaque, hwaddr offset,
                        uint64_t val, unsigned size)
{
    PL192State *s = opaque;

    if (offset >= 0x100 && offset < 0x180) {
        int n = (offset - 0x100) >> 2;
        s->vect_addr[n] = val;
        return;
    }
    if (offset >= 0x200 && offset < 0x280) {
        s->vect_priority[(offset - 0x200) >> 2] = val & 0xf;
        return;
    }

    switch (offset) {
    case 0x0c: s->fiq_select = val; break;
    case 0x10:
        s->irq_enable |= val;
        if (unlikely(pl192_debug())) {
            fprintf(stderr, "pl192 %s enable |= %08x -> %08x\n",
                    object_get_canonical_path_component(OBJECT(s)),
                    (uint32_t)val, s->irq_enable);
        }
        break;
    case 0x14:
        s->irq_enable &= ~val;
        if (unlikely(pl192_debug())) {
            fprintf(stderr, "pl192 %s enable &= ~%08x -> %08x\n",
                    object_get_canonical_path_component(OBJECT(s)),
                    (uint32_t)val, s->irq_enable);
        }
        break;
    case 0x18:
        s->soft_level |= val;
        break;
    case 0x1c:
        s->soft_level &= ~val;
        break;
    case 0x20: s->protection = val & 1; break;
    case 0x24: s->sw_priority_mask = val; break;
    case 0x28: s->priority_daisy = val; break;
    case 0xf00: /* ADDRESS write: end of interrupt */
        s->current = -1;
        s->address = 0;
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "pl192_write: bad offset 0x%x\n", (int)offset);
        return;
    }
    pl192_update(s);
}

static const MemoryRegionOps pl192_ops = {
    .read = pl192_read,
    .write = pl192_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
};

static void pl192_reset_hold(Object *obj, ResetType type)
{
    PL192State *s = PL192(obj);
    int i;

    s->level = 0;
    s->soft_level = 0;
    s->irq_enable = 0;
    s->fiq_select = 0;
    s->protection = 0;
    s->sw_priority_mask = 0xffff;
    s->priority_daisy = 0;
    s->address = 0;
    s->current = -1;
    for (i = 0; i < PL192_NUM_IRQS; i++) {
        s->vect_addr[i] = 0;
        s->vect_priority[i] = 0xf;
    }
}

static void pl192_init(Object *obj)
{
    PL192State *s = PL192(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &pl192_ops, s, "pl192", 0x1000);
    sysbus_init_mmio(sbd, &s->iomem);
    qdev_init_gpio_in(DEVICE(obj), pl192_set_irq, PL192_NUM_IRQS);
    sysbus_init_irq(sbd, &s->irq);
    sysbus_init_irq(sbd, &s->fiq);
}

static const Property pl192_properties[] = {
    DEFINE_PROP_LINK("daisy", PL192State, daisy, TYPE_PL192, PL192State *),
    /*
     * Sources that signal with a pulse rather than holding their line until
     * serviced. A pulse is remembered until the interrupt is acknowledged
     * (VICADDRESS read), so it can't be missed while the CPU has IRQs masked.
     */
    DEFINE_PROP_UINT32("edge-mask", PL192State, edge_mask, 0),
};

static const VMStateDescription vmstate_pl192 = {
    .name = "pl192",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(level, PL192State),
        VMSTATE_UINT32(soft_level, PL192State),
        VMSTATE_UINT32(irq_enable, PL192State),
        VMSTATE_UINT32(fiq_select, PL192State),
        VMSTATE_UINT32(protection, PL192State),
        VMSTATE_UINT32(sw_priority_mask, PL192State),
        VMSTATE_UINT32(priority_daisy, PL192State),
        VMSTATE_UINT32_ARRAY(vect_addr, PL192State, PL192_NUM_IRQS),
        VMSTATE_UINT32_ARRAY(vect_priority, PL192State, PL192_NUM_IRQS),
        VMSTATE_UINT32(address, PL192State),
        VMSTATE_INT32(current, PL192State),
        VMSTATE_END_OF_LIST()
    }
};

static void pl192_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->vmsd = &vmstate_pl192;
    device_class_set_props(dc, pl192_properties);
    rc->phases.hold = pl192_reset_hold;
}

static const TypeInfo pl192_info = {
    .name          = TYPE_PL192,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(PL192State),
    .instance_init = pl192_init,
    .class_init    = pl192_class_init,
};

static void pl192_register_types(void)
{
    type_register_static(&pl192_info);
}

type_init(pl192_register_types)
