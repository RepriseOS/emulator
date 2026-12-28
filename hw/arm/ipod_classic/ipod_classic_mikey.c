/*
 * The headphone jack's microphone and remote controller, "Mikey".
 *
 * See include/hw/arm/ipod_classic/ipod_classic_mikey.h for the registers and
 * their source, and docs/ipod/radio-and-microphones.md. The microphone's sound
 * is the machine's headset-mic property: it goes to the codec, not
 * through this chip.
 *
 * MIKEYTRACE=1 prints every register access.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/irq.h"
#include "hw/qdev-core.h"
#include "migration/vmstate.h"
#include "hw/arm/ipod_classic/ipod_classic_mikey.h"

/* From the bias coming on to the headset having identified itself. */
#define MIKEY_ID_NS     (60 * 1000 * 1000LL)

static bool mikey_trace_on(void)
{
    static int on = -1;

    if (on < 0) {
        on = getenv("MIKEYTRACE") != NULL;
    }
    return on;
}

static void mikey_update(IPodClassicMikeyState *s)
{
    uint8_t pending = s->reg[MIKEY_REG_EVENT] & ~s->reg[MIKEY_REG_INTMASK];

    qemu_set_irq(s->irq, !(s->present && pending));
}

static void mikey_event(IPodClassicMikeyState *s, uint8_t event)
{
    s->reg[MIKEY_REG_EVENT] |= event;
    mikey_update(s);
}

static void mikey_clear(IPodClassicMikeyState *s)
{
    timer_del(s->id_timer);
    memset(s->reg, 0, sizeof(s->reg));
    s->addr = 0;
    s->addr_pending = false;
    s->button = MIKEY_BUTTON_NONE;
    mikey_update(s);
}

static void mikey_identified(void *opaque)
{
    IPodClassicMikeyState *s = opaque;

    s->reg[MIKEY_REG_STATUS] |= MIKEY_STATUS_ID_REMOTE;
    mikey_event(s, MIKEY_EVENT_ID);
}

void ipod_classic_mikey_set_headset(IPodClassicMikeyState *s, bool present)
{
    if (present != s->present) {
        s->present = present;
        mikey_clear(s);
    }
}

void ipod_classic_mikey_set_button(IPodClassicMikeyState *s,
                                   IPodClassicMikeyButton button)
{
    static const uint8_t edge[] = {
        [MIKEY_BUTTON_UP] = MIKEY_VOLUME_UP,
        [MIKEY_BUTTON_DOWN] = MIKEY_VOLUME_DOWN,
    };
    uint8_t events = 0;

    if (!s->present || button == s->button) {
        return;
    }
    /* The old button's release, then the new one's press. */
    for (int press = 0; press < 2; press++) {
        IPodClassicMikeyButton b = press ? button : s->button;

        if (b == MIKEY_BUTTON_CENTER) {
            s->reg[MIKEY_REG_STATUS] =
                (s->reg[MIKEY_REG_STATUS] & ~MIKEY_STATUS_CENTER) |
                (press ? MIKEY_STATUS_CENTER : 0);
            events |= MIKEY_EVENT_CENTER << !press;
        } else if (b != MIKEY_BUTTON_NONE) {
            s->reg[MIKEY_REG_VOLUME] |= edge[b] << !press;
            events |= MIKEY_EVENT_VOLUME;
        }
    }
    s->button = button;
    mikey_event(s, events);
}

static void mikey_write(IPodClassicMikeyState *s, uint8_t reg, uint8_t value)
{
    int bias = value & MIKEY_MODE_BIAS_MASK;

    s->reg[reg] = value;
    if (reg != MIKEY_REG_MODE) {
        return;
    }
    if (value == MIKEY_MODE_BIAS_RESET) {
        timer_del(s->id_timer);
        s->reg[MIKEY_REG_STATUS] &= MIKEY_STATUS_CENTER;
        s->reg[MIKEY_REG_VOLUME] = 0;
        s->reg[MIKEY_REG_EVENT] = 0;
    } else if (bias > MIKEY_MODE_BIAS_RESET &&
               !(s->reg[MIKEY_REG_STATUS] & MIKEY_STATUS_ID_REMOTE) &&
               !timer_pending(s->id_timer)) {
        timer_mod(s->id_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + MIKEY_ID_NS);
    }
}

