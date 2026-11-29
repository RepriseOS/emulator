/*
 * S5L8702 USB PHY control. See include/hw/arm/ipod_classic/ipod_classic_usb_phy.h
 * for the register map.
 *
 * Apple's driver powers the PHY up and down around every session
 * (0x08364bdc, 0x08364ba8) and reads one status bit back: +0x28 bit 0, which
 * has to be set alongside the OTG core's BSESVLD for the firmware to believe
 * a cable is in. It follows VBUS here, from the same PMU line that drives the
 * OTG core. Everything else reads back what was written.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "migration/vmstate.h"
#include "hw/arm/ipod_classic/ipod_classic_usb_phy.h"

static uint64_t ipod_classic_usb_phy_read(void *opaque, hwaddr offset,
                                          unsigned size)
{
    IPodClassicUSBPHYState *s = opaque;

    if (offset >= S5L8702_USB_PHY_REGS_SIZE) {
        qemu_log_mask(LOG_UNIMP, "%s: read  (size %d, offset 0x%05"
                      HWADDR_PRIx ")\n", TYPE_IPOD_CLASSIC_USB_PHY, size,
                      offset);
        return 0;
    }
    if (offset == S5L8702_USB_PHY_STATUS) {
        return (s->reg[offset / 4] & ~1u) | s->vbus;
    }
    return s->reg[offset / 4];
}

static void ipod_classic_usb_phy_write(void *opaque, hwaddr offset,
                                       uint64_t value, unsigned size)
{
    IPodClassicUSBPHYState *s = opaque;

    if (offset >= S5L8702_USB_PHY_REGS_SIZE) {
        qemu_log_mask(LOG_UNIMP, "%s: write (size %d, offset 0x%05"
                      HWADDR_PRIx ", value 0x%08" PRIx64 ")\n",
                      TYPE_IPOD_CLASSIC_USB_PHY, size, offset, value);
        return;
    }
    s->reg[offset / 4] = value;
}

static const MemoryRegionOps ipod_classic_usb_phy_ops = {
    .read = ipod_classic_usb_phy_read,
    .write = ipod_classic_usb_phy_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void ipod_classic_usb_phy_set_vbus(void *opaque, int n, int level)
{
    IPodClassicUSBPHYState *s = opaque;

    s->vbus = level != 0;
}

static void ipod_classic_usb_phy_reset(DeviceState *dev)
{
    IPodClassicUSBPHYState *s = IPOD_CLASSIC_USB_PHY(dev);

    memset(s->reg, 0, sizeof(s->reg));
}

static void ipod_classic_usb_phy_init(Object *obj)
{
    IPodClassicUSBPHYState *s = IPOD_CLASSIC_USB_PHY(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &ipod_classic_usb_phy_ops, s,
                          TYPE_IPOD_CLASSIC_USB_PHY, S5L8702_USB_PHY_MEM_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    qdev_init_gpio_in_named(DEVICE(obj), ipod_classic_usb_phy_set_vbus,
                            "vbus", 1);
}

static const VMStateDescription vmstate_ipod_classic_usb_phy = {
    .name = TYPE_IPOD_CLASSIC_USB_PHY,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (VMStateField[]) {
        VMSTATE_UINT32_ARRAY(reg, IPodClassicUSBPHYState,
                             S5L8702_USB_PHY_REGS_SIZE / 4),
        VMSTATE_BOOL(vbus, IPodClassicUSBPHYState),
        VMSTATE_END_OF_LIST()
    }
};

static void ipod_classic_usb_phy_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->reset = ipod_classic_usb_phy_reset;
    dc->vmsd = &vmstate_ipod_classic_usb_phy;
    dc->desc = "S5L8702 USB PHY control";
}

static const TypeInfo ipod_classic_usb_phy_info = {
    .name          = TYPE_IPOD_CLASSIC_USB_PHY,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(IPodClassicUSBPHYState),
    .instance_init = ipod_classic_usb_phy_init,
    .class_init    = ipod_classic_usb_phy_class_init,
};

static void ipod_classic_usb_phy_register_types(void)
{
    type_register_static(&ipod_classic_usb_phy_info);
}

type_init(ipod_classic_usb_phy_register_types)
