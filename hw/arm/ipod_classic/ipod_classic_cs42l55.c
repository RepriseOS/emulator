/*
 * Cirrus Logic CS42L55 audio codec, I2C0 slave 0x4A.
 *
 * See include/hw/arm/ipod_classic/ipod_classic_cs42l55.h for the address and
 * protocol, and ipod_classic_i2s.c for the audio path.
 *
 * The chip is a register-pointer I2C device, exactly like the PMU next to it on
 * the same bus: a write starts with the register number and the pointer
 * advances after every byte; a read carries on from wherever the pointer was
 * left. That is what makes the firmware's read-modify-write of a codec register
 * (read reg, change some bits, write it back) come out right. While this slave
 * did not exist the retailOS's writes to 0x4A were NACKed and every cscodec_read
 * returned bus garbage.
 *
 * Based on Rockbox's firmware/export/cs42l55.h and
 * firmware/target/arm/s5l8702/ipod6g/cscodec-6g.c by Michael Sparmann.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "hw/arm/ipod_classic/ipod_classic_audioin.h"
#include "hw/arm/ipod_classic/ipod_classic_cs42l55.h"

/*
 * THE VOLUME. One codec per machine, so the gain the I2S model asks for lives
 * at file scope like the rest of the audio path's shared state.
 *
 * AUDIOGAIN adjusts how it is applied, because a faithful headphone level is
 * not always what a desk wants: the factory default is -32 dB.
 *     AUDIOGAIN=<dB>   make-up gain added to the codec's setting
 *     AUDIOGAIN=line   ignore the codec: the fixed level of the dock line-out,
 *                      which is what this model played before it had a volume
 * Whatever the sum, it is capped at unity -- there is no headroom above full
 * scale to amplify into.
 */
static uint32_t cs42l55_gain_q15[2] = { 32768, 32768 };

static void cs42l55_update_gain(IPodClassicCS42L55State *s)
{
    static int mode = -1;       /* 0 = follow the codec, 1 = line level */
    static double makeup;

    if (mode < 0) {
        const char *e = getenv("AUDIOGAIN");

        mode = e && !strcmp(e, "line");
        makeup = (e && !mode) ? atof(e) : 0.0;
    }
    for (int ch = 0; ch < 2; ch++) {
        uint8_t r = s->reg[CS42L55_REG_HPACTL + ch];
        int db = r & CS42L55_HPCTL_VOL_MASK;
        double g;

        if (mode) {
            cs42l55_gain_q15[ch] = 32768;
            continue;
        }
        if (db & 0x40) {
            db -= 0x80;                 /* seven-bit two's complement */
        }
        db = MAX(-60, MIN(12, db));
        g = (r & CS42L55_HPCTL_MUTE) ? 0.0
                                     : pow(10.0, MIN(0.0, db + makeup) / 20.0);
        cs42l55_gain_q15[ch] = (uint32_t)(g * 32768.0 + 0.5);
    }
}

uint32_t ipod_classic_cs42l55_hp_gain_q15(int ch)
{
    return cs42l55_gain_q15[ch & 1];
}

/*
 * THE CAPTURE PATH, worked out from the registers whenever one is written, so
 * that a frame costs a multiplication.
 */
static struct {
    int input[2];           /* IPOD_CLASSIC_AUDIOIN_* */
    double adc_gain[2];     /* 0 while the channel is off or muted */
    double mix_gain[2];     /* 0 while the ADC mixer is muted */
    bool monitor;
    void (*changed)(void *opaque);
    void *opaque;
} cs42l55_in;

/* A `bits` wide two's complement field. */
static int cs42l55_signed(uint8_t value, int bits)
{
    return sextract32(value, 0, bits);
}

