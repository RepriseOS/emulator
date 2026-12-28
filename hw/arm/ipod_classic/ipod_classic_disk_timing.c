/*
 * Disk timing for the S5L8702 disk controllers.
 *
 * The IDE core finishes every command as fast as the host disk allows. This
 * works out how long the iPod's own drive would take, and the controller
 * (ipod_classic_ata.c or, for CE-ATA, ipod_classic_sdci.c) holds BSY and the
 * interrupt for that long. The guest sees the delay on its own clock; the data
 * moves at host speed underneath.
 *
 * Select a profile with
 * -global driver=s5l8702.ata,property=disk-profile,value=hdd (or flash) and
 * tune any number with the properties in ipod_classic_ata.c the same way,
 * e.g. property=seek-full-us,value=25000. The short -global form splits the
 * device name at its dot. A CE-ATA disk takes the same properties on
 * s5l8702.sdci. Without a profile every command completes at once.
 *
 * The model, per command:
 *
 *   busy = command overhead
 *        + spin-up, when a media command finds the drive in standby
 *        + seek(distance) + half a revolution, unless the request sits in
 *          the read-ahead buffer
 *        + bytes / min(media rate, interface rate)
 *
 * Seek time grows with the square root of the distance, from track-to-track
 * at one sector to full stroke across the disk. Positioning uses the average
 * rotational latency, so a run is the same every time. After a read the
 * drive keeps reading ahead at the media rate while idle, up to readahead-kb
 * past the end of what it holds, and holds up to twice that; a later read
 * starting in the buffer costs the interface transfer for the buffered part
 * and the media rate for the rest. Writes go to the media at the write rate.
 *
 * STANDBY IMMEDIATE and SLEEP spin the drive down, STANDBY and SET IDLE arm
 * the inactivity timer with the ATA count encoding, and CHECK POWER MODE
 * answers standby while spun down (on the ATA bus; SDCI returns no count). The
 * next media command pays the spin-up.
 * Apple's driver follows STANDBY IMMEDIATE with a controller reset before it
 * touches the disk again; a reset of a spun-down drive spins it up and keeps
 * BSY until it is ready, so the driver waits on the status there.
 *
 * Delays, read-ahead and the standby timer run on guest time, which passes
 * N times faster at the machine's speed N, so a guest at speed 8 measures the
 * same disk as at speed 1.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qapi/error.h"
#include "qemu/timer.h"
#include "hw/arm/ipod_classic/ipod_classic_disk_timing.h"

#define SECTOR_BYTES 512

/*
 * The hard disk follows the Toshiba MK1634GAL data sheet (the 160 GB drive
 * of the late iPod classic); spin-up is the data sheet's 2 s. Through the
 * eApp file calls a 160 GB iPod read 29.9 MB/s sequentially in 64 KiB
 * chunks, 32.0 MB/s from the drive's buffer and 16.0 ms per random 4 KiB
 * read, and the emulator reads 20.9 MB/s, 23.8 MB/s and 13.3 ms with these
 * values; the rest of the sequential gap is emulator overhead outside the
 * disk. The flash numbers are typical CompactFlash and SD adapter figures,
 * unmeasured; the iPod's read path tops out near 32 MB/s for any drive.
 */
static const IPodClassicDiskProfile profile_hdd = {
    .cmd_us = 100,
    .access_read_us = 0,
    .access_write_us = 0,
    .seek_t2t_us = 1500,
    .seek_full_us = 27000,
    .rpm = 4200,
    .spinup_ms = 2000,
    .read_kbps = 25000,
    .write_kbps = 22000,
    .iface_kbps = 0,
    .readahead_kb = 1024,
};

static const IPodClassicDiskProfile profile_flash = {
    .cmd_us = 50,
    .access_read_us = 300,
    .access_write_us = 1000,
    .seek_t2t_us = 0,
    .seek_full_us = 0,
    .rpm = 0,
    .spinup_ms = 0,
    .read_kbps = 40000,
    .write_kbps = 20000,
    .iface_kbps = 0,
    .readahead_kb = 0,
};

/* Before the guest picks a transfer mode the drive runs at PIO 4. */
#define DEFAULT_PIO_KBPS 16700

static void apply(int32_t *field, int32_t override)
{
    if (override >= 0) {
        *field = override;
    }
}

/*
 * The model keeps its timestamps on QEMU's virtual clock and its durations
 * in guest time; at speed N one virtual nanosecond is N guest nanoseconds.
 */
static int64_t scale(IPodClassicDiskTiming *t)
{
    return t->time_scale ? MAX(1, *t->time_scale) : 1;
}

