/*
 * S5L8702 SDCI, 0x38B00000: the SD/MMC controller, and the CE-ATA drive of the
 * thick 2007 iPod classic behind it.
 *
 * CE-ATA is an ATA drive on an MMC bus. The card answers the usual MMC
 * commands until it is selected. After that three commands carry ATA:
 *
 *   CMD39 (FAST_IO)               read or write one byte of the task file
 *   CMD60 (RW_MULTIPLE_REGISTER)  read or write the task file as a block;
 *                                 writing the command register runs it
 *   CMD61 (RW_MULTIPLE_BLOCK)     move the data of the ATA command
 *
 * The task file is 16 bytes: the high-order halves first, then the registers.
 *
 *   0x1 features  0x2 count  0x3 LBA low  0x4 LBA mid  0x5 LBA high  (high)
 *   0x6 device control: bit 1 nIEN, bit 2 SRST
 *   0x9 features/error  0xa count  0xb LBA low  0xc LBA mid  0xd LBA high
 *   0xe device  0xf command/status
 *
 * The drive reports the end of an ATA command with a completion signal on the
 * command line, which the controller turns into interrupt bit 1. Firmware
 * 2.0.5 waits for it after every CMD61 (handler 0x08360c04) and sends CMD61
 * with a count of 0 after commands without data (0x080d0d68). Rockbox polls
 * the status after those and sends no CMD61.
 *
 * Which controller the disk is on is a board strap, GPIO pin 89; see
 * ipod_classic_gpio.h.
 *
 * Based on Rockbox's firmware/export/s5l87xx.h by Marcoen Hirschberg and Bart
 * van Adrichem; firmware/target/arm/s5l8702/ipod6g/storage_ata-6g.c by Dave
 * Chapman, Michael Sparmann (CE-ATA) and Solomon Peachy; and
 * firmware/target/arm/s5l8702/ipod6g/mmcdefs-target.h from emCORE by TheSeven.
 * All are GPL-2.0-or-later.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_IPOD_CLASSIC_SDCI_H
#define HW_ARM_IPOD_CLASSIC_SDCI_H

#include "qemu/osdep.h"
#include "hw/sysbus.h"
#include "hw/ide/internal.h"
#include "qom/object.h"
#include "qemu/timer.h"
#include "hw/arm/ipod_classic/ipod_classic_disk_timing.h"

#define TYPE_IPOD_CLASSIC_SDCI "s5l8702.sdci"
OBJECT_DECLARE_SIMPLE_TYPE(IPodClassicSDCIState, IPOD_CLASSIC_SDCI)

#define S5L8702_SDCI_MEM_SIZE    0x100

#define S5L8702_SDCI_CTRL        0x00
#define S5L8702_SDCI_DCTRL       0x04
#define S5L8702_SDCI_CMD         0x08
#define S5L8702_SDCI_ARGU        0x0c
#define S5L8702_SDCI_STATE       0x10   /* 0 while both lines are idle */
#define S5L8702_SDCI_STAC        0x14   /* write 1 to clear bits of DSTA */
#define S5L8702_SDCI_DSTA        0x18
#define S5L8702_SDCI_FSTA        0x1c
#define S5L8702_SDCI_RESP0       0x20
#define S5L8702_SDCI_RESP3       0x2c
#define S5L8702_SDCI_CLKDIV      0x30
#define S5L8702_SDCI_CSR         0x34
#define S5L8702_SDCI_IRQ         0x38   /* sources, write 1 to clear */
#define S5L8702_SDCI_IRQMASK     0x3c
#define S5L8702_SDCI_DATA        0x40
#define S5L8702_SDCI_DMAADDR     0x44
#define S5L8702_SDCI_DMASIZE     0x48   /* bytes per block */
#define S5L8702_SDCI_DMACOUNT    0x4c   /* blocks */
#define S5L8702_SDCI_RESET       0x6c

#define S5L8702_SDCI_DCTRL_TX    (1u << 4)

#define S5L8702_SDCI_CMD_NUM(x)      ((x) & 0x3f)
#define S5L8702_SDCI_CMD_RES_TYPE(x) (((x) >> 16) & 7)
#define S5L8702_SDCI_CMD_START       (1u << 31)

#define S5L8702_SDCI_DSTA_CMDRDY     (1u << 0)
#define S5L8702_SDCI_DSTA_CMDEND     (1u << 2)
#define S5L8702_SDCI_DSTA_RESEND     (1u << 4)
#define S5L8702_SDCI_DSTA_DATEND     (1u << 6)
#define S5L8702_SDCI_DSTA_DAT_CRCEND (1u << 7)
#define S5L8702_SDCI_DSTA_CRC_STAEND (1u << 8)
#define S5L8702_SDCI_DSTA_RESTOUTE   (1u << 15)  /* no response */
#define S5L8702_SDCI_DSTA_WR_CRC_OK  (1u << 20)

#define S5L8702_SDCI_FSTA_RX_EMPTY   (1u << 0)
#define S5L8702_SDCI_FSTA_TX_EMPTY   (1u << 2)

#define S5L8702_SDCI_IRQ_DAT_DONE    (1u << 0)
#define S5L8702_SDCI_IRQ_IOCARD      (1u << 1)   /* CE-ATA completion */

/* Card states, as CMD13 reports them in bits 9 to 12. */
enum {
    MMC_STATE_IDLE,
    MMC_STATE_READY,
    MMC_STATE_IDENT,
    MMC_STATE_STBY,
    MMC_STATE_TRAN,
};

#define CEATA_TASKFILE_SIZE  16
#define CEATA_REG_CONTROL    0x6
#define CEATA_REG_ERROR      0x9
#define CEATA_REG_LBA_MID    0xc
#define CEATA_REG_LBA_HIGH   0xd
#define CEATA_REG_DEVICE     0xe
#define CEATA_REG_COMMAND    0xf

#define CEATA_CONTROL_NIEN   (1u << 1)
#define CEATA_CONTROL_SRST   (1u << 2)

struct IPodClassicSDCIState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    IDEBus bus;
    IDEDMA dma;
    qemu_irq irq;

    uint32_t reg[S5L8702_SDCI_MEM_SIZE / 4];

    /* The card. */
    unsigned card_state;
    uint16_t rca;
    int64_t ready_at;             /* CMD1 answers "busy" until then */

    /* The drive. */
    uint8_t taskfile[CEATA_TASKFILE_SIZE];
    uint8_t ata_cmd;
    bool core_done;               /* the IDE core has finished or has data */

    /* A CMD60 write: the registers the FIFO has yet to deliver. */
    unsigned fifo_addr;
    unsigned fifo_left;

    /* CMD61. */
    bool xfer;                    /* sent, completion pending */
    bool xfer_write;
    BlockCompletionFunc *dma_cb;
    uint32_t dma_cur;
    uint32_t dma_left;

    /* Disk timing: status reads BSY and the completion waits while held. */
    IPodClassicDiskTiming timing;
    QEMUTimer *hold_timer;
    int64_t hold_until;
    bool held;
};

void ipod_classic_sdci_init_drive(DeviceState *dev, DriveInfo *hd);

#endif
