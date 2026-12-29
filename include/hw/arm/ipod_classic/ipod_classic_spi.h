/*
 * S5L8702 SPI master. Port 0 holds the boot flash.
 *
 * See hw/arm/ipod_classic/ipod_classic_spi.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_IPOD_CLASSIC_SPI_H
#define HW_ARM_IPOD_CLASSIC_SPI_H

#include "hw/ssi/ssi.h"
#include "hw/sysbus.h"
#include "qemu/fifo8.h"
#include "qom/object.h"

#define TYPE_IPOD_CLASSIC_SPI "s5l8702.spi"
OBJECT_DECLARE_SIMPLE_TYPE(IPodClassicSPIState, IPOD_CLASSIC_SPI)

#define S5L8702_SPI_MEM_SIZE    0x1000

#define S5L8702_SPI_CTRL        0x00    /* bit 0 run, bit 1 reads 1 at rest */
#define S5L8702_SPI_SETUP       0x04    /* bit 0 clocks without TXDATA */
#define S5L8702_SPI_STATUS      0x08    /* FIFO levels, see below */
#define S5L8702_SPI_PIN         0x0c
#define S5L8702_SPI_TXDATA      0x10
#define S5L8702_SPI_RXDATA      0x20
#define S5L8702_SPI_CLKDIV      0x30
#define S5L8702_SPI_RXLIMIT     0x34    /* bytes to receive */

#define S5L8702_SPI_CTRL_RUN    (1u << 0)
#define S5L8702_SPI_CTRL_IDLE   (1u << 1)
#define S5L8702_SPI_CTRL_FLUSH  (3u << 2)
#define S5L8702_SPI_SETUP_AUTO  (1u << 0)
#define S5L8702_SPI_STATUS_RX_SHIFT 9

#define S5L8702_SPI_FIFO        16
#define S5L8702_SPI_REGS        (0x40 / 4)

struct IPodClassicSPIState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    SSIBus *bus;

    uint32_t reg[S5L8702_SPI_REGS];
    Fifo8 rx;
};

#endif
