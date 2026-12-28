/*
 * S5L8702 SDCI with a CE-ATA drive.
 *
 * The MMC side answers what the two known drivers send, firmware 2.0.5 and
 * Rockbox. ATA commands go through QEMU's IDE core, as in ipod_classic_ata.c,
 * and the data moves through the controller's own DMA. Without a -drive on
 * this controller no card answers and every command times out.
 *
 * See include/hw/arm/ipod_classic/ipod_classic_sdci.h for the protocol.
 *
 * SDCITRACE=1 prints every MMC command and every ATA command on stderr.
 *
 * Based on Rockbox's firmware/export/s5l87xx.h by Marcoen Hirschberg and Bart
 * van Adrichem; firmware/target/arm/s5l8702/ipod6g/storage_ata-6g.c by Dave
 * Chapman, Michael Sparmann (CE-ATA) and Solomon Peachy; and
 * firmware/target/arm/s5l8702/ipod6g/mmcdefs-target.h from emCORE by TheSeven.
 * All are GPL-2.0-or-later.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "qemu/timer.h"
#include "qemu/module.h"
#include "exec/address-spaces.h"
#include "sysemu/dma.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "sysemu/blockdev.h"
#include "hw/arm/ipod_classic/ipod_classic_sdci.h"
#include "hw/arm/ipod_classic/ipod_classic_hle_audio.h"

/* The voltages the drivers ask for in CMD1, 2.7 to 3.6 V. */
#define MMC_OCR_VOLTAGES     0x00ff8000
#define MMC_OCR_POWERED_UP   (1u << 31)
#define MMC_STATUS_READY     (1u << 8)

/*
 * Both drivers select an 8-bit bus with high-speed timing (CMD6). ASSUMED:
 * 52 MHz, the limit of that mode. The clock divider is without a model.
 */
#define CEATA_BUS_KBPS       52000

/*
 * IDENTIFY word 106 is the log2 of the sector size on CE-ATA. These drives
 * use 4 KB (Rockbox commit 9644bb5d9d). LBAs and counts are in 512 bytes.
 */
#define CEATA_LOG2_SECTOR    12
#define CEATA_SECTOR_BLOCKS  ((1u << CEATA_LOG2_SECTOR) / BDRV_SECTOR_SIZE)

/* The IDE core has no such command and aborts it. */
#define ATA_CMD_UNASSIGNED   0xff

static bool sdci_trace(void)
{
    static int on = -1;

    if (on < 0) {
        on = getenv("SDCITRACE") != NULL;
    }
    return on;
}

static IDEState *sdci_drive(IPodClassicSDCIState *s)
{
    return &s->bus.ifs[0];
}

static void sdci_update_irq(IPodClassicSDCIState *s)
{
    qemu_set_irq(s->irq, (s->reg[S5L8702_SDCI_IRQ / 4] &
                          s->reg[S5L8702_SDCI_IRQMASK / 4]) != 0);
}

static void sdci_raise(IPodClassicSDCIState *s, uint32_t dsta, uint32_t irq)
{
    s->reg[S5L8702_SDCI_DSTA / 4] |= dsta;
    s->reg[S5L8702_SDCI_IRQ / 4] |= irq;
    sdci_update_irq(s);
}

/* ---- the drive ---------------------------------------------------------- */

static void sdci_cancel(IPodClassicSDCIState *s)
{
    timer_del(s->hold_timer);
    s->held = false;
    s->xfer = false;
    s->fifo_left = 0;
    ide_bus_reset(&s->bus);
    /* The reset ends a command in flight, which raises the core's interrupt. */
    s->core_done = false;
}

/* The task file after a reset carries the CE-ATA signature. */
static void sdci_drive_reset(IPodClassicSDCIState *s)
{
    sdci_cancel(s);
    memset(s->taskfile, 0, sizeof(s->taskfile));
    s->taskfile[CEATA_REG_LBA_MID] = 0xce;
    s->taskfile[CEATA_REG_LBA_HIGH] = 0xaa;
}