static int ipod_classic_mikey_event(I2CSlave *i2c, enum i2c_event event)
{
    IPodClassicMikeyState *s = IPOD_CLASSIC_MIKEY(i2c);

    if (event == I2C_START_SEND) {
        s->addr_pending = true;
    }
    /* Not acknowledged with the jack empty. */
    return (event == I2C_START_SEND || event == I2C_START_RECV) && !s->present;
}

static uint8_t ipod_classic_mikey_recv(I2CSlave *i2c)
{
    IPodClassicMikeyState *s = IPOD_CLASSIC_MIKEY(i2c);
    uint8_t reg = s->addr % MIKEY_NUM_REGS;
    uint8_t value = s->reg[reg];

    if (reg == MIKEY_REG_STATUS &&
        (s->reg[MIKEY_REG_LEVEL] & MIKEY_LEVEL_MASK) == MIKEY_LEVEL_MICROPHONE) {
        value |= MIKEY_STATUS_LOAD;
    }
    if (mikey_trace_on()) {
        fprintf(stderr, "MIKEY rd %u -> 0x%02x\n", reg, value);
    }
    if (reg == MIKEY_REG_EVENT || reg == MIKEY_REG_VOLUME) {
        s->reg[reg] = 0;
        mikey_update(s);
    }
    return value;
}

static int ipod_classic_mikey_send(I2CSlave *i2c, uint8_t data)
{
    IPodClassicMikeyState *s = IPOD_CLASSIC_MIKEY(i2c);

    if (s->addr_pending) {
        s->addr = data;
        s->addr_pending = false;
        return 0;
    }
    if (mikey_trace_on()) {
        fprintf(stderr, "MIKEY wr %u = 0x%02x\n", s->addr % MIKEY_NUM_REGS,
                data);
    }
    mikey_write(s, s->addr % MIKEY_NUM_REGS, data);
    mikey_update(s);
    return 0;
}

/* The headset stays plugged in over a reset of the iPod. */
static void ipod_classic_mikey_reset(DeviceState *dev)
{
    mikey_clear(IPOD_CLASSIC_MIKEY(dev));
}

static void ipod_classic_mikey_realize(DeviceState *dev, Error **errp)
{
    IPodClassicMikeyState *s = IPOD_CLASSIC_MIKEY(dev);

    qdev_init_gpio_out_named(dev, &s->irq, "irq", 1);
    s->id_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, mikey_identified, s);
}

static const VMStateDescription vmstate_ipod_classic_mikey = {
    .name = TYPE_IPOD_CLASSIC_MIKEY,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, IPodClassicMikeyState),
        VMSTATE_TIMER_PTR(id_timer, IPodClassicMikeyState),
        VMSTATE_BOOL(present, IPodClassicMikeyState),
        VMSTATE_BOOL(addr_pending, IPodClassicMikeyState),
        VMSTATE_UINT8(addr, IPodClassicMikeyState),
        VMSTATE_UINT8(button, IPodClassicMikeyState),
        VMSTATE_UINT8_ARRAY(reg, IPodClassicMikeyState, MIKEY_NUM_REGS),
        VMSTATE_END_OF_LIST()
    },
};

static void ipod_classic_mikey_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    dc->desc = "iPod classic headset controller";
    dc->realize = ipod_classic_mikey_realize;
    dc->reset = ipod_classic_mikey_reset;
    dc->vmsd = &vmstate_ipod_classic_mikey;
    k->event = ipod_classic_mikey_event;
    k->recv = ipod_classic_mikey_recv;
    k->send = ipod_classic_mikey_send;
}

static const TypeInfo ipod_classic_mikey_info = {
    .name          = TYPE_IPOD_CLASSIC_MIKEY,
    .parent        = TYPE_I2C_SLAVE,
    .instance_size = sizeof(IPodClassicMikeyState),
    .class_init    = ipod_classic_mikey_class_init,
};

static void ipod_classic_mikey_register_types(void)
{
    type_register_static(&ipod_classic_mikey_info);
}

type_init(ipod_classic_mikey_register_types)
