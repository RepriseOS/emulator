/*
 * S5L8702 USB OTG core, 0x38400000 (OTGBASE): a Synopsys DesignWare
 * USB 2.0 OTG controller run in device mode, plus a host link over a chardev
 * so a program on the host side can plug in, enumerate and talk to it.
 *
 * Register offsets are the DWC2 ones (Rockbox usb-designware.h); which of
 * them matter, and how, comes from Apple's 2.0.5 driver at
 * 0x080fc2f0..0x080fd980 and its interrupt handler 0x08076854 (VIC 19). See
 * ipod_classic_usb_otg.c for the behaviour and the host protocol.
 *
 * Register offsets based on Rockbox's firmware/export/usb-designware.h by
 * Michael Sparmann, Marcin Bukat and Cástor Muñoz, GPL-2.0-or-later.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_IPOD_CLASSIC_USB_OTG_H
#define HW_ARM_IPOD_CLASSIC_USB_OTG_H

#include "qemu/osdep.h"
#include "hw/sysbus.h"
#include "chardev/char-fe.h"
#include "qom/object.h"

#define TYPE_IPOD_CLASSIC_USB_OTG "s5l8702.usb-otg"
OBJECT_DECLARE_SIMPLE_TYPE(IPodClassicUSBOTGState, IPOD_CLASSIC_USB_OTG)

#define S5L8702_OTG_MEM_SIZE    0x100000
#define S5L8702_OTG_REGS_SIZE   0x1000
#define S5L8702_OTG_EPS         16      /* register slots; the core has 9 */

/* Core registers. */
#define OTG_GOTGCTL     0x000
#define OTG_GOTGINT     0x004
#define OTG_GAHBCFG     0x008
#define OTG_GUSBCFG     0x00c
#define OTG_GRSTCTL     0x010
#define OTG_GINTSTS     0x014
#define OTG_GINTMSK     0x018
#define OTG_GRXFSIZ     0x024
#define OTG_GNPTXFSIZ   0x028
#define OTG_GSNPSID     0x040
#define OTG_GHWCFG1     0x044
#define OTG_GHWCFG2     0x048
#define OTG_GHWCFG3     0x04c
#define OTG_GHWCFG4     0x050
#define OTG_DIEPTXF(n)  (0x100 + 4 * (n))   /* n >= 1; 0x100 is HPTXFSIZ */
#define OTG_HPRT        0x440

/* Device registers. */
#define OTG_DCFG        0x800
#define OTG_DCTL        0x804
#define OTG_DSTS        0x808
#define OTG_DIEPMSK     0x810
#define OTG_DOEPMSK     0x814
#define OTG_DAINT       0x818
#define OTG_DAINTMSK    0x81c
#define OTG_DIEPCTL(n)  (0x900 + 0x20 * (n))
#define OTG_DIEPINT(n)  (0x908 + 0x20 * (n))
#define OTG_DIEPTSIZ(n) (0x910 + 0x20 * (n))
#define OTG_DIEPDMA(n)  (0x914 + 0x20 * (n))
#define OTG_DTXFSTS(n)  (0x918 + 0x20 * (n))
#define OTG_DOEPCTL(n)  (0xb00 + 0x20 * (n))
#define OTG_DOEPINT(n)  (0xb08 + 0x20 * (n))
#define OTG_DOEPTSIZ(n) (0xb10 + 0x20 * (n))
#define OTG_DOEPDMA(n)  (0xb14 + 0x20 * (n))
#define OTG_PCGCCTL     0xe00

struct IPodClassicUSBOTGState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    CharBackend chr;

    /* Plain storage for every register; the special ones are below. */
    uint32_t reg[S5L8702_OTG_REGS_SIZE / 4];
    uint32_t gintsts;       /* latched GINTSTS bits, write 1 to clear */

    bool vbus;              /* VBUS from the PMU */
    bool attached;          /* a host is on the cable (host link) */

    /* A SETUP held until the firmware enables EP0 OUT. */
    bool setup_pending;
    uint8_t setup[8];

    /* When the firmware last enabled an endpoint, IN and OUT. Not migrated. */
    int64_t armed_ns[2][S5L8702_OTG_EPS];

    /* Host link framing. */
    uint8_t rx[4 + 4096];
    uint32_t rx_len;
};

#endif