/* The data of IDENTIFY and SMART: one block, through the core's PIO port. */
static void sdci_copy_pio(IPodClassicSDCIState *s)
{
    IDEState *is = sdci_drive(s);

    if (s->ata_cmd != WIN_IDENTIFY && s->ata_cmd != WIN_SMART) {
        return;
    }
    for (unsigned word = 0; word < BDRV_SECTOR_SIZE / 2 && s->dma_left >= 2 &&
                            (is->status & DRQ_STAT); word++) {
        /* The port hands out the next two bytes in the drive's order. */
        uint16_t data = cpu_to_le16(ide_data_readw(&s->bus, 0));

        if (s->ata_cmd == WIN_IDENTIFY && word == 106) {
            data = cpu_to_le16(CEATA_LOG2_SECTOR);
        }
        address_space_write(&address_space_memory, s->dma_cur,
                            MEMTXATTRS_UNSPECIFIED, &data, sizeof(data));
        s->dma_cur += 2;
        s->dma_left -= 2;
    }
}

/*
 * The completion needs three things in any order: the ATA command finished,
 * the driver sent CMD61, and the modelled busy time passed.
 */
static void sdci_check_done(IPodClassicSDCIState *s)
{
    uint32_t dsta = 0, irq = 0;

    if (!s->xfer || !s->core_done || s->held) {
        return;
    }
    s->xfer = false;
    if (s->reg[S5L8702_SDCI_DMACOUNT / 4] &&
        !(sdci_drive(s)->status & ERR_STAT)) {
        dsta = S5L8702_SDCI_DSTA_DATEND | S5L8702_SDCI_DSTA_DAT_CRCEND;
        if (s->xfer_write) {
            dsta |= S5L8702_SDCI_DSTA_CRC_STAEND | S5L8702_SDCI_DSTA_WR_CRC_OK;
        }
        irq = S5L8702_SDCI_IRQ_DAT_DONE;
    }
    if (!(s->taskfile[CEATA_REG_CONTROL] & CEATA_CONTROL_NIEN)) {
        irq |= S5L8702_SDCI_IRQ_IOCARD;
    }
    sdci_raise(s, dsta, irq);
}

static void sdci_ide_irq(void *opaque, int n, int level)
{
    IPodClassicSDCIState *s = opaque;

    if (level) {
        s->core_done = true;
        sdci_check_done(s);
    }
}

