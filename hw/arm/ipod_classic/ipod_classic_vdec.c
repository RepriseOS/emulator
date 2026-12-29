/*
 * S5L8702 video decoder blocks. Register map: ipod_classic_vdec.h.
 *
 * The pictures come from the video file on the guest's disk, decoded on the
 * host (ipod_classic_hle_video.c). A frame that cannot be had completes
 * without error and leaves the output memory as it was.
 *
 * Model choice, not measured on hardware: a frame takes 1 ms, whatever its
 * size, and a pair of JPEG blocks takes no time. VDECTRACE=1 prints register
 * accesses and frames.
 *
 * The block at 0x39600000 also decodes JPEG, for Apple's boot loader and for
 * the osos. CbCr pairs hold Cb first, which the display and TV out models
 * assume too; unverified.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "exec/address-spaces.h"
#include "hw/irq.h"
#include "hw/sysbus.h"
#include "hw/arm/ipod_classic/ipod_classic.h"
#include "migration/vmstate.h"

#define REG(block, offset) ((block)[(offset) >> 2])
#define VDEC_FRAME_NS   1000000
#define VDEC_HEAD       64      /* bytes of stream that identify a frame */

static bool vdec_trace_on(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("VDECTRACE");
        on = e && *e && *e != '0';
    }
    return on;
}

static void vdec_trace(const char *what, hwaddr offset, uint32_t value)
{
    if (vdec_trace_on()) {
        fprintf(stderr, "VDECTRACE %s +0x%05" HWADDR_PRIx " = 0x%08x\n", what,
                offset, value);
    }
}

/* ---------------------------------------------------------------- output */

/* Rows of `n` bytes at `addr` are all in guest DRAM. */
static bool vdec_in_dram(hwaddr addr, unsigned stride, unsigned rows)
{
    return addr >= SDRAM_MEM_BASE &&
           addr - SDRAM_MEM_BASE <= SDRAM_MEM_SIZE &&
           (uint64_t)stride * rows <=
               SDRAM_MEM_SIZE - (addr - SDRAM_MEM_BASE);
}

/*
 * One plane of w x h, extended to out_w x out_h with its last column and row:
 * the hardware writes whole macroblocks.
 */
static void vdec_write_plane(hwaddr addr, unsigned stride, unsigned out_w,
                             unsigned out_h, const uint8_t *src, unsigned w,
                             unsigned h)
{
    g_autofree uint8_t *row = g_malloc(out_w);

    for (unsigned y = 0; y < out_h; y++) {
        const uint8_t *in = src + (size_t)MIN(y, h - 1) * w;

        memcpy(row, in, w);
        memset(row + w, in[w - 1], out_w - w);
        address_space_write(&address_space_memory, addr + (hwaddr)y * stride,
                            MEMTXATTRS_UNSPECIFIED, row, out_w);
    }
}

static void vdec_count(IPodClassicVDecState *s, IPodVideoCodec codec,
                       const IPodVideoFrame *f)
{
    if (!f) {
        s->missed++;
        return;
    }
    s->frames++;
    s->codec = codec;
    s->width = f->width;
    s->height = f->height;
}

/* ------------------------------------------------------- edge interrupts */

static void vdec_update_irq(IPodClassicVDecState *s)
{
    qemu_set_irq(s->h264_irq, !!(s->pending & S5L8702_EDGE1_H264));
    qemu_set_irq(s->mpeg4_irq, !!(s->pending & S5L8702_EDGE1_MPEG4));
}

static uint64_t vdec_edge_read(void *opaque, hwaddr offset, unsigned size)
{
    IPodClassicVDecState *s = opaque;

    return offset == S5L8702_EDGE1_ACK ? s->pending : REG(s->edge, offset);
}

static void vdec_edge_write(void *opaque, hwaddr offset, uint64_t value,
                            unsigned size)
{
    IPodClassicVDecState *s = opaque;

    if (offset == S5L8702_EDGE1_ACK) {
        s->pending &= ~value;
        vdec_update_irq(s);
    } else {
        REG(s->edge, offset) = value;
    }
}

