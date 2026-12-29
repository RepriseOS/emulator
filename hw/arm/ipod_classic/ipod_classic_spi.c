/*
 * S5L8702 SPI master.
 *
 * A byte written to TXDATA goes out at once, so the transmit FIFO is always
 * empty. The byte that comes back is kept while RXLIMIT asks for more. With
 * SETUP bit 0 the controller clocks RXLIMIT bytes in by itself.
 *
 * Users:
 *
 *   Apple's boot loader 2.0.5, module Spi: stops with CTRL = 0 and waits for
 *   bit 1, starts with CTRL = 1 and waits for bit 1 to clear. It sets RXLIMIT
 *   to 1 before a byte it wants to read and to 0 otherwise. It takes the
 *   levels of the two FIFOs from bits 4-7 and 8-11 of STATUS.
 *
 *   Rockbox, spi-s5l8702.c: tests 0x1f0 and 0x3e00, which puts the receive
 *   level at bit 9. A level in that place satisfies Apple's test as well.
 *
 * The chip select is a GPIO, not part of this block. Transfers take no time.
 * DMA and interrupts are not modelled; neither loader uses them here.
 *
 * Based on Rockbox's firmware/target/arm/s5l8702/spi-s5l8702.c by Michael
 * Sparmann and firmware/export/s5l87xx.h by Marcoen Hirschberg and Bart van
 * Adrichem.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "migration/vmstate.h"
#include "hw/arm/ipod_classic/ipod_classic_spi.h"

/* Clock one byte out and keep the answer if the guest still wants bytes. */
static void spi_transfer(IPodClassicSPIState *s, uint8_t out)
{
    uint32_t *limit = &s->reg[S5L8702_SPI_RXLIMIT / 4];
    uint8_t in = ssi_transfer(s->bus, out);

    if (*limit && !fifo8_is_full(&s->rx)) {
        fifo8_push(&s->rx, in);
        (*limit)--;
    }
}

static void spi_auto_receive(IPodClassicSPIState *s)
{
    while ((s->reg[S5L8702_SPI_CTRL / 4] & S5L8702_SPI_CTRL_RUN) &&
           (s->reg[S5L8702_SPI_SETUP / 4] & S5L8702_SPI_SETUP_AUTO) &&
           s->reg[S5L8702_SPI_RXLIMIT / 4] && !fifo8_is_full(&s->rx)) {
        spi_transfer(s, 0xff);
    }
}

static uint64_t ipod_classic_spi_read(void *opaque, hwaddr offset,
                                      unsigned size)
{
    IPodClassicSPIState *s = opaque;
    uint32_t value;

    switch (offset) {
    case S5L8702_SPI_CTRL:
        value = s->reg[S5L8702_SPI_CTRL / 4];
        return value & S5L8702_SPI_CTRL_RUN ? value :
               value | S5L8702_SPI_CTRL_IDLE;
    case S5L8702_SPI_STATUS:
        return fifo8_num_used(&s->rx) << S5L8702_SPI_STATUS_RX_SHIFT;
    case S5L8702_SPI_RXDATA:
        if (fifo8_is_empty(&s->rx)) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "s5l8702.spi: read from an empty FIFO\n");
            return 0;
        }
        value = fifo8_pop(&s->rx);
        spi_auto_receive(s);
        return value;
    default:
        if (offset / 4 < S5L8702_SPI_REGS) {
            return s->reg[offset / 4];
        }
        qemu_log_mask(LOG_UNIMP, "s5l8702.spi: read of +0x%" HWADDR_PRIx "\n",
                      offset);
        return 0;
    }
}

static void ipod_classic_spi_write(void *opaque, hwaddr offset,
                                   uint64_t value, unsigned size)
{
    IPodClassicSPIState *s = opaque;

    switch (offset) {
    case S5L8702_SPI_CTRL:
        if (value & S5L8702_SPI_CTRL_FLUSH) {
            fifo8_reset(&s->rx);
        }
        s->reg[S5L8702_SPI_CTRL / 4] = value & S5L8702_SPI_CTRL_RUN;
        break;
    case S5L8702_SPI_STATUS:
        /* Rockbox clears pending events here. None are modelled. */
        break;
    case S5L8702_SPI_TXDATA:
        spi_transfer(s, value);
        break;
    default:
        if (offset / 4 >= S5L8702_SPI_REGS) {
            qemu_log_mask(LOG_UNIMP, "s5l8702.spi: write of 0x%" PRIx64
                          " to +0x%" HWADDR_PRIx "\n", value, offset);
            return;
        }
        s->reg[offset / 4] = value;
        break;
    }
    spi_auto_receive(s);
}

static const MemoryRegionOps ipod_classic_spi_ops = {
    .read = ipod_classic_spi_read,
    .write = ipod_classic_spi_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void ipod_classic_spi_reset(DeviceState *dev)
{
    IPodClassicSPIState *s = IPOD_CLASSIC_SPI(dev);

    memset(s->reg, 0, sizeof(s->reg));
    fifo8_reset(&s->rx);
}

static void ipod_classic_spi_realize(DeviceState *dev, Error **errp)
{
    IPodClassicSPIState *s = IPOD_CLASSIC_SPI(dev);

    memory_region_init_io(&s->iomem, OBJECT(s), &ipod_classic_spi_ops, s,
                          TYPE_IPOD_CLASSIC_SPI, S5L8702_SPI_MEM_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
    s->bus = ssi_create_bus(dev, "spi");
    fifo8_create(&s->rx, S5L8702_SPI_FIFO);
}

static const VMStateDescription vmstate_ipod_classic_spi = {
    .name = TYPE_IPOD_CLASSIC_SPI,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (VMStateField[]) {
        VMSTATE_UINT32_ARRAY(reg, IPodClassicSPIState, S5L8702_SPI_REGS),
        VMSTATE_FIFO8(rx, IPodClassicSPIState),
        VMSTATE_END_OF_LIST()
    },
};

static void ipod_classic_spi_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "S5L8702 SPI master";
    dc->realize = ipod_classic_spi_realize;
    dc->reset = ipod_classic_spi_reset;
    dc->vmsd = &vmstate_ipod_classic_spi;
    dc->user_creatable = false;
}

static const TypeInfo ipod_classic_spi_info = {
    .name          = TYPE_IPOD_CLASSIC_SPI,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(IPodClassicSPIState),
    .class_init    = ipod_classic_spi_class_init,
};

static void ipod_classic_spi_register_types(void)
{
    type_register_static(&ipod_classic_spi_info);
}

type_init(ipod_classic_spi_register_types)