static void cs42l55_update_capture(IPodClassicCS42L55State *s)
{
    const uint8_t *r = s->reg;
    bool monitor = false;

    for (int ch = 0; ch < 2; ch++) {
        uint8_t mux = r[CS42L55_REG_PGAACTL + ch];
        uint8_t pga = r[CS42L55_REG_PGAACTL +
            (r[CS42L55_REG_ADCCTL] & CS42L55_ADCCTL_PGA_GROUP ? 0 : ch)];
        uint8_t att = r[CS42L55_REG_ADCAATT +
            (r[CS42L55_REG_ADCCTL] & CS42L55_ADCCTL_ADC_GROUP ? 0 : ch)];
        uint8_t mix = r[CS42L55_REG_AMIXACTL + ch];
        bool on = !(r[CS42L55_REG_PWRCTL1] &
                    (CS42L55_PWRCTL1_PDN_CODEC |
                     CS42L55_PWRCTL1_PDN_ADCA << ch)) &&
                  !(r[CS42L55_REG_ADCCTL] & CS42L55_ADCCTL_MUTEA << ch);
        double db = cs42l55_signed(pga, CS42L55_PGACTL_VOL_BITS) * 0.5 +
                    (mux & CS42L55_PGACTL_BOOST ? 20.0 : 0.0) +
                    cs42l55_signed(att, 8);

        cs42l55_in.input[ch] = mux & CS42L55_PGACTL_AIN2 ?
            IPOD_CLASSIC_AUDIOIN_HEADSET : IPOD_CLASSIC_AUDIOIN_LINE;
        cs42l55_in.adc_gain[ch] = on ? pow(10.0, db / 20.0) : 0.0;
        cs42l55_in.mix_gain[ch] =
            on && !(mix & CS42L55_AMIXCTL_MUTE) &&
            !(r[CS42L55_REG_PLAYCTL] & CS42L55_PLAYCTL_PDN_DSP) ?
            pow(10.0, cs42l55_signed(mix, CS42L55_AMIXCTL_VOL_BITS) / 40.0) :
            0.0;
        monitor |= cs42l55_in.mix_gain[ch] > 0.0;
    }
    if (monitor != cs42l55_in.monitor) {
        cs42l55_in.monitor = monitor;
        if (cs42l55_in.changed) {
            cs42l55_in.changed(cs42l55_in.opaque);
        }
    }
}

void ipod_classic_cs42l55_adc_frame(uint32_t rate, int16_t out[2])
{
    double in[2][2];

    out[0] = out[1] = 0;
    if (cs42l55_in.adc_gain[0] == 0.0 && cs42l55_in.adc_gain[1] == 0.0) {
        return;
    }
    ipod_classic_audioin_frame(cs42l55_in.input[0], rate, in[0]);
    if (cs42l55_in.input[1] == cs42l55_in.input[0]) {
        in[1][1] = in[0][1];
    } else {
        ipod_classic_audioin_frame(cs42l55_in.input[1], rate, in[1]);
    }
    for (int ch = 0; ch < 2; ch++) {
        double v = in[ch][ch] * cs42l55_in.adc_gain[ch] * 32768.0;

        out[ch] = lrint(MAX(-32768.0, MIN(32767.0, v)));
    }
}

bool ipod_classic_cs42l55_monitor_on(void)
{
    return cs42l55_in.monitor;
}

void ipod_classic_cs42l55_monitor_frame(uint32_t rate, int32_t out[2])
{
    int16_t adc[2];

    ipod_classic_cs42l55_adc_frame(rate, adc);
    for (int ch = 0; ch < 2; ch++) {
        out[ch] = lrint(adc[ch] * cs42l55_in.mix_gain[ch]);
    }
}

void ipod_classic_cs42l55_set_monitor_notify(void (*changed)(void *opaque),
                                             void *opaque)
{
    cs42l55_in.changed = changed;
    cs42l55_in.opaque = opaque;
}

static int ipod_classic_cs42l55_event(I2CSlave *i2c, enum i2c_event event)
{
    IPodClassicCS42L55State *s = IPOD_CLASSIC_CS42L55(i2c);

    switch (event) {
    case I2C_START_SEND:
        /* The next byte is the register number, not data. */
        s->addr_pending = true;
        break;
    case I2C_START_RECV:
    case I2C_FINISH:
    case I2C_NACK:
        break;
    default:
        break;
    }
    return 0;
}

