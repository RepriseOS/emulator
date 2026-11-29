/*
 * S5L8702 USB PHY control, 0x3C400000 (USB_PHY_BASE).
 *
 *   +0x00  OPHYPWR   power-down bits (Rockbox s5l87xx.h)
 *   +0x04  OPHYCLK   reference clock select
 *   +0x08  ORSTCON   PHY and link resets
 *   +0x18  tuning; Apple writes 0, 0x400 or 0x600 (0x080a6d24)
 *   +0x28  bit 0: session valid, with GOTGCTL BSESVLD the firmware's test
 *          for a USB host on the cable (0x080fcb7c, 0x08364b98)
 *   +0x30, +0x40, +0x44, +0x100  tuning fields set by 0x08087580/0x08364b4c
 *
 * Every offset is plain storage except +0x28 bit 0, which follows VBUS.
 *
 * OPHYPWR/OPHYCLK/ORSTCON offsets based on Rockbox's
 * firmware/export/s5l87xx.h by Marcoen Hirschberg and Bart van Adrichem,
 * GPL-2.0-or-later.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_IPOD_CLASSIC_USB_PHY_H
#define HW_ARM_IPOD_CLASSIC_USB_PHY_H

#include "qemu/osdep.h"
#include "hw/sysbus.h"
#include "qom/object.h"

#define TYPE_IPOD_CLASSIC_USB_PHY "s5l8702.usb-phy"
OBJECT_DECLARE_SIMPLE_TYPE(IPodClassicUSBPHYState, IPOD_CLASSIC_USB_PHY)

#define S5L8702_USB_PHY_MEM_SIZE    0x100000
#define S5L8702_USB_PHY_REGS_SIZE   0x200
#define S5L8702_USB_PHY_STATUS      0x28

struct IPodClassicUSBPHYState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t reg[S5L8702_USB_PHY_REGS_SIZE / 4];
    bool vbus;
};

#endif