/* ----------------------------------------------------------------- H.264 */

static void vdec_h264_done(void *opaque)
{
    IPodClassicVDecState *s = opaque;

    s->pending |= S5L8702_EDGE1_H264;
    vdec_update_irq(s);
}

static const IPodVideoFrame *vdec_h264_picture(IPodClassicVDecState *s)
{
    uint32_t *r = s->h264;
    unsigned w = (REG(r, S5L8702_H264_SIZE) & 0x3f) * 16;
    unsigned h = ((REG(r, S5L8702_H264_SIZE) >> 8) & 0x3f) * 16;
    unsigned ystride = REG(r, S5L8702_H264_STRIDE) & 0x3ff;
    unsigned cstride = (REG(r, S5L8702_H264_STRIDE) >> 16) & 0x1ff;
    hwaddr regs = REG(r, S5L8702_H264_OUT2_ON) & 1 ? S5L8702_H264_OUT2_Y :
                                                     S5L8702_H264_OUT_Y;
    uint32_t luma = REG(r, regs), cb = REG(r, regs + 4), cr = REG(r, regs + 8);
    unsigned slices = (REG(r, S5L8702_H264_START) >> 16) & 0x7ff;
    uint32_t table = REG(r, S5L8702_H264_SLICES);
    const IPodVideoFrame *f = NULL;
    uint8_t head[VDEC_HEAD];
    uint32_t at = 0, len = 0;

    /* The longest of the slices says most about which frame this is. */
    for (unsigned i = 0; i < slices; i++) {
        uint32_t e[8];

        if (address_space_read(&address_space_memory, table + i * sizeof(e),
                               MEMTXATTRS_UNSPECIFIED, e, sizeof(e))) {
            break;
        }
        if (vdec_trace_on()) {
            fprintf(stderr, "VDECTRACE slice %08x %08x %08x %08x %08x %08x "
                    "%08x %08x\n", e[0], e[1], e[2], e[3], e[4], e[5], e[6],
                    e[7]);
        }
        if (le32_to_cpu(e[6]) > len) {
            at = le32_to_cpu(e[5]);
            len = le32_to_cpu(e[6]);
        }
    }
    /* The byte the slice starts in the middle of may have been changed. */
    if (len > 1) {
        at++;
        len = MIN(len - 1, sizeof(head));
        if (!address_space_read(&address_space_memory, at,
                                MEMTXATTRS_UNSPECIFIED, head, len)) {
            f = ipod_classic_hle_video_frame(IPOD_VIDEO_H264, head, len);
        }
    }
    if (!f) {
        return NULL;
    }
    if (f->width > w || f->height > h || w > ystride || w / 2 > cstride ||
        !vdec_in_dram(luma, ystride, h) || !vdec_in_dram(cb, cstride, h / 2) ||
        !vdec_in_dram(cr, cstride, h / 2)) {
        qemu_log_mask(LOG_GUEST_ERROR, "s5l8702.vdec: %ux%u picture does not "
                      "fit %ux%u, strides %u/%u at 0x%08x 0x%08x 0x%08x\n",
                      f->width, f->height, w, h, ystride, cstride, luma, cb,
                      cr);
        return NULL;
    }
    vdec_write_plane(luma, ystride, w, h, f->y, f->width, f->height);
    vdec_write_plane(cb, cstride, w / 2, h / 2, f->cb, (f->width + 1) / 2,
                     (f->height + 1) / 2);
    vdec_write_plane(cr, cstride, w / 2, h / 2, f->cr, (f->width + 1) / 2,
                     (f->height + 1) / 2);
    return f;
}

static uint64_t vdec_h264_read(void *opaque, hwaddr offset, unsigned size)
{
    IPodClassicVDecState *s = opaque;

    return REG(s->h264, offset);
}