static uint8_t ipod_classic_cs42l55_recv(I2CSlave *i2c)
{
    IPodClassicCS42L55State *s = IPOD_CLASSIC_CS42L55(i2c);
    uint8_t val = s->reg[s->addr & (S5L8702_CS42L55_NUM_REGS - 1)];

    if (s->incr) {
        s->addr++;
    }
    return val;
}

static int ipod_classic_cs42l55_send(I2CSlave *i2c, uint8_t data)
{
    IPodClassicCS42L55State *s = IPOD_CLASSIC_CS42L55(i2c);

    if (s->addr_pending) {
        /*
         * The register-address byte. Bit 7 is not part of the address: it
         * says whether the pointer moves on after each byte. The firmware
         * sets it for the two-register writes (0x9a then both headphone
         * gains) and leaves it clear for single ones.
         */
        s->addr = data & ~CS42L55_MAP_INCR;
        s->incr = data & CS42L55_MAP_INCR;
        s->addr_pending = false;
    } else {
        /*
         * CODECTRACE=1: every register write. The volume the listener hears
         * is set here, not in the PCM, so this is how to see what the
         * firmware does with it.
         */
        static int trace = -1;
        if (trace < 0) {
            trace = getenv("CODECTRACE") != NULL;
        }
        if (trace) {
            fprintf(stderr, "CODEC wr reg 0x%02x = 0x%02x\n",
                    s->addr & (S5L8702_CS42L55_NUM_REGS - 1), data);
        }
        s->reg[s->addr & (S5L8702_CS42L55_NUM_REGS - 1)] = data;
        if (s->incr) {
            s->addr++;
        }
        cs42l55_update_gain(s);
        cs42l55_update_capture(s);
    }
    return 0;
}

static void ipod_classic_cs42l55_reset(DeviceState *dev)
{
    IPodClassicCS42L55State *s = IPOD_CLASSIC_CS42L55(dev);

    memset(s->reg, 0, sizeof(s->reg));
    s->addr = 0;
    s->addr_pending = false;
    s->incr = false;
    /*
     * The ADC mixer starts muted: the firmware leaves the codec alone until
     * it plays something, and nothing may reach the headphones before that.
     */
    s->reg[CS42L55_REG_AMIXACTL] = CS42L55_AMIXCTL_MUTE;
    s->reg[CS42L55_REG_AMIXACTL + 1] = CS42L55_AMIXCTL_MUTE;
    cs42l55_update_gain(s);
    cs42l55_update_capture(s);
    s->reg[CS42L55_REG_CHIPVERSION] = S5L8702_CS42L55_CHIP_ID;
}

static int cs42l55_post_load(void *opaque, int version_id)
{
    cs42l55_update_gain(opaque);
    cs42l55_update_capture(opaque);
    return 0;
}

static const VMStateDescription vmstate_ipod_classic_cs42l55 = {
    .name = TYPE_IPOD_CLASSIC_CS42L55,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = cs42l55_post_load,
    .fields = (VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, IPodClassicCS42L55State),
        VMSTATE_UINT8_ARRAY(reg, IPodClassicCS42L55State,
                            S5L8702_CS42L55_NUM_REGS),
        VMSTATE_UINT8(addr, IPodClassicCS42L55State),
        VMSTATE_BOOL(addr_pending, IPodClassicCS42L55State),
        VMSTATE_END_OF_LIST()
    },
};

static void ipod_classic_cs42l55_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    dc->desc = "Cirrus Logic CS42L55 audio codec";
    dc->reset = ipod_classic_cs42l55_reset;
    dc->vmsd = &vmstate_ipod_classic_cs42l55;
    k->event = ipod_classic_cs42l55_event;
    k->recv = ipod_classic_cs42l55_recv;
    k->send = ipod_classic_cs42l55_send;
}

static const TypeInfo ipod_classic_cs42l55_info = {
    .name          = TYPE_IPOD_CLASSIC_CS42L55,
    .parent        = TYPE_I2C_SLAVE,
    .instance_size = sizeof(IPodClassicCS42L55State),
    .class_init    = ipod_classic_cs42l55_class_init,
};

static void ipod_classic_cs42l55_register_types(void)
{
    type_register_static(&ipod_classic_cs42l55_info);
}

type_init(ipod_classic_cs42l55_register_types)
