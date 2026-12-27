/*
 * S5L8930X GPIO controller and interrupt block ("gpio,s5l8930x", irq 116),
 * with the iPhone 4's buttons attached.
 *
 * Layout (openiBoot plat-a4/gpio.c):
 *   +pin*4   per-pin config: bit 0 level (input) / value (output),
 *            bits 1-3 interrupt mode (4 level-high, 6 level-low, 8 rising,
 *            0xa falling, 0xc both edges), bit 9 interrupt configured
 *   +0x800 + 4*block   interrupt disable (write 1s)
 *   +0x840 + 4*block   interrupt enable (write 1s)
 *   +0x880 + 4*block   interrupt status (write 1 to clear)
 *   +0xc00             summary: bit n = block n has an enabled pending pin
 *
 * Buttons (device tree "buttons" node, openiBoot buttons.h) are active low on
 * pins 0 home, 1 hold (sleep/wake), 2 volume up, 3 volume down, 4 ring/silent
 * switch. With every pin reading 0, iOS sees all of them held down.
 * Keyboard (QEMU input): Home = h / Home key, Sleep/Wake = p / End,
 * volume = +/-, ring switch = m.
 *
 * Other devices attach through qdev GPIO lines: output n follows bit 0 of
 * pin n's register (chip selects, resets), input n drives pin n (interrupts).
 * The device tree names pins as port << 8 | pin, 8 pins per port: 0x0601 is
 * pin 49.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "qemu/timer.h"
#include "ui/input.h"
#include "hw/arm/s5l8930x.h"

OBJECT_DECLARE_SIMPLE_TYPE(S5L8930XGPIOState, S5L8930X_GPIO)

#define GPIO_PINS    288
#define GPIO_BLOCKS  (GPIO_PINS / 32)

struct S5L8930XGPIOState {
    SysBusDevice parent_obj;
    MemoryRegion mr;
    qemu_irq irq;
    uint32_t cfg[GPIO_PINS];
    uint8_t ext[GPIO_PINS];         /* level driven from outside, if any */
    uint8_t driven[GPIO_PINS];      /* 1 = ext is authoritative */
    uint32_t enable[GPIO_BLOCKS];
    uint32_t status[GPIO_BLOCKS];
    qemu_irq out[GPIO_PINS];        /* output level of each pin */
    QEMUTimer *replay;              /* button press that woke the phone */
    int replay_pin;
    int replay_step;
};

static bool gpio_debug;

static int gpio_level(S5L8930XGPIOState *s, int pin)
{
    return s->driven[pin] ? s->ext[pin] : (s->cfg[pin] & 1);
}

static void gpio_update(S5L8930XGPIOState *s)
{
    int b, any = 0;

    for (b = 0; b < GPIO_BLOCKS; b++) {
        any |= !!(s->status[b] & s->enable[b]);
    }
    qemu_set_irq(s->irq, any);
}

/* Latch level-sensitive interrupts that are currently asserted. */
static void gpio_check_level(S5L8930XGPIOState *s, int pin)
{
    int mode = s->cfg[pin] & 0xe, lvl = gpio_level(s, pin);

    /*
     * Only pins with something attached (the buttons) interrupt. Others,
     * like the PMU's interrupt line on pin 13, have no device behind them
     * yet, and would otherwise sit asserted forever.
     */
    if (!s->driven[pin]) {
        return;
    }
    if ((mode == 0x4 && lvl) || (mode == 0x6 && !lvl)) {
        s->status[pin / 32] |= 1u << (pin % 32);
    }
}

static void gpio_set_input(S5L8930XGPIOState *s, int pin, int lvl)
{
    int old = gpio_level(s, pin), mode = s->cfg[pin] & 0xe;

    s->driven[pin] = 1;
    s->ext[pin] = lvl;
    if (unlikely(gpio_debug)) {
        qemu_log("gpio: pin %d input %d -> %d (cfg %#x, enable %#x)\n", pin, old,
                 lvl, s->cfg[pin], s->enable[pin / 32]);
    }
    if (old != lvl) {
        if ((mode == 0x8 && lvl) || (mode == 0xa && !lvl) || mode == 0xc) {
            s->status[pin / 32] |= 1u << (pin % 32);
        }
    }
    gpio_check_level(s, pin);
    gpio_update(s);
}

