/*
 * Disk timing for the S5L8702 disk controllers: how long a hard disk or a flash
 * adapter takes to answer each ATA command.
 *
 * See hw/arm/ipod_classic/ipod_classic_disk_timing.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_IPOD_CLASSIC_DISK_TIMING_H
#define HW_ARM_IPOD_CLASSIC_DISK_TIMING_H

typedef struct IPodClassicDiskProfile {
    int32_t cmd_us;           /* every command */
    int32_t access_read_us;   /* every media read, on top of positioning */
    int32_t access_write_us;  /* every media write, on top of positioning */
    int32_t seek_t2t_us;      /* shortest seek */
    int32_t seek_full_us;     /* full stroke */
    int32_t rpm;              /* 0: no rotational latency */
    int32_t spinup_ms;        /* standby to ready; 0: no spin state */
    int32_t read_kbps;        /* media rate, KB/s */
    int32_t write_kbps;
    int32_t iface_kbps;       /* 0: follow the transfer mode the guest sets */
    int32_t readahead_kb;     /* 0: no read-ahead buffer */
} IPodClassicDiskProfile;

typedef struct IPodClassicDiskTiming {
    /* Properties. Each number is -1 to keep the profile's value. */
    char *profile_name;
    IPodClassicDiskProfile override;

    /* Resolved at realize. */
    bool enabled;
    IPodClassicDiskProfile p;
    const uint32_t *time_scale;   /* the machine's speed, NULL means 1 */

    /* Drive state. */
    bool standby;
    int64_t standby_timeout_ns;   /* 0: no automatic standby */
    int64_t last_active_ns;
    int32_t pio_kbps;             /* SET FEATURES transfer modes */
    int32_t dma_kbps;             /* 0 until the guest picks one */
    bool dma;                     /* the command in progress is a DMA one */
    int64_t head_lba;
    int64_t cache_lo, cache_hi;   /* sectors in the read-ahead buffer */
    int64_t cache_at_ns;          /* when cache_hi was reached */
    int64_t owed_ns;              /* busy time not yet waited, < 0 when ahead */
} IPodClassicDiskTiming;

void ipod_classic_disk_timing_realize(IPodClassicDiskTiming *t, Error **errp);
void ipod_classic_disk_timing_reset(IPodClassicDiskTiming *t);

/*
 * Account for one ATA command the guest has just written. nsect_raw and
 * feature are the task-file values before the IDE core ran it; lba and count
 * are read back afterwards, when the core has decoded them. Returns how long
 * the drive stays busy after now_ns, in virtual nanoseconds.
 */
int64_t ipod_classic_disk_timing_command(IPodClassicDiskTiming *t,
                                         uint8_t cmd, uint8_t feature,
                                         uint8_t nsect_raw, int64_t lba,
                                         uint32_t count, int64_t nb_sectors,
                                         int64_t now_ns);

/*
 * Add a command's busy time, which starts at start_ns, to the time owed.
 * Returns true and sets *until_ns when the controller has to hold the drive
 * busy, false when the command may complete at once.
 */
bool ipod_classic_disk_timing_hold(IPodClassicDiskTiming *t, int64_t now_ns,
                                   int64_t start_ns, int64_t busy_ns,
                                   int64_t *until_ns);

/* The hold until until_ns ended at now_ns. */
void ipod_classic_disk_timing_woke(IPodClassicDiskTiming *t, int64_t until_ns,
                                   int64_t now_ns);

/*
 * A device reset through ATA_SWRST. Returns how long the drive stays busy
 * spinning up, in virtual nanoseconds: 0 unless it was in standby.
 */
int64_t ipod_classic_disk_timing_reset_drive(IPodClassicDiskTiming *t,
                                             int64_t now_ns);

/* What CHECK POWER MODE should report: true while spun down. */
bool ipod_classic_disk_timing_in_standby(IPodClassicDiskTiming *t,
                                         int64_t now_ns);

#endif
