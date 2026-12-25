/*
 * S5L8702 SHA-1 block, 0x38000000.
 *
 * See hw/arm/ipod_classic/ipod_classic_sha1.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_IPOD_CLASSIC_SHA1_H
#define HW_ARM_IPOD_CLASSIC_SHA1_H

#include "hw/sysbus.h"
#include "qom/object.h"

#define TYPE_IPOD_CLASSIC_SHA1 "s5l8702.sha1"
OBJECT_DECLARE_SIMPLE_TYPE(IPodClassicSHA1State, IPOD_CLASSIC_SHA1)

#define S5L8702_SHA1_REGS_SIZE  0x100

#define SHA1_CONFIG         0x00    /* bit 1 go, bit 3 keep the state */
#define SHA1_RESET          0x04
#define SHA1_STATE          0x20    /* five words, readable and writable */
#define SHA1_STATE_LAST     0x30
#define SHA1_DATA           0x40    /* one 64-byte block */
#define SHA1_DATA_LAST      0x7c
#define SHA1_MEMORY_MODE    0x80
#define SHA1_MEMORY_START   0x84
#define SHA1_INSIZE         0x8c    /* bytes, whole blocks only */

#define SHA1_BLOCK_SIZE     64

struct IPodClassicSHA1State {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t memory_mode;
    uint32_t memory_start;
    uint32_t insize;
    uint32_t data[SHA1_BLOCK_SIZE / 4];
    bool data_dirty;
    uint32_t h[5];
};

#endif
