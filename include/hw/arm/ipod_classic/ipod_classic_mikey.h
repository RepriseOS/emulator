/*
 * "Mikey", the headphone jack's microphone and remote controller, I2C0 slave
 * 0x39.
 *
 * It supplies the microphone contact, identifies an Apple headset by the chirp
 * it sends, and reports the remote's three buttons. 2.0.5 reads one register
 * per transfer and writes [register, value] (0x08364da0, 0x08364dfc); its
 * MikeyTask at 0x08389f50 waits for the interrupt on EIC GPIO 0x76, active
 * low. Without a headset the chip does not acknowledge its address.
 *
 * Registers as 2.0.5 and Rockbox use them:
 *
 *   0  mode. Bits 0-2 are the microphone bias: 5 resets, 6 and 7 supply it.
 *   1  bits 0-3 set the level at which the contact's load counts in register 4
 *      bit 2: 12 at first, 10 to look for a microphone (0x08079718)
 *   3  interrupt mask, 1 = masked
 *   4  status: bit 0 the contact is shorted (centre button held, or plain
 *      headphones), bit 2 it is loaded (the same, or a microphone at level 10),
 *      bits 5-7 the headset's identification
 *   5  volume edges: 0x04 up pressed, 0x08 up released, 0x01 down pressed,
 *      0x02 down released
 *   6  events: 0x01 centre pressed, 0x02 centre released, 0x08 identified,
 *      0x20 an edge in register 5
 *
 * That reading registers 5 and 6 clears them, and the 60 ms before the
 * identification, are assumptions.
 *
 * Register meanings partly from Rockbox's
 * firmware/target/arm/s5l8702/ipod6g/mikey-6g.c by Hemant Kumar,
 * GPL-2.0-or-later.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_IPOD_CLASSIC_MIKEY_H
#define HW_ARM_IPOD_CLASSIC_MIKEY_H

#include "hw/i2c/i2c.h"
#include "qom/object.h"

#define TYPE_IPOD_CLASSIC_MIKEY "ipod-classic-mikey"
OBJECT_DECLARE_SIMPLE_TYPE(IPodClassicMikeyState, IPOD_CLASSIC_MIKEY)

#define S5L8702_MIKEY_I2C_ADDR  0x39

#define MIKEY_REG_MODE          0
#define MIKEY_MODE_BIAS_MASK    0x07
#define MIKEY_MODE_BIAS_RESET   5
#define MIKEY_REG_LEVEL         1
#define MIKEY_LEVEL_MASK        0x0f
#define MIKEY_LEVEL_MICROPHONE  10
#define MIKEY_REG_INTMASK       3
#define MIKEY_REG_STATUS        4
#define MIKEY_STATUS_CENTER     0x05
#define MIKEY_STATUS_LOAD       0x04
#define MIKEY_STATUS_ID_REMOTE  (2 << 5)    /* a headset with a remote */
#define MIKEY_REG_VOLUME        5
#define MIKEY_VOLUME_DOWN       0x01        /* << 1 for the release */
#define MIKEY_VOLUME_UP         0x04
#define MIKEY_REG_EVENT         6
#define MIKEY_EVENT_CENTER      0x01        /* << 1 for the release */
#define MIKEY_EVENT_ID          0x08
#define MIKEY_EVENT_VOLUME      0x20
#define MIKEY_NUM_REGS          8

typedef enum {
    MIKEY_BUTTON_NONE,
    MIKEY_BUTTON_CENTER,
    MIKEY_BUTTON_UP,
    MIKEY_BUTTON_DOWN,
} IPodClassicMikeyButton;

struct IPodClassicMikeyState {
    I2CSlave parent_obj;

    qemu_irq irq;
    QEMUTimer *id_timer;

    bool present;
    bool addr_pending;
    uint8_t addr;
    uint8_t button;             /* IPodClassicMikeyButton */
    uint8_t reg[MIKEY_NUM_REGS];
};

/* A headset with a microphone and a remote goes in or out. */
void ipod_classic_mikey_set_headset(IPodClassicMikeyState *s, bool present);
/* Which of the remote's buttons is held down now. */
void ipod_classic_mikey_set_button(IPodClassicMikeyState *s,
                                   IPodClassicMikeyButton button);

#endif