static void vdec_h264_write(void *opaque, hwaddr offset, uint64_t value,
                            unsigned size)
{
    IPodClassicVDecState *s = opaque;

    vdec_trace("h264", offset, value);
    REG(s->h264, offset) = value;
    if (offset == S5L8702_H264_START &&
        (value & S5L8702_H264_START_BITS) == S5L8702_H264_START_BITS) {
        vdec_count(s, IPOD_VIDEO_H264, vdec_h264_picture(s));
        /* The driver changes fields of this register for the next frame
         * before it starts it: the start bits must read back as zero. */
        REG(s->h264, offset) &= ~S5L8702_H264_START_BITS;
        REG(s->h264, S5L8702_H264_STATUS) = 0;
        timer_mod(s->h264_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + VDEC_FRAME_NS);
    }
}

/* ---------------------------------------------------------------- MPEG-4 */

static void vdec_mpeg4_done(void *opaque)
{
    IPodClassicVDecState *s = opaque;

    s->mpeg4_irqstat |= S5L8702_MPEG4_IRQ_DONE;
    REG(s->mpeg4, S5L8702_MPEG4_STATUS) |= S5L8702_MPEG4_DECODED;
    s->pending |= S5L8702_EDGE1_MPEG4;
    vdec_update_irq(s);
}

static const IPodVideoFrame *vdec_mpeg4_picture(IPodClassicVDecState *s)
{
    uint32_t *r = s->mpeg4;
    unsigned w = ((REG(r, S5L8702_MPEG4_SIZE) >> 16) & 0x3f) * 16;
    unsigned h = (REG(r, S5L8702_MPEG4_SIZE) & 0x3f) * 16;
    uint32_t luma = REG(r, S5L8702_MPEG4_OUT_Y) & ~0x80000000;
    uint32_t cbcr = REG(r, S5L8702_MPEG4_OUT_CBCR) & ~0x80000000;
    uint32_t at = REG(r, S5L8702_MPEG4_DATA);
    uint32_t end = REG(r, S5L8702_MPEG4_DATA_END) - 0x103;
    const IPodVideoFrame *f;
    g_autofree uint8_t *pairs = NULL;
    uint8_t head[VDEC_HEAD];
    unsigned cw, ch;

    if (vdec_trace_on()) {
        fprintf(stderr, "VDECTRACE mpeg4 out %08x %08x %ux%u data %08x..%08x\n",
                luma, cbcr, w, h, at, end);
    }
    if (end <= at ||
        address_space_read(&address_space_memory, at, MEMTXATTRS_UNSPECIFIED,
                           head, MIN(end - at, sizeof(head)))) {
        return NULL;
    }
    f = ipod_classic_hle_video_frame(IPOD_VIDEO_MPEG4, head,
                                     MIN(end - at, sizeof(head)));
    if (!f) {
        return NULL;
    }
    if (f->width > w || f->height > h || !vdec_in_dram(luma, w, h) ||
        !vdec_in_dram(cbcr, w, h / 2)) {
        qemu_log_mask(LOG_GUEST_ERROR, "s5l8702.vdec: %ux%u picture does not "
                      "fit %ux%u at 0x%08x 0x%08x\n", f->width, f->height, w,
                      h, luma, cbcr);
        return NULL;
    }
    vdec_write_plane(luma, w, w, h, f->y, f->width, f->height);

    cw = (f->width + 1) / 2;
    ch = (f->height + 1) / 2;
    pairs = g_malloc(w);
    for (unsigned y = 0; y < h / 2; y++) {
        size_t row = (size_t)MIN(y, ch - 1) * cw;

        for (unsigned x = 0; x < w / 2; x++) {
            pairs[x * 2] = f->cb[row + MIN(x, cw - 1)];
            pairs[x * 2 + 1] = f->cr[row + MIN(x, cw - 1)];
        }
        address_space_write(&address_space_memory, cbcr + (hwaddr)y * w,
                            MEMTXATTRS_UNSPECIFIED, pairs, w);
    }
    return f;
}

/* ------------------------------------------------------------------ JPEG */