static int64_t to_virtual(IPodClassicDiskTiming *t, int64_t guest_ns)
{
    return guest_ns / scale(t);
}

static int64_t to_guest(IPodClassicDiskTiming *t, int64_t virtual_ns)
{
    return virtual_ns * scale(t);
}

static bool any_override(const IPodClassicDiskProfile *o)
{
    const int32_t *v = (const int32_t *)o;

    for (size_t i = 0; i < sizeof(*o) / sizeof(*v); i++) {
        if (v[i] >= 0) {
            return true;
        }
    }
    return false;
}

void ipod_classic_disk_timing_realize(IPodClassicDiskTiming *t, Error **errp)
{
    const char *name = t->profile_name;

    if (!name || !*name || !strcmp(name, "instant")) {
        t->enabled = false;
        if (any_override(&t->override)) {
            error_setg(errp, "disk timing properties need disk-profile=hdd "
                       "or flash");
        }
        return;
    }
    if (!strcmp(name, "hdd")) {
        t->p = profile_hdd;
    } else if (!strcmp(name, "flash")) {
        t->p = profile_flash;
    } else {
        error_setg(errp, "disk-profile must be hdd, flash or instant, not %s",
                   name);
        return;
    }
    apply(&t->p.cmd_us, t->override.cmd_us);
    apply(&t->p.access_read_us, t->override.access_read_us);
    apply(&t->p.access_write_us, t->override.access_write_us);
    apply(&t->p.seek_t2t_us, t->override.seek_t2t_us);
    apply(&t->p.seek_full_us, t->override.seek_full_us);
    apply(&t->p.rpm, t->override.rpm);
    apply(&t->p.spinup_ms, t->override.spinup_ms);
    apply(&t->p.read_kbps, t->override.read_kbps);
    apply(&t->p.write_kbps, t->override.write_kbps);
    apply(&t->p.iface_kbps, t->override.iface_kbps);
    apply(&t->p.readahead_kb, t->override.readahead_kb);
    if (t->p.read_kbps <= 0 || t->p.write_kbps <= 0) {
        error_setg(errp, "read-kbps and write-kbps must be above 0");
        return;
    }
    t->enabled = true;
}

void ipod_classic_disk_timing_reset(IPodClassicDiskTiming *t)
{
    t->standby = false;
    t->standby_timeout_ns = 0;
    t->last_active_ns = 0;
    t->pio_kbps = DEFAULT_PIO_KBPS;
    t->dma_kbps = 0;
    t->head_lba = 0;
    t->cache_lo = t->cache_hi = -1;
    t->cache_at_ns = 0;
    t->owed_ns = 0;
}

/*
 * QEMU's main loop on macOS sleeps in whole milliseconds (g_poll, no ppoll),
 * so a hold shorter than that ends up to a millisecond late. Busy time is
 * kept as a balance: commands release at once while the balance is
 * under MIN_HOLD_NS, a hold starts when it reaches it, and a late wake-up
 * goes on the balance as time the next commands pay back. Over a transfer
 * the guest waits the modelled total; single short commands jitter.
 */
#define MIN_HOLD_NS SCALE_MS
#define MAX_PAYBACK_NS (20 * SCALE_MS)

bool ipod_classic_disk_timing_hold(IPodClassicDiskTiming *t, int64_t now_ns,
                                   int64_t start_ns, int64_t busy_ns,
                                   int64_t *until_ns)
{
    t->owed_ns += busy_ns;
    if (start_ns <= now_ns && t->owed_ns < MIN_HOLD_NS) {
        return false;
    }
    *until_ns = start_ns + MAX(t->owed_ns, 0);
    t->owed_ns = 0;
    return true;
}

void ipod_classic_disk_timing_woke(IPodClassicDiskTiming *t, int64_t until_ns,
                                   int64_t now_ns)
{
    if (now_ns > until_ns) {
        t->owed_ns = MAX(t->owed_ns - (now_ns - until_ns), -MAX_PAYBACK_NS);
    }
}

/*
 * SET FEATURES subcommand 03h, by the mode in the sector count. The drive
 * keeps a PIO mode and a DMA mode; Apple's driver sets UDMA 4 and PIO 4.
 * Mode encoding and rates from ATA/ATAPI-7 (T13/1532D), SET FEATURES.
 */