static void sdci_hold_expired(void *opaque)
{
    IPodClassicSDCIState *s = opaque;

    ipod_classic_disk_timing_woke(&s->timing, s->hold_until,
                                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    s->held = false;
    sdci_check_done(s);
}

/*
 * Commands that move their data through the PIO port. CE-ATA drivers use the
 * DMA EXT commands; the drive here aborts these.
 */
static bool sdci_is_pio_transfer(uint8_t cmd)
{
    switch (cmd) {
    case WIN_READ:
    case WIN_READ_ONCE:
    case WIN_READ_EXT:
    case WIN_MULTREAD:
    case WIN_MULTREAD_EXT:
    case WIN_WRITE:
    case WIN_WRITE_ONCE:
    case WIN_WRITE_EXT:
    case WIN_WRITE_VERIFY:
    case WIN_MULTWRITE:
    case WIN_MULTWRITE_EXT:
        return true;
    default:
        return false;
    }
}

/* The driver wrote the command register. */
static void sdci_run_ata(IPodClassicSDCIState *s)
{
    IDEState *is = sdci_drive(s);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t start = MAX(now, s->ready_at);
    const uint8_t *tf = s->taskfile;
    int64_t lba, busy;
    uint32_t count;
    bool ignored;

    if (s->held || (is->status & (BUSY_STAT | DRQ_STAT))) {
        qemu_log_mask(LOG_GUEST_ERROR, "s5l8702.sdci: ATA command 0x%02x while "
                      "0x%02x runs\n", tf[CEATA_REG_COMMAND], s->ata_cmd);
        return;
    }
    s->ata_cmd = tf[CEATA_REG_COMMAND];
    s->xfer = false;
    s->core_done = false;
    s->held = s->timing.enabled;

    /* The core takes the high-order half as the earlier of two writes. */
    for (unsigned port = 1; port <= 5; port++) {
        ide_ioport_write(&s->bus, port, tf[port]);
        ide_ioport_write(&s->bus, port, tf[port + 8]);
    }
    /* One drive, LBA only. Rockbox leaves the device register at 0. */
    ide_ioport_write(&s->bus, 6,
                     (tf[CEATA_REG_DEVICE] & ~ATA_DEV_SELECT) | ATA_DEV_LBA);
    if (sdci_is_pio_transfer(s->ata_cmd)) {
        qemu_log_mask(LOG_UNIMP, "s5l8702.sdci: ATA command 0x%02x aborted, "
                      "PIO transfers have no model\n", s->ata_cmd);
        ide_ioport_write(&s->bus, 7, ATA_CMD_UNASSIGNED);
    } else {
        ide_ioport_write(&s->bus, 7, s->ata_cmd);
    }

    lba = ide_get_sector(is);
    count = is->nsector;
    ignored = is->status & ERR_STAT;
    if ((s->ata_cmd == WIN_READDMA_EXT || s->ata_cmd == WIN_WRITEDMA_EXT) &&
        (lba % CEATA_SECTOR_BLOCKS || count % CEATA_SECTOR_BLOCKS)) {
        qemu_log_mask(LOG_GUEST_ERROR, "s5l8702.sdci: transfer of %u at %"
                      PRId64 " is not a multiple of the drive's sectors\n",
                      count, lba);
    }

    busy = ipod_classic_disk_timing_command(&s->timing,
                                            ignored ? 0 : s->ata_cmd,
                                            tf[CEATA_REG_ERROR], tf[0xa],
                                            lba, count, is->nb_sectors, start);
    if (sdci_trace()) {
        fprintf(stderr, "SDCI ATA cmd=0x%02x lba=%" PRId64 " n=%u busy=%"
                PRId64 "us status=0x%02x\n", s->ata_cmd, lba, count,
                busy / 1000, is->status);
    }
    if (!s->held) {
        return;
    }
    if (ipod_classic_disk_timing_hold(&s->timing, now, start, busy,
                                      &s->hold_until)) {
        timer_mod(s->hold_timer, s->hold_until);
    } else {
        s->held = false;
        sdci_check_done(s);
    }
}

static uint8_t sdci_taskfile_read(IPodClassicSDCIState *s, unsigned addr)
{
    switch (addr) {
    case CEATA_REG_ERROR:
        return sdci_drive(s)->error;
    case CEATA_REG_COMMAND:
        return s->held ? BUSY_STAT : sdci_drive(s)->status;
    default:
        return addr < CEATA_TASKFILE_SIZE ? s->taskfile[addr] : 0;
    }
}

static void sdci_taskfile_write(IPodClassicSDCIState *s, unsigned addr,
                                uint8_t value)
{
    uint8_t old;

    if (addr >= CEATA_TASKFILE_SIZE) {
        qemu_log_mask(LOG_UNIMP, "s5l8702.sdci: write of 0x%02x to card "
                      "register 0x%02x\n", value, addr);
        return;
    }
    old = s->taskfile[addr];
    s->taskfile[addr] = value;
    if (addr == CEATA_REG_CONTROL && (value & ~old & CEATA_CONTROL_SRST)) {
        sdci_drive_reset(s);
        s->taskfile[CEATA_REG_CONTROL] = value;
    } else if (addr == CEATA_REG_COMMAND) {
        sdci_run_ata(s);
    }
}

/* ---- DMA ---------------------------------------------------------------- */

static void sdci_dma_start(const IDEDMA *dma, IDEState *is,
                           BlockCompletionFunc *cb)
{
    IPodClassicSDCIState *s = container_of(dma, IPodClassicSDCIState, dma);

    /* The buffer address comes with CMD61. */
    s->dma_cb = cb;
}

static int32_t sdci_dma_prepare_buf(const IDEDMA *dma, int32_t limit)
{
    IPodClassicSDCIState *s = container_of(dma, IPodClassicSDCIState, dma);
    IDEState *is = sdci_drive(s);
    uint32_t len = MIN((uint32_t)limit, s->dma_left);

    qemu_sglist_init(&is->sg, DEVICE(s), 1, &address_space_memory);
    if (len) {
        qemu_sglist_add(&is->sg, s->dma_cur, len);
        s->dma_cur += len;
        s->dma_left -= len;
        /* Tells the audio decoder which file is being played. */
        if (ipod_classic_hle_audio_enabled() && !s->xfer_write) {
            int64_t sector = ide_get_sector(is);

            if (sector >= 0) {
                ipod_classic_hle_audio_note_disk_read((uint64_t)sector *
                                                      BDRV_SECTOR_SIZE, len);
            }
        }
    }
    if (len < limit) {
        qemu_log_mask(LOG_GUEST_ERROR, "s5l8702.sdci: CMD61 moves less than "
                      "ATA command 0x%02x\n", s->ata_cmd);
    }
    return is->sg.size;
}

static int sdci_dma_rw_buf(const IDEDMA *dma, bool is_write)
{
    return 0;
}

static void sdci_dma_set_inactive(const IDEDMA *dma, bool more)
{
    container_of(dma, IPodClassicSDCIState, dma)->dma_cb = NULL;
}

static void sdci_dma_reset(const IDEDMA *dma)
{
    IPodClassicSDCIState *s = container_of(dma, IPodClassicSDCIState, dma);

    s->dma_cb = NULL;
    s->dma_cur = 0;
    s->dma_left = 0;
}

static const IDEDMAOps sdci_dma_ops = {
    .start_dma    = sdci_dma_start,
    .prepare_buf  = sdci_dma_prepare_buf,
    .rw_buf       = sdci_dma_rw_buf,
    .set_inactive = sdci_dma_set_inactive,
    .reset        = sdci_dma_reset,
};

static void sdci_dma_go(IPodClassicSDCIState *s)
{
    BlockCompletionFunc *cb = s->dma_cb;

    if (cb) {
        s->dma_cb = NULL;
        cb(sdci_drive(s), 0);
    }
}

/* ---- MMC commands ------------------------------------------------------- */

static void sdci_cmd60(IPodClassicSDCIState *s, uint32_t arg)
{
    unsigned addr = (arg >> 16) & 0xff;
    unsigned len = arg & 0xff;

    if (arg & (1u << 31)) {
        s->fifo_addr = addr;
        s->fifo_left = len;
        return;
    }
    for (unsigned i = 0; i < len; i++) {
        uint8_t value = sdci_taskfile_read(s, addr + i);

        address_space_write(&address_space_memory,
                            s->reg[S5L8702_SDCI_DMAADDR / 4] + i,
                            MEMTXATTRS_UNSPECIFIED, &value, 1);
    }
    sdci_raise(s, S5L8702_SDCI_DSTA_DATEND | S5L8702_SDCI_DSTA_DAT_CRCEND,
               S5L8702_SDCI_IRQ_DAT_DONE);
}

static void sdci_fifo_write(IPodClassicSDCIState *s, uint32_t value)
{
    if (!s->fifo_left) {
        qemu_log_mask(LOG_UNIMP, "s5l8702.sdci: FIFO write of 0x%08x outside "
                      "CMD60\n", value);
        return;
    }
    for (int i = 0; i < 4 && s->fifo_left; i++) {
        s->fifo_left--;
        sdci_taskfile_write(s, s->fifo_addr++, value >> (i * 8));
    }
    if (!s->fifo_left) {
        sdci_raise(s, S5L8702_SDCI_DSTA_DATEND | S5L8702_SDCI_DSTA_DAT_CRCEND |
                   S5L8702_SDCI_DSTA_CRC_STAEND | S5L8702_SDCI_DSTA_WR_CRC_OK,
                   S5L8702_SDCI_IRQ_DAT_DONE);
    }
}

static void sdci_cmd61(IPodClassicSDCIState *s, uint32_t arg)
{
    s->xfer = true;
    s->xfer_write = arg & (1u << 31);
    s->dma_cur = s->reg[S5L8702_SDCI_DMAADDR / 4];
    s->dma_left = MIN((uint64_t)s->reg[S5L8702_SDCI_DMASIZE / 4] *
                      s->reg[S5L8702_SDCI_DMACOUNT / 4], UINT32_MAX);
    if (!s->xfer_write) {
        if (s->dma_cb) {
            sdci_dma_go(s);
        } else if (s->dma_left) {
            sdci_copy_pio(s);
        }
    }
    sdci_check_done(s);
}

/* Returns false when no card answers. */
static bool sdci_card_command(IPodClassicSDCIState *s, unsigned num,
                              uint32_t arg, uint32_t *resp)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    bool addressed = (arg >> 16) == s->rca;

    if (!sdci_drive(s)->blk) {
        return false;
    }
    /* R1, the card status with the state the command found. */
    *resp = MMC_STATUS_READY | s->card_state << 9;

    switch (num) {
    case 0:     /* GO_IDLE_STATE */
        sdci_drive_reset(s);
        s->card_state = MMC_STATE_IDLE;
        s->rca = 1;
        s->ready_at = MAX(s->ready_at, now +
                          ipod_classic_disk_timing_reset_drive(&s->timing,
                                                               now));
        return true;
    case 1:     /* SEND_OP_COND */
        if (s->card_state > MMC_STATE_READY) {
            return false;
        }
        *resp = MMC_OCR_VOLTAGES;
        if (now >= s->ready_at) {
            *resp |= MMC_OCR_POWERED_UP;
            s->card_state = MMC_STATE_READY;
        }
        return true;
    case 2:     /* ALL_SEND_CID; both drivers ignore the CID, it reads 0 */
        if (s->card_state != MMC_STATE_READY) {
            return false;
        }
        *resp = 0;
        s->card_state = MMC_STATE_IDENT;
        return true;
    case 3:     /* SET_RELATIVE_ADDR */
        if (s->card_state != MMC_STATE_IDENT) {
            return false;
        }
        s->rca = arg >> 16;
        s->card_state = MMC_STATE_STBY;
        return true;
    case 7:     /* SELECT_CARD */
        if (s->card_state < MMC_STATE_STBY) {
            return false;
        }
        s->card_state = addressed ? MMC_STATE_TRAN : MMC_STATE_STBY;
        return addressed;
    case 13:    /* SEND_STATUS */
        return s->card_state >= MMC_STATE_STBY && addressed;
    default:
        break;
    }

    if (s->card_state != MMC_STATE_TRAN) {
        return false;
    }
    switch (num) {
    case 6:     /* SWITCH: bus width and speed, accepted */
        return true;
    case 12:    /* STOP_TRANSMISSION */
        sdci_cancel(s);
        return true;
    case 39:    /* FAST_IO, R4: address and register in the upper bytes */
        if (!addressed) {
            return false;
        }
        if (arg & (1u << 15)) {
            sdci_taskfile_write(s, (arg >> 8) & 0x7f, arg);
        }
        *resp = (arg & 0xffff7f00) | (1u << 15) |
                sdci_taskfile_read(s, (arg >> 8) & 0x7f);
        return true;
    case 60:
        sdci_cmd60(s, arg);
        return true;
    case 61:
        sdci_cmd61(s, arg);
        return true;
    default:
        qemu_log_mask(LOG_UNIMP, "s5l8702.sdci: CMD%u, argument 0x%08x\n",
                      num, arg);
        return false;
    }
}

