/*
 * S5L8702 SHA-1 block.
 *
 * The hardware is the compression function. It folds whole 64-byte blocks into
 * a chaining state. CONFIG 2 starts from the initial vector. CONFIG 0xa starts
 * from the state registers, which the driver can save and restore, so it keeps
 * several hashes going at once. Padding is the driver's business.
 *
 * Apple's driver in the 2.0.5 image:
 *
 *   Crypto_SHA1InitializeHardware  0x08072994   pulse +0x04; next CONFIG is 2
 *   Crypto_SHA1FeedHardware        0x0808171c   +0x80 = 1, +0x84 = address,
 *                                               +0x8c = whole blocks only,
 *                                               +0x00 = CONFIG; the odd bytes
 *                                               stay in the driver's context
 *   Crypto_SHA1SubmitHardwareBlock 0x080cdea8   one 64-byte block the same way
 *   Crypto_SHA1FinalizeHardware    0x0807b33c   builds the 0x80 / zeros /
 *                                               bit-length padding and submits
 *                                               it as ordinary blocks
 *   Crypto_SHA1ReadHardwareState   0x08087528   five words from +0x20
 *   Crypto_SHA1RestoreHardwareState 0x08091c60  five words to +0x20, and the
 *                                               next CONFIG is 0xa
 *
 * The state registers hold the digest bytes in memory order: ReadHardwareState
 * stores each word low byte first. Each register is the byte-swap of the
 * big-endian word SHA-1 is defined on.
 *
 * SHA1_ZERO=1 makes the state read as zero, which matches an iTunesDB whose
 * hash58 is blanked. SHA1TRACE=1 prints the first 24 operations.
 *
 * Register map based on the iPod touch SHA-1 model in devos50/qemu-ios
 * (hw/arm/ipod_touch_sha1.c) by Martijn de Vos. Compression function and state
 * registers by Micaela Angeli (5901449866).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/module.h"
#include "exec/cpu-common.h"
#include "hw/arm/ipod_classic/ipod_classic_sha1.h"

static void sha1_iv(uint32_t *h)
{
    h[0] = 0x67452301;
    h[1] = 0xefcdab89;
    h[2] = 0x98badcfe;
    h[3] = 0x10325476;
    h[4] = 0xc3d2e1f0;
}

static void sha1_block(uint32_t *h, const uint8_t *p)
{
    uint32_t w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];

    for (int i = 0; i < 16; i++) {
        w[i] = (uint32_t)p[i * 4] << 24 | p[i * 4 + 1] << 16 |
               p[i * 4 + 2] << 8 | p[i * 4 + 3];
    }
    for (int i = 16; i < 80; i++) {
        w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    for (int i = 0; i < 80; i++) {
        uint32_t f, k, t;

        if (i < 20) {
            f = (b & c) | (~b & d);
            k = 0x5a827999;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ed9eba1;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8f1bbcdc;
        } else {
            f = b ^ c ^ d;
            k = 0xca62c1d6;
        }
        t = rol32(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = rol32(b, 30);
        b = a;
        a = t;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
}

/* CONFIG written with the go bit: fold in whatever the guest pointed at. */
static void sha1_go(IPodClassicSHA1State *s, uint32_t config)
{
    uint8_t block[SHA1_BLOCK_SIZE];

    if (!(config & 0x8)) {
        sha1_iv(s->h);
    }
    if (s->data_dirty) {
        memcpy(block, s->data, sizeof(block));
        memset(s->data, 0, sizeof(s->data));
        s->data_dirty = false;
        sha1_block(s->h, block);
    }
    if (s->memory_mode) {
        for (uint32_t i = 0; i < s->insize / SHA1_BLOCK_SIZE; i++) {
            cpu_physical_memory_read(s->memory_start + i * SHA1_BLOCK_SIZE,
                                     block, sizeof(block));
            sha1_block(s->h, block);
        }
    }
    if (getenv("SHA1TRACE")) {
        static int n;
        if (n++ < 24) {
            fprintf(stderr, "SHA1TRACE block #%d: config=0x%x %u bytes at 0x%08x"
                    " -> state %08x %08x %08x %08x %08x\n", n, config,
                    s->memory_mode ? s->insize : SHA1_BLOCK_SIZE,
                    s->memory_start,
                    s->h[0], s->h[1], s->h[2], s->h[3], s->h[4]);
        }
    }
}

static void sha1_clear(IPodClassicSHA1State *s)
{
    s->memory_mode = 0;
    s->memory_start = 0;
    s->insize = 0;
    memset(s->data, 0, sizeof(s->data));
    s->data_dirty = false;
    sha1_iv(s->h);
}

static uint64_t ipod_classic_sha1_read(void *opaque, hwaddr offset,
                                       unsigned size)
{
    IPodClassicSHA1State *s = opaque;

    switch (offset) {
    case SHA1_STATE ... SHA1_STATE_LAST:
        if (getenv("SHA1_ZERO")) {
            return 0;
        }
        return bswap32(s->h[(offset - SHA1_STATE) / 4]);
    case SHA1_MEMORY_MODE:
        return s->memory_mode;
    case SHA1_MEMORY_START:
        return s->memory_start;
    case SHA1_INSIZE:
        return s->insize;
    default:
        /* CONFIG reads 0, never busy: the driver polls bit 0 after every go. */
        return 0;
    }
}

static void ipod_classic_sha1_write(void *opaque, hwaddr offset,
                                    uint64_t value, unsigned size)
{
    IPodClassicSHA1State *s = opaque;

    switch (offset) {
    case SHA1_CONFIG:
        if (value & 0x2) {
            sha1_go(s, value);
        }
        break;
    case SHA1_RESET:
        sha1_clear(s);
        break;
    case SHA1_STATE ... SHA1_STATE_LAST:
        s->h[(offset - SHA1_STATE) / 4] = bswap32(value);
        break;
    case SHA1_DATA ... SHA1_DATA_LAST:
        s->data[(offset - SHA1_DATA) / 4] |= value;
        s->data_dirty = true;
        break;
    case SHA1_MEMORY_MODE:
        s->memory_mode = value;
        break;
    case SHA1_MEMORY_START:
        s->memory_start = value;
        break;
    case SHA1_INSIZE:
        s->insize = value;
        break;
    }
}

static const MemoryRegionOps ipod_classic_sha1_ops = {
    .read = ipod_classic_sha1_read,
    .write = ipod_classic_sha1_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
};

static void ipod_classic_sha1_reset(DeviceState *dev)
{
    sha1_clear(IPOD_CLASSIC_SHA1(dev));
}

static void ipod_classic_sha1_init(Object *obj)
{
    IPodClassicSHA1State *s = IPOD_CLASSIC_SHA1(obj);

    memory_region_init_io(&s->iomem, obj, &ipod_classic_sha1_ops, s,
                          TYPE_IPOD_CLASSIC_SHA1, S5L8702_SHA1_REGS_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static void ipod_classic_sha1_class_init(ObjectClass *klass, void *data)
{
    DEVICE_CLASS(klass)->reset = ipod_classic_sha1_reset;
}

static const TypeInfo ipod_classic_sha1_info = {
    .name          = TYPE_IPOD_CLASSIC_SHA1,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(IPodClassicSHA1State),
    .instance_init = ipod_classic_sha1_init,
    .class_init    = ipod_classic_sha1_class_init,
};

static void ipod_classic_sha1_register_types(void)
{
    type_register_static(&ipod_classic_sha1_info);
}

type_init(ipod_classic_sha1_register_types)
