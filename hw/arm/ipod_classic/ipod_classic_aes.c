/*
 * S5L8702 AES engine.
 *
 * CBC over a buffer in memory, with a key from the registers or one of the
 * keys fused into the chip. Those cannot be read out, so an operation with a
 * fused key copies the data unchanged. Images the loader decrypts with one,
 * and the signatures it encrypts with one, have to be plaintext in the
 * emulator's boot flash and disk.
 *
 * Apple's boot loader 2.0.5, module Aes, writes a 128-bit key to +0x5c and the
 * IV to +0x74 as big-endian words, picks the key with +0x6c (0 for the
 * registers, 1 or 2 for a fused key), sets +0x14 to 14 or 15 to decrypt or
 * encrypt, clears +0x0c and waits for its bit 0 after writing +0x04. Rockbox
 * passes 8 or 9 in +0x14. What bits 1 to 3 select is unknown.
 *
 * TODO: keys of 192 and 256 bits, and the interrupt.
 *
 * Based on Rockbox's firmware/target/arm/s5l8702/crypto-s5l8702.c by Michael
 * Sparmann and firmware/export/s5l87xx.h by Marcoen Hirschberg and Bart van
 * Adrichem.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "crypto/aes.h"
#include "exec/cpu-common.h"
#include "migration/vmstate.h"
#include "hw/arm/ipod_classic/ipod_classic_aes.h"

#define AES_CHUNK 4096

static void aes_cbc_block(uint8_t *block, uint8_t *iv, const AES_KEY *key,
                          bool encrypt)
{
    uint8_t cipher[AES_BLOCK_SIZE];

    if (encrypt) {
        for (int i = 0; i < AES_BLOCK_SIZE; i++) {
            block[i] ^= iv[i];
        }
        AES_encrypt(block, cipher, key);
        memcpy(block, cipher, AES_BLOCK_SIZE);
    } else {
        memcpy(cipher, block, AES_BLOCK_SIZE);
        AES_decrypt(cipher, block, key);
        for (int i = 0; i < AES_BLOCK_SIZE; i++) {
            block[i] ^= iv[i];
        }
    }
    memcpy(iv, cipher, AES_BLOCK_SIZE);
}

static void aes_go(IPodClassicAESState *s)
{
    bool encrypt = s->reg[S5L8702_AES_MODE / 4] & S5L8702_AES_MODE_ENCRYPT;
    bool fused = s->reg[S5L8702_AES_KEYTYPE / 4] != 0;
    uint32_t in = s->reg[S5L8702_AES_INADDR / 4];
    uint32_t out = s->reg[S5L8702_AES_OUTADDR / 4];
    uint32_t left = s->reg[S5L8702_AES_INSIZE / 4] & ~(AES_BLOCK_SIZE - 1);
    uint8_t key[16], iv[AES_BLOCK_SIZE], buf[AES_CHUNK];
    AES_KEY schedule;

    /* Rockbox has the key registers from +0x4c; a longer key fills those too. */
    for (int i = S5L8702_AES_KEY / 4; i < S5L8702_AES_KEY128 / 4; i++) {
        if (!fused && s->reg[i]) {
            qemu_log_mask(LOG_UNIMP, "s5l8702.aes: key longer than 128 bits\n");
            break;
        }
    }
    for (int i = 0; i < 4; i++) {
        stl_be_p(key + i * 4, s->reg[S5L8702_AES_KEY128 / 4 + i]);
        stl_be_p(iv + i * 4, s->reg[S5L8702_AES_IV / 4 + i]);
    }
    if (encrypt) {
        AES_set_encrypt_key(key, 128, &schedule);
    } else {
        AES_set_decrypt_key(key, 128, &schedule);
    }

    while (left) {
        uint32_t n = MIN(left, sizeof(buf));

        cpu_physical_memory_read(in, buf, n);
        if (!fused) {
            for (uint32_t i = 0; i < n; i += AES_BLOCK_SIZE) {
                aes_cbc_block(buf + i, iv, &schedule, encrypt);
            }
        }
        cpu_physical_memory_write(out, buf, n);
        in += n;
        out += n;
        left -= n;
    }
    s->reg[S5L8702_AES_STATUS / 4] |= S5L8702_AES_STATUS_DONE;
}

static uint64_t ipod_classic_aes_read(void *opaque, hwaddr offset,
                                      unsigned size)
{
    IPodClassicAESState *s = opaque;

    if (offset / 4 < S5L8702_AES_REGS) {
        return s->reg[offset / 4];
    }
    qemu_log_mask(LOG_UNIMP, "s5l8702.aes: read of +0x%" HWADDR_PRIx "\n",
                  offset);
    return 0;
}

static void ipod_classic_aes_write(void *opaque, hwaddr offset,
                                   uint64_t value, unsigned size)
{
    IPodClassicAESState *s = opaque;

    switch (offset) {
    case S5L8702_AES_GO:
        if (value & 1) {
            aes_go(s);
        }
        break;
    case S5L8702_AES_STATUS:
        s->reg[offset / 4] &= ~(uint32_t)value;
        break;
    default:
        if (offset / 4 < S5L8702_AES_REGS) {
            s->reg[offset / 4] = value;
        } else {
            qemu_log_mask(LOG_UNIMP, "s5l8702.aes: write of 0x%" PRIx64
                          " to +0x%" HWADDR_PRIx "\n", value, offset);
        }
        break;
    }
}

static const MemoryRegionOps ipod_classic_aes_ops = {
    .read = ipod_classic_aes_read,
    .write = ipod_classic_aes_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void ipod_classic_aes_reset(DeviceState *dev)
{
    IPodClassicAESState *s = IPOD_CLASSIC_AES(dev);

    memset(s->reg, 0, sizeof(s->reg));
}

static void ipod_classic_aes_init(Object *obj)
{
    IPodClassicAESState *s = IPOD_CLASSIC_AES(obj);

    memory_region_init_io(&s->iomem, obj, &ipod_classic_aes_ops, s,
                          TYPE_IPOD_CLASSIC_AES, S5L8702_AES_MEM_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static const VMStateDescription vmstate_ipod_classic_aes = {
    .name = TYPE_IPOD_CLASSIC_AES,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (VMStateField[]) {
        VMSTATE_UINT32_ARRAY(reg, IPodClassicAESState, S5L8702_AES_REGS),
        VMSTATE_END_OF_LIST()
    },
};

static void ipod_classic_aes_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "S5L8702 AES engine";
    dc->reset = ipod_classic_aes_reset;
    dc->vmsd = &vmstate_ipod_classic_aes;
    dc->user_creatable = false;
}

static const TypeInfo ipod_classic_aes_info = {
    .name          = TYPE_IPOD_CLASSIC_AES,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(IPodClassicAESState),
    .instance_init = ipod_classic_aes_init,
    .class_init    = ipod_classic_aes_class_init,
};

static void ipod_classic_aes_register_types(void)
{
    type_register_static(&ipod_classic_aes_info);
}

type_init(ipod_classic_aes_register_types)