static void set_xfer_mode(IPodClassicDiskTiming *t, uint8_t mode)
{
    static const int32_t pio[] = { 3300, 5200, 8300, 11100, 16700 };
    static const int32_t mdma[] = { 4200, 13300, 16700 };
    static const int32_t udma[] = { 16700, 25000, 33300, 44400, 66700,
                                    100000, 133000 };
    unsigned n = mode & 7;

    switch (mode & 0xf8) {
    case 0x00:
        t->pio_kbps = pio[0];
        break;
    case 0x08:
        t->pio_kbps = pio[MIN(n, ARRAY_SIZE(pio) - 1)];
        break;
    case 0x20:
        t->dma_kbps = mdma[MIN(n, ARRAY_SIZE(mdma) - 1)];
        break;
    case 0x40:
        t->dma_kbps = udma[MIN(n, ARRAY_SIZE(udma) - 1)];
        break;
    default:
        break;
    }
}

/*
 * The STANDBY / SET IDLE count, in nanoseconds. 0 turns the timer off.
 * Encoding from ATA/ATAPI-7 (T13/1532D), the standby timer periods; 253
 * (vendor specific, 8 to 12 hours) and 254 (reserved) count as 8 hours.
 */
static int64_t standby_count_ns(uint8_t count)
{
    int64_t s;

    if (count == 0) {
        return 0;
    } else if (count <= 240) {
        s = count * 5;
    } else if (count <= 251) {
        s = (count - 240) * 30 * 60;
    } else if (count == 252) {
        s = 21 * 60;
    } else if (count == 255) {
        s = 21 * 60 + 15;
    } else {
        s = 8 * 60 * 60;
    }
    return s * NANOSECONDS_PER_SECOND;
}

static int64_t bytes_ns(int64_t sectors, int32_t kbps)
{
    if (sectors <= 0 || kbps <= 0) {
        return 0;
    }
    return sectors * SECTOR_BYTES * 1000000 / kbps;
}

/* Set per command: DMA commands move at the DMA mode, the rest at PIO. */
static int32_t iface_kbps(IPodClassicDiskTiming *t)
{
    if (t->p.iface_kbps > 0) {
        return t->p.iface_kbps;
    }
    return t->dma && t->dma_kbps ? t->dma_kbps : t->pio_kbps;
}

static int32_t media_kbps(IPodClassicDiskTiming *t, int32_t rate)
{
    return MIN(rate, iface_kbps(t));
}

/* Seek plus average rotational latency, from the head to lba. */
static int64_t position_ns(IPodClassicDiskTiming *t, int64_t lba,
                           int64_t nb_sectors)
{
    int64_t d = llabs(lba - t->head_lba);
    int64_t ns = 0;

    if (d == 0) {
        return 0;
    }
    if (t->p.seek_full_us > 0 && nb_sectors > 0) {
        double frac = MIN(1.0, sqrt((double)d / (double)nb_sectors));

        ns += (int64_t)((t->p.seek_t2t_us +
                         (t->p.seek_full_us - t->p.seek_t2t_us) * frac) *
                        1000);
    }
    if (t->p.rpm > 0) {
        ns += (int64_t)60 * NANOSECONDS_PER_SECOND / t->p.rpm / 2;
    }
    return ns;
}

static int64_t readahead_sectors(IPodClassicDiskTiming *t)
{
    return (int64_t)t->p.readahead_kb * 1024 / SECTOR_BYTES;
}

/* The end of the read-ahead buffer at now_ns, in sectors. */
static int64_t cache_end(IPodClassicDiskTiming *t, int64_t now_ns)
{
    int64_t idle = MIN(to_guest(t, MAX(0, now_ns - t->cache_at_ns)),
                       10 * NANOSECONDS_PER_SECOND);
    int64_t filled = idle / 1000 * t->p.read_kbps / 1000 / SECTOR_BYTES;

    return t->cache_hi + MIN(readahead_sectors(t), filled);
}

int64_t ipod_classic_disk_timing_reset_drive(IPodClassicDiskTiming *t,
                                             int64_t now_ns)
{
    int64_t spinup;

    if (!t->enabled || !ipod_classic_disk_timing_in_standby(t, now_ns)) {
        return 0;
    }
    spinup = to_virtual(t, (int64_t)t->p.spinup_ms * 1000000);
    t->standby = false;
    t->last_active_ns = now_ns + spinup;
    return spinup;
}

bool ipod_classic_disk_timing_in_standby(IPodClassicDiskTiming *t,
                                         int64_t now_ns)
{
    if (!t->standby && t->standby_timeout_ns &&
        to_guest(t, now_ns - t->last_active_ns) >= t->standby_timeout_ns) {
        t->standby = true;
    }
    return t->standby;
}