static void sdci_command(IPodClassicSDCIState *s, uint32_t cmd)
{
    unsigned num = S5L8702_SDCI_CMD_NUM(cmd);
    uint32_t arg = s->reg[S5L8702_SDCI_ARGU / 4];
    uint32_t dsta = S5L8702_SDCI_DSTA_CMDEND;
    uint32_t resp = 0;
    bool answered = sdci_card_command(s, num, arg, &resp);

    if (S5L8702_SDCI_CMD_RES_TYPE(cmd)) {
        if (answered) {
            memset(&s->reg[S5L8702_SDCI_RESP0 / 4], 0, 16);
            s->reg[S5L8702_SDCI_RESP0 / 4] = resp;
            dsta |= S5L8702_SDCI_DSTA_RESEND;
        } else {
            /*
             * Both drivers wait for RESEND before they look at the timeout
             * bit. Assumed: the controller sets both, so they fail at once.
             */
            dsta |= S5L8702_SDCI_DSTA_RESEND | S5L8702_SDCI_DSTA_RESTOUTE;
        }
    }
    sdci_raise(s, dsta, 0);
    if (sdci_trace()) {
        fprintf(stderr, "SDCI CMD%u arg=0x%08x resp=0x%08x%s\n", num, arg,
                resp, answered ? "" : " no answer");
    }
}