static uint64_t gpio_read(void *opaque, hwaddr off, unsigned size)
{
    S5L8930XGPIOState *s = opaque;

    if (off < GPIO_PINS * 4) {
        int pin = off / 4;
        return (s->cfg[pin] & ~1u) | gpio_level(s, pin);
    }
    if (off >= 0x840 && off < 0x840 + GPIO_BLOCKS * 4) {
        return s->enable[(off - 0x840) / 4];
    }
    if (off >= 0x880 && off < 0x880 + GPIO_BLOCKS * 4) {
        return s->status[(off - 0x880) / 4];
    }
    if (off == 0xc00) {
        uint32_t v = 0;
        int b;
        for (b = 0; b < GPIO_BLOCKS; b++) {
            if (s->status[b] & s->enable[b]) {
                v |= 1u << b;
            }
        }
        return v;
    }
    return 0;
}

static void gpio_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    S5L8930XGPIOState *s = opaque;

    if (off < GPIO_PINS * 4) {
        int pin = off / 4;
        uint32_t old = s->cfg[pin];
        if (unlikely(gpio_debug)) {
            qemu_log("gpio: pin %d cfg %#x -> %#x\n", pin, old, (unsigned)val);
        }
        s->cfg[pin] = val;
        /*
         * Output lines: bit 1 enables the driver, bit 0 is the level. A pin
         * that isn't driven reads as pulled up (the touch controller's reset
         * is released by turning its pin back into an input).
         */
        {
            int was = (old & 2) ? (old & 1) : 1, now = (val & 2) ? (val & 1) : 1;
            if (was != now) {
                qemu_set_irq(s->out[pin], now);
            }
        }
        gpio_check_level(s, pin);
    } else if (off >= 0x800 && off < 0x800 + GPIO_BLOCKS * 4) {
        s->enable[(off - 0x800) / 4] &= ~val;
    } else if (off >= 0x840 && off < 0x840 + GPIO_BLOCKS * 4) {
        int b = (off - 0x840) / 4, k;
        s->enable[b] |= val;
        for (k = 0; k < 32; k++) {
            if (val & (1u << k)) {
                gpio_check_level(s, b * 32 + k);
            }
        }
    } else if (off >= 0x880 && off < 0x880 + GPIO_BLOCKS * 4) {
        int b = (off - 0x880) / 4, k;
        s->status[b] &= ~val;
        for (k = 0; k < 32; k++) {         /* level interrupts re-latch */
            if (val & (1u << k)) {
                gpio_check_level(s, b * 32 + k);
            }
        }
    }
    gpio_update(s);
}

static const MemoryRegionOps gpio_ops = {
    .read = gpio_read, .write = gpio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4, .valid.max_access_size = 4,
};

/* Buttons: active low. */
enum { BTN_HOME = 0, BTN_HOLD = 1, BTN_VOLUP = 2, BTN_VOLDOWN = 3, BTN_RING = 4 };