/* One direction of the inverse DCT. `out` is the transpose. */
static void vdec_idct_pass(const double *in, double *out)
{
    static double basis[8][8];

    if (!basis[0][0]) {
        for (unsigned x = 0; x < 8; x++) {
            for (unsigned u = 0; u < 8; u++) {
                basis[x][u] = cos((2 * x + 1) * u * M_PI / 16) *
                              (u ? 0.5 : M_SQRT1_2 / 2);
            }
        }
    }
    for (unsigned v = 0; v < 8; v++) {
        for (unsigned x = 0; x < 8; x++) {
            double sum = 0;

            for (unsigned u = 0; u < 8; u++) {
                sum += in[v * 8 + u] * basis[x][u];
            }
            out[x * 8 + v] = sum;
        }
    }
}

static void vdec_jpeg_block(IPodClassicVDecState *s, bool chroma)
{
    static const uint8_t zigzag[64] = {
        0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,
        12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
        35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
        58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
    };
    static const uint8_t outputs[S5L8702_JPEG_BLOCKS] = {
        S5L8702_JPEG_OUT_Y, S5L8702_JPEG_OUT_Y, S5L8702_JPEG_OUT_Y2,
        S5L8702_JPEG_OUT_Y2, S5L8702_JPEG_OUT_C, S5L8702_JPEG_OUT_C,
    };
    const uint32_t *quant = s->jpeg_quant + (chroma ? 64 : 0);
    unsigned n = s->jpeg_block++;
    unsigned place = n % S5L8702_JPEG_BLOCKS;
    bool pairs = s->jpeg_mode == S5L8702_JPEG_MODE_PAIRS;
    unsigned output = !pairs ? outputs[place] :
                      s->jpeg_command & S5L8702_JPEG_COMMAND_OUT2 ?
                      S5L8702_JPEG_OUT_Y2 : S5L8702_JPEG_OUT_Y;
    /* Bit 31 is the uncached alias. */
    hwaddr in = (REG(s->mpeg4, S5L8702_MPEG4_DATA) & ~0x80000000) +
                (hwaddr)n * 256;
    hwaddr out = (REG(s->mpeg4, output) & ~0x80000000) + (place & 1) * 8;
    uint32_t coef[64];
    double freq[64], half[64], pixel[64];

    if (!address_space_read(&address_space_memory, in, MEMTXATTRS_UNSPECIFIED,
                            coef, sizeof(coef))) {
        for (unsigned i = 0; i < 64; i++) {
            freq[zigzag[i]] = (double)(int32_t)be32_to_cpu(coef[i]) *
                              (int32_t)quant[zigzag[i]];
        }
        vdec_idct_pass(freq, half);
        vdec_idct_pass(half, pixel);
        for (unsigned y = 0; y < 8; y++) {
            uint8_t row[8];

            for (unsigned x = 0; x < 8; x++) {
                row[x ^ 3] = MAX(0, MIN(255, lrint(pixel[y * 8 + x]) + 128));
            }
            address_space_write(&address_space_memory,
                                out + y * S5L8702_JPEG_STRIDE,
                                MEMTXATTRS_UNSPECIFIED, row, sizeof(row));
        }
    }
    if (place & 1) {
        REG(s->mpeg4, S5L8702_MPEG4_STATUS) |= S5L8702_MPEG4_DECODED;
        if (pairs && REG(s->mpeg4, S5L8702_MPEG4_IRQ_ENABLE) &
                     S5L8702_MPEG4_DECODED) {
            s->mpeg4_irqstat |= S5L8702_MPEG4_IRQ_DONE;
            s->pending |= S5L8702_EDGE1_MPEG4;
            vdec_update_irq(s);
        }
    }
}

static uint64_t vdec_mpeg4_read(void *opaque, hwaddr offset, unsigned size)
{
    IPodClassicVDecState *s = opaque;

    switch (offset) {
    case S5L8702_MPEG4_IRQSTAT:
        return s->mpeg4_irqstat;
    case S5L8702_MPEG4_IRQMASK:
        return s->mpeg4_irqmask;
    case S5L8702_MPEG4_REGS + S5L8702_MPEG4_STATUS:
        return REG(s->mpeg4, S5L8702_MPEG4_STATUS);
    case S5L8702_MPEG4_REGS + S5L8702_MPEG4_IRQ_ENABLE:
        return REG(s->mpeg4, S5L8702_MPEG4_IRQ_ENABLE);
    default:
        return 0;
    }
}