/* ---- registers ---------------------------------------------------------- */

static uint64_t ipod_classic_sdci_read(void *opaque, hwaddr offset,
                                       unsigned size)
{
    IPodClassicSDCIState *s = opaque;

    switch (offset) {
    case S5L8702_SDCI_DSTA:
        return s->reg[offset / 4] | S5L8702_SDCI_DSTA_CMDRDY;
    case S5L8702_SDCI_STATE:
        return 0;
    case S5L8702_SDCI_FSTA:
        return S5L8702_SDCI_FSTA_RX_EMPTY | S5L8702_SDCI_FSTA_TX_EMPTY;
    default:
        return s->reg[offset / 4];
    }
}

static void ipod_classic_sdci_write(void *opaque, hwaddr offset,
                                    uint64_t value, unsigned size)
{
    IPodClassicSDCIState *s = opaque;

    switch (offset) {
    case S5L8702_SDCI_CMD:
        s->reg[offset / 4] = value & ~S5L8702_SDCI_CMD_START;
        if (value & S5L8702_SDCI_CMD_START) {
            sdci_command(s, value);
        }
        break;
    case S5L8702_SDCI_DCTRL:
        s->reg[offset / 4] = value;
        /* The data of a write leaves once the driver turns the bus around. */
        if ((value & S5L8702_SDCI_DCTRL_TX) && s->xfer && s->xfer_write) {
            sdci_dma_go(s);
        }
        break;
    case S5L8702_SDCI_STAC:
        s->reg[S5L8702_SDCI_DSTA / 4] &= ~(uint32_t)value;
        break;
    case S5L8702_SDCI_IRQ:
        s->reg[offset / 4] &= ~(uint32_t)value;
        sdci_update_irq(s);
        break;
    case S5L8702_SDCI_IRQMASK:
        s->reg[offset / 4] = value;
        sdci_update_irq(s);
        break;
    case S5L8702_SDCI_DATA:
        sdci_fifo_write(s, value);
        break;
    case S5L8702_SDCI_RESET:
        /* The controller only; the card keeps its state until CMD0. */
        memset(s->reg, 0, sizeof(s->reg));
        s->xfer = false;
        s->fifo_left = 0;
        sdci_update_irq(s);
        break;
    case S5L8702_SDCI_STATE:
    case S5L8702_SDCI_DSTA:
    case S5L8702_SDCI_FSTA:
    case S5L8702_SDCI_RESP0 ... S5L8702_SDCI_RESP3:
        qemu_log_mask(LOG_GUEST_ERROR, "s5l8702.sdci: 0x%" HWADDR_PRIx
                      " is read-only\n", offset);
        break;
    default:
        s->reg[offset / 4] = value;
        break;
    }
}

