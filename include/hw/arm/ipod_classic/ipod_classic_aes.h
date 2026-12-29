/*
 * S5L8702 AES engine, 0x38C00000.
 *
 * See hw/arm/ipod_classic/ipod_classic_aes.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_IPOD_CLASSIC_AES_H
#define HW_ARM_IPOD_CLASSIC_AES_H

#include "hw/sysbus.h"
#include "qom/object.h"

#define TYPE_IPOD_CLASSIC_AES "s5l8702.aes"
OBJECT_DECLARE_SIMPLE_TYPE(IPodClassicAESState, IPOD_CLASSIC_AES)

#define S5L8702_AES_MEM_SIZE    0x1000

#define S5L8702_AES_CONTROL     0x00
#define S5L8702_AES_GO          0x04
#define S5L8702_AES_RESET       0x08
#define S5L8702_AES_STATUS      0x0c    /* bit 0 done, write 1 to clear */
#define S5L8702_AES_MODE        0x14    /* bit 0 encrypt */
#define S5L8702_AES_OUTADDR     0x20
#define S5L8702_AES_INSIZE      0x24
#define S5L8702_AES_INADDR      0x28
#define S5L8702_AES_KEY         0x4c    /* eight words for the longest key */
#define S5L8702_AES_KEY128      0x5c    /* four big-endian words */
#define S5L8702_AES_KEYTYPE     0x6c    /* 0 KEY, others are fused keys */
#define S5L8702_AES_IV          0x74    /* four big-endian words */

#define S5L8702_AES_MODE_ENCRYPT (1u << 0)
#define S5L8702_AES_STATUS_DONE  (1u << 0)

#define S5L8702_AES_REGS        (0x90 / 4)

struct IPodClassicAESState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t reg[S5L8702_AES_REGS];
};

#endif