static void vdec_mpeg4_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    IPodClassicVDecState *s = opaque;

    vdec_trace("mpeg4", offset, value);
    if (offset == S5L8702_MPEG4_IRQSTAT) {
        s->mpeg4_irqstat &= ~value;
    } else if (offset == S5L8702_MPEG4_IRQMASK) {
        s->mpeg4_irqmask = value;
    } else if (offset == S5L8702_MPEG4_REGS + S5L8702_MPEG4_STATUS) {
        REG(s->mpeg4, S5L8702_MPEG4_STATUS) &= ~value;
    } else if (offset == S5L8702_JPEG_MODE) {
        s->jpeg_mode = value;
    } else if (offset >= S5L8702_JPEG_QUANT &&
               offset < S5L8702_JPEG_QUANT_END) {
        s->jpeg_quant[(offset - S5L8702_JPEG_QUANT) / 4] = value;
    } else if (offset == S5L8702_JPEG_COMMAND) {
        s->jpeg_command = value;
    } else if (offset == S5L8702_JPEG_BLOCK) {
        if ((s->jpeg_mode == S5L8702_JPEG_MODE_ON ||
             s->jpeg_mode == S5L8702_JPEG_MODE_PAIRS) &&
            (value & ~S5L8702_JPEG_BLOCK_CHROMA) == S5L8702_JPEG_BLOCK_GO) {
            vdec_jpeg_block(s, value & S5L8702_JPEG_BLOCK_CHROMA);
        }
    } else if (offset >= S5L8702_MPEG4_REGS &&
               offset < S5L8702_MPEG4_REGS + sizeof(s->mpeg4)) {
        REG(s->mpeg4, offset - S5L8702_MPEG4_REGS) = value;
        if (offset == S5L8702_MPEG4_REGS + S5L8702_JPEG_READER &&
            value == S5L8702_JPEG_READER_GO) {
            s->jpeg_block = 0;
        }
    } else if (offset == S5L8702_MPEG4_START &&
               value == S5L8702_MPEG4_START_GO) {
        vdec_count(s, IPOD_VIDEO_MPEG4, vdec_mpeg4_picture(s));
        timer_mod(s->mpeg4_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + VDEC_FRAME_NS);
    }
}

/* ---------------------------------------------------------------- device */

#define VDEC_OPS(name, reader, writer)              \
    static const MemoryRegionOps name = {           \
        .read = reader,                             \
        .write = writer,                            \
        .endianness = DEVICE_NATIVE_ENDIAN,         \
        .impl.min_access_size = 4,                  \
        .impl.max_access_size = 4,                  \
    }

VDEC_OPS(vdec_h264_ops, vdec_h264_read, vdec_h264_write);
VDEC_OPS(vdec_mpeg4_ops, vdec_mpeg4_read, vdec_mpeg4_write);
VDEC_OPS(vdec_edge_ops, vdec_edge_read, vdec_edge_write);

char *ipod_classic_vdec_status(IPodClassicVDecState *s)
{
    static const char *const names[] = { "none", "h264", "mpeg4" };

    return g_strdup_printf("codec=%s width=%u height=%u frames=%u missed=%u",
                           names[MIN(s->codec, ARRAY_SIZE(names) - 1)],
                           s->width, s->height, s->frames, s->missed);
}

static void ipod_classic_vdec_reset(DeviceState *dev)
{
    IPodClassicVDecState *s = IPOD_CLASSIC_VDEC(dev);

    ipod_classic_hle_video_stop();
    timer_del(s->h264_timer);
    timer_del(s->mpeg4_timer);
    memset(s->h264, 0, sizeof(s->h264));
    memset(s->mpeg4, 0, sizeof(s->mpeg4));
    s->mpeg4_irqstat = 0;
    s->mpeg4_irqmask = 0;
    s->jpeg_mode = 0;
    memset(s->jpeg_quant, 0, sizeof(s->jpeg_quant));
    s->jpeg_block = 0;
    s->jpeg_command = 0;
    memset(s->edge, 0, sizeof(s->edge));
    s->pending = 0;
    s->codec = IPOD_VIDEO_NONE;
    s->width = s->height = s->frames = s->missed = 0;
    vdec_update_irq(s);
}