static void gpio_key_event(DeviceState *dev, QemuConsole *src, InputEvent *evt)
{
    S5L8930XGPIOState *s = S5L8930X_GPIO(dev);
    InputKeyEvent *key = evt->u.key.data;
    int qcode = qemu_input_key_value_to_qcode(key->key), pin;

    switch (qcode) {
    case Q_KEY_CODE_H: case Q_KEY_CODE_HOME: pin = BTN_HOME; break;
    case Q_KEY_CODE_P: case Q_KEY_CODE_END:  pin = BTN_HOLD; break;
    case Q_KEY_CODE_EQUAL: case Q_KEY_CODE_KP_ADD:      pin = BTN_VOLUP; break;
    case Q_KEY_CODE_MINUS: case Q_KEY_CODE_KP_SUBTRACT: pin = BTN_VOLDOWN; break;
    case Q_KEY_CODE_R:                      /* not a button: turn the window */
        if (key->down) {
            s5l8930x_rotate();
        }
        return;
    case Q_KEY_CODE_M:
        if (key->down) {                    /* a switch: toggle */
            gpio_set_input(s, BTN_RING, !gpio_level(s, BTN_RING));
        }
        return;
    default:
        return;
    }
    /*
     * Home or Hold wakes the phone from standby (through the PMU on
     * hardware). A Hold wake turns the display on by itself; for Home,
     * SpringBoard waits for the button event, which the kernel only sees
     * once it has resumed: replay that press a moment later.
     */
    if (key->down && pin == BTN_HOLD && s5l8930x_button_wake(true)) {
        s->replay_pin = pin;
        s->replay_step = 2;         /* swallow the release, no replay */
        timer_mod(s->replay, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1000);
        return;
    }
    if (key->down && pin == BTN_HOME && s5l8930x_button_wake(false)) {
        s->replay_pin = pin;
        s->replay_step = 0;
        timer_mod(s->replay, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1000);
        return;
    }
    if (timer_pending(s->replay) && pin == s->replay_pin) {
        return;                     /* its release is part of the replay */
    }
    gpio_set_input(s, pin, !key->down);
}

static void gpio_replay(void *opaque)
{
    S5L8930XGPIOState *s = opaque;

    if (s->replay_step == 2) {
        return;
    }
    gpio_set_input(s, s->replay_pin, s->replay_step);   /* 0 = pressed */
    if (s->replay_step++ == 0) {
        timer_mod(s->replay, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 150);
    }
}

static const QemuInputHandler gpio_key_handler = {
    .name  = "iPhone buttons",
    .mask  = INPUT_EVENT_MASK_KEY,
    .event = gpio_key_event,
};

static void gpio_reset(DeviceState *dev)
{
    S5L8930XGPIOState *s = S5L8930X_GPIO(dev);
    int p;

    memset(s->cfg, 0, sizeof(s->cfg));
    memset(s->driven, 0, sizeof(s->driven));
    memset(s->enable, 0, sizeof(s->enable));
    memset(s->status, 0, sizeof(s->status));
    for (p = BTN_HOME; p <= BTN_RING; p++) {    /* buttons released */
        s->driven[p] = 1;
        s->ext[p] = 1;
    }
    s->ext[BTN_RING] = 0;       /* ring/silent switch: low = ring (sounds on) */
}

/* Inputs from attached devices ("gpio-in" line n = pin n). */
static void gpio_in(void *opaque, int pin, int level)
{
    gpio_set_input(opaque, pin, !!level);
}

static void gpio_realize(DeviceState *dev, Error **errp)
{
    gpio_debug = getenv("GPIO_DEBUG") != NULL;
    qemu_input_handler_register(dev, &gpio_key_handler);
    S5L8930X_GPIO(dev)->replay = timer_new_ms(QEMU_CLOCK_VIRTUAL, gpio_replay,
                                              dev);
}

static void gpio_init(Object *obj)
{
    S5L8930XGPIOState *s = S5L8930X_GPIO(obj);

    memory_region_init_io(&s->mr, obj, &gpio_ops, s, "gpio", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mr);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_in(DEVICE(obj), gpio_in, GPIO_PINS);
    qdev_init_gpio_out(DEVICE(obj), s->out, GPIO_PINS);
}

static void gpio_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = gpio_realize;
    device_class_set_legacy_reset(dc, gpio_reset);
}

static const TypeInfo gpio_info = {
    .name = TYPE_S5L8930X_GPIO,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(S5L8930XGPIOState),
    .instance_init = gpio_init,
    .class_init = gpio_class_init,
};

static void gpio_register_types(void)
{
    type_register_static(&gpio_info);
}

type_init(gpio_register_types)