static const MemoryRegionOps ipod_classic_sdci_ops = {
    .read = ipod_classic_sdci_read,
    .write = ipod_classic_sdci_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void ipod_classic_sdci_reset(DeviceState *dev)
{
    IPodClassicSDCIState *s = IPOD_CLASSIC_SDCI(dev);

    sdci_drive_reset(s);
    memset(s->reg, 0, sizeof(s->reg));
    s->card_state = MMC_STATE_IDLE;
    s->rca = 1;
    s->ready_at = 0;
    s->ata_cmd = 0;
    ipod_classic_disk_timing_reset(&s->timing);
    sdci_update_irq(s);
}

static void ipod_classic_sdci_realize(DeviceState *dev, Error **errp)
{
    ERRP_GUARD();
    IPodClassicSDCIState *s = IPOD_CLASSIC_SDCI(dev);

    ipod_classic_disk_timing_realize(&s->timing, errp);
    if (*errp) {
        return;
    }
    if (s->timing.p.iface_kbps <= 0) {
        s->timing.p.iface_kbps = CEATA_BUS_KBPS;
    }
    s->hold_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sdci_hold_expired, s);

    ide_bus_init_output_irq(&s->bus, qemu_allocate_irq(sdci_ide_irq, s, 0));
    /* ide_bus_init_output_irq() resets bus->dma, so this comes after it. */
    s->dma.ops = &sdci_dma_ops;
    s->bus.dma = &s->dma;

    memory_region_init_io(&s->iomem, OBJECT(s), &ipod_classic_sdci_ops, s,
                          TYPE_IPOD_CLASSIC_SDCI, S5L8702_SDCI_MEM_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
}

static void ipod_classic_sdci_init(Object *obj)
{
    IPodClassicSDCIState *s = IPOD_CLASSIC_SDCI(obj);

    ide_bus_init(&s->bus, sizeof(s->bus), DEVICE(obj), 0, 1);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

void ipod_classic_sdci_init_drive(DeviceState *dev, DriveInfo *hd)
{
    if (hd) {
        ide_bus_create_drive(&IPOD_CLASSIC_SDCI(dev)->bus, 0, hd);
    }
}

#define TIMING_PROP(name, field) \
    DEFINE_PROP_INT32(name, IPodClassicSDCIState, timing.override.field, -1)

/* The same disk-timing properties as s5l8702.ata. */
static Property ipod_classic_sdci_properties[] = {
    DEFINE_PROP_STRING("disk-profile", IPodClassicSDCIState,
                       timing.profile_name),
    TIMING_PROP("cmd-us", cmd_us),
    TIMING_PROP("access-read-us", access_read_us),
    TIMING_PROP("access-write-us", access_write_us),
    TIMING_PROP("seek-t2t-us", seek_t2t_us),
    TIMING_PROP("seek-full-us", seek_full_us),
    TIMING_PROP("rpm", rpm),
    TIMING_PROP("spinup-ms", spinup_ms),
    TIMING_PROP("read-kbps", read_kbps),
    TIMING_PROP("write-kbps", write_kbps),
    TIMING_PROP("iface-kbps", iface_kbps),
    TIMING_PROP("readahead-kb", readahead_kb),
    DEFINE_PROP_END_OF_LIST(),
};

static void ipod_classic_sdci_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    device_class_set_props(dc, ipod_classic_sdci_properties);
    dc->desc = "S5L8702 SDCI with a CE-ATA drive";
    dc->realize = ipod_classic_sdci_realize;
    dc->reset = ipod_classic_sdci_reset;
    /* No migration: a transfer in flight would be lost. */
    dc->user_creatable = false;
}

static const TypeInfo ipod_classic_sdci_info = {
    .name          = TYPE_IPOD_CLASSIC_SDCI,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(IPodClassicSDCIState),
    .instance_init = ipod_classic_sdci_init,
    .class_init    = ipod_classic_sdci_class_init,
};

static void ipod_classic_sdci_register_types(void)
{
    type_register_static(&ipod_classic_sdci_info);
}

type_init(ipod_classic_sdci_register_types)