static void ipod_classic_vdec_realize(DeviceState *dev, Error **errp)
{
    IPodClassicVDecState *s = IPOD_CLASSIC_VDEC(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    memory_region_init_io(&s->h264_iomem, OBJECT(s), &vdec_h264_ops, s,
                          "s5l8702.h264", S5L8702_H264_MEM_SIZE);
    memory_region_init_io(&s->mpeg4_iomem, OBJECT(s), &vdec_mpeg4_ops, s,
                          "s5l8702.mpeg4", S5L8702_MPEG4_MEM_SIZE);
    memory_region_init_io(&s->edge_iomem, OBJECT(s), &vdec_edge_ops, s,
                          "s5l8702.edgeic", S5L8702_EDGE_MEM_SIZE);
    sysbus_init_mmio(sbd, &s->h264_iomem);
    sysbus_init_mmio(sbd, &s->mpeg4_iomem);
    sysbus_init_mmio(sbd, &s->edge_iomem);
    sysbus_init_irq(sbd, &s->h264_irq);
    sysbus_init_irq(sbd, &s->mpeg4_irq);
    s->h264_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, vdec_h264_done, s);
    s->mpeg4_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, vdec_mpeg4_done, s);
}

static const VMStateDescription vmstate_ipod_classic_vdec = {
    .name = TYPE_IPOD_CLASSIC_VDEC,
    .version_id = 3,
    .minimum_version_id = 3,
    .fields = (VMStateField[]) {
        VMSTATE_UINT32_ARRAY(h264, IPodClassicVDecState,
                             S5L8702_H264_MEM_SIZE / 4),
        VMSTATE_UINT32_ARRAY(mpeg4, IPodClassicVDecState, 0x100 / 4),
        VMSTATE_UINT32(mpeg4_irqstat, IPodClassicVDecState),
        VMSTATE_UINT32(mpeg4_irqmask, IPodClassicVDecState),
        VMSTATE_UINT32(jpeg_mode, IPodClassicVDecState),
        VMSTATE_UINT32_ARRAY(jpeg_quant, IPodClassicVDecState, 2 * 64),
        VMSTATE_UINT32(jpeg_block, IPodClassicVDecState),
        VMSTATE_UINT32(jpeg_command, IPodClassicVDecState),
        VMSTATE_UINT32_ARRAY(edge, IPodClassicVDecState,
                             S5L8702_EDGE_MEM_SIZE / 4),
        VMSTATE_UINT32(pending, IPodClassicVDecState),
        VMSTATE_UINT32(codec, IPodClassicVDecState),
        VMSTATE_UINT32(width, IPodClassicVDecState),
        VMSTATE_UINT32(height, IPodClassicVDecState),
        VMSTATE_UINT32(frames, IPodClassicVDecState),
        VMSTATE_UINT32(missed, IPodClassicVDecState),
        VMSTATE_TIMER_PTR(h264_timer, IPodClassicVDecState),
        VMSTATE_TIMER_PTR(mpeg4_timer, IPodClassicVDecState),
        VMSTATE_END_OF_LIST()
    },
};

static void ipod_classic_vdec_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "S5L8702 video decoders";
    dc->realize = ipod_classic_vdec_realize;
    dc->reset = ipod_classic_vdec_reset;
    dc->vmsd = &vmstate_ipod_classic_vdec;
    dc->user_creatable = false;
}

static const TypeInfo ipod_classic_vdec_info = {
    .name          = TYPE_IPOD_CLASSIC_VDEC,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(IPodClassicVDecState),
    .class_init    = ipod_classic_vdec_class_init,
};

static void ipod_classic_vdec_register_types(void)
{
    type_register_static(&ipod_classic_vdec_info);
}

type_init(ipod_classic_vdec_register_types)