static int64_t media_read_ns(IPodClassicDiskTiming *t, int64_t lba,
                             uint32_t count, int64_t nb_sectors,
                             int64_t now_ns)
{
    int64_t end = lba + count;
    int64_t ns = (int64_t)t->p.access_read_us * 1000;

    if (readahead_sectors(t) > 0 && t->cache_lo >= 0 &&
        lba >= t->cache_lo && lba <= cache_end(t, now_ns)) {
        int64_t buffered = cache_end(t, now_ns);
        int64_t hit_end = MIN(end, buffered);

        ns += bytes_ns(hit_end - lba, iface_kbps(t));
        ns += bytes_ns(end - hit_end, media_kbps(t, t->p.read_kbps));
        t->cache_hi = MAX(end, buffered);
        t->cache_lo = MAX(t->cache_lo,
                          t->cache_hi - 2 * readahead_sectors(t));
    } else {
        ns += position_ns(t, lba, nb_sectors);
        ns += bytes_ns(count, media_kbps(t, t->p.read_kbps));
        t->cache_lo = lba;
        t->cache_hi = end;
    }
    t->head_lba = t->cache_hi;
    t->cache_at_ns = now_ns + to_virtual(t, ns);
    return ns;
}

static int64_t media_write_ns(IPodClassicDiskTiming *t, int64_t lba,
                              uint32_t count, int64_t nb_sectors)
{
    int64_t end = lba + count;
    int64_t ns = (int64_t)t->p.access_write_us * 1000;

    ns += position_ns(t, lba, nb_sectors);
    ns += bytes_ns(count, media_kbps(t, t->p.write_kbps));
    t->head_lba = end;
    if (t->cache_lo >= 0 && lba < t->cache_hi && end > t->cache_lo) {
        t->cache_lo = t->cache_hi = -1;
    }
    return ns;
}

int64_t ipod_classic_disk_timing_command(IPodClassicDiskTiming *t,
                                         uint8_t cmd, uint8_t feature,
                                         uint8_t nsect_raw, int64_t lba,
                                         uint32_t count, int64_t nb_sectors,
                                         int64_t now_ns)
{
    bool read = false, write = false, verify = false;
    int64_t ns;

    if (!t->enabled) {
        return 0;
    }
    ns = (int64_t)t->p.cmd_us * 1000;
    t->dma = cmd == 0x25 || cmd == 0x35 || cmd == 0x3d ||
             (cmd >= 0xc8 && cmd <= 0xcb);

    switch (cmd) {
    case 0x20: case 0x21: case 0x24: case 0x25: case 0x29:
    case 0xc4: case 0xc8: case 0xc9:
        read = true;
        break;
    case 0x30: case 0x31: case 0x34: case 0x35: case 0x39: case 0x3d:
    case 0xc5: case 0xca: case 0xcb: case 0xce:
        write = true;
        break;
    case 0x40: case 0x41: case 0x42:
        verify = true;
        break;
    case 0xe0: case 0x94:   /* STANDBY IMMEDIATE */
    case 0xe6: case 0x99:   /* SLEEP */
        t->standby = true;
        break;
    case 0xe2: case 0x96:   /* STANDBY */
        t->standby = true;
        t->standby_timeout_ns = standby_count_ns(nsect_raw);
        break;
    case 0xe3: case 0x97:   /* SET IDLE: arms the timer, drive becomes ready */
        t->standby_timeout_ns = standby_count_ns(nsect_raw);
        /* fall through */
    case 0xe1: case 0x95:   /* IDLE IMMEDIATE */
        if (ipod_classic_disk_timing_in_standby(t, now_ns)) {
            ns += (int64_t)t->p.spinup_ms * 1000000;
            t->standby = false;
        }
        t->last_active_ns = now_ns + to_virtual(t, ns);
        break;
    case 0xef:              /* SET FEATURES */
        if (feature == 0x03) {
            set_xfer_mode(t, nsect_raw);
        }
        break;
    default:
        break;
    }

    if (read || write || verify) {
        if (ipod_classic_disk_timing_in_standby(t, now_ns)) {
            ns += (int64_t)t->p.spinup_ms * 1000000;
            t->standby = false;
        }
        if (read) {
            ns += media_read_ns(t, lba, count, nb_sectors,
                                now_ns + to_virtual(t, ns));
        } else if (write) {
            ns += media_write_ns(t, lba, count, nb_sectors);
        } else {
            ns += position_ns(t, lba, nb_sectors) +
                  bytes_ns(count, t->p.read_kbps);
            t->head_lba = lba + count;
        }
        t->last_active_ns = now_ns + to_virtual(t, ns);
    }
    return to_virtual(t, ns);
}
