/*
 * S5L8702 TV out. Register map: ipod_classic_tvout.h.
 *
 * The encoder's clock bit starts and stops the TV signal. While it runs, a
 * field interrupt comes at 59.94 Hz (NTSC) or 50 Hz (PAL) and the scan
 * addresses take the values the guest last wrote; the driver frees a surface
 * only once they have moved on.
 *
 * The picture is a second console with the device id "tv". It has a surface
 * while the encoder runs and a cable is in, and a placeholder otherwise, which
 * makes the SDL front end open and close its window. The cable only decides
 * that: how the firmware learns of it is up to tools/ipodvm. It is composed at 720 x 480 or
 * 720 x 576 and shown with square pixels: 640 x 480 or 768 x 576, and 854 x 480
 * or 1024 x 576 when the signal tells the TV to show it at 16:9.
 *
 * Model choices, none measured on hardware: whole frames, so no interlacing;
 * nearest-neighbour scaling of the video; windows above the video whatever
 * mixer CFG bit 0 says; a window with priority 0 is hidden, as in Samsung's
 * later mixers; a window's stride is its width. The filter, colour
 * matrix and signal registers are stored and have no effect. Window 4 is not
 * drawn: no register gives its format.
 *
 * TVTRACE=1 prints every register write.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "exec/address-spaces.h"
#include "hw/irq.h"
#include "hw/arm/ipod_classic/ipod_classic_tvout.h"
#include "migration/vmstate.h"

#define REG(block, offset) ((block)[(offset) >> 2])

static bool tv_trace_on(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("TVTRACE");
        on = e && *e && *e != '0';
    }
    return on;
}

static bool tv_running(IPodClassicTVOutState *s)
{
    return s->sdo[0] & S5L8702_TV_RUN;
}

static bool tv_pal(IPodClassicTVOutState *s)
{
    return (REG(s->sdo, S5L8702_SDO_CONFIG) & S5L8702_SDO_STD_MASK) ==
           S5L8702_SDO_STD_PAL;
}

static unsigned tv_height(IPodClassicTVOutState *s)
{
    return tv_pal(s) ? 576 : 480;
}

static bool tv_wide(IPodClassicTVOutState *s)
{
    return tv_pal(s) ? (REG(s->sdo, S5L8702_SDO_WSS625) & 0xf) == 7 :
                       REG(s->sdo, S5L8702_SDO_WSS525) & 1;
}

/* ---------------------------------------------------------------- fields */

static int64_t tv_field_ns(IPodClassicTVOutState *s)
{
    return tv_pal(s) ? 20000000 : 16683333;
}

static void tv_update_irq(IPodClassicTVOutState *s)
{
    qemu_set_irq(s->irq, REG(s->sdo, S5L8702_SDO_IRQ) & 1 &
                         ~REG(s->sdo, S5L8702_SDO_IRQMASK));
}

static void tv_latch_addresses(IPodClassicTVOutState *s)
{
    for (int k = 0; k < S5L8702_MXR_NWINDOW; k++) {
        REG(s->mxr, S5L8702_MXR_SCAN0 + k * S5L8702_MXR_WINDOW_STEP) =
            REG(s->mxr, S5L8702_MXR_BASE0 + k * S5L8702_MXR_WINDOW_STEP);
    }
    REG(s->vp, S5L8702_VP_SCAN_LUMA) = REG(s->vp, S5L8702_VP_LUMA);
    REG(s->vp, S5L8702_VP_SCAN_CB) = REG(s->vp, S5L8702_VP_CB);
    REG(s->vp, S5L8702_VP_SCAN_CR) = REG(s->vp, S5L8702_VP_CR);
}

static void tv_field(void *opaque)
{
    IPodClassicTVOutState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    s->fields++;
    tv_latch_addresses(s);
    REG(s->sdo, S5L8702_SDO_IRQ) |= 1;
    tv_update_irq(s);

    /* A late timer drops the fields it missed. */
    s->next_field += tv_field_ns(s);
    if (s->next_field <= now) {
        s->next_field = now + tv_field_ns(s);
    }
    timer_mod(s->field_timer, s->next_field);
}

/* ------------------------------------------------------------- registers */

/* +0x000 of each block: "stopped" is the inverse of the run bit. */
static uint32_t tv_run_word(uint32_t value)
{
    return (value & ~S5L8702_TV_STOPPED) |
           (value & S5L8702_TV_RUN ? 0 : S5L8702_TV_STOPPED);
}

static void tv_trace(const char *block, hwaddr offset, uint32_t value)
{
    if (tv_trace_on()) {
        fprintf(stderr, "TVTRACE %s +0x%03" HWADDR_PRIx " = 0x%08x\n", block,
                offset, value);
    }
}

static uint64_t tv_plain_read(void *opaque, hwaddr offset, unsigned size)
{
    uint32_t *block = opaque;

    return offset ? REG(block, offset) : tv_run_word(block[0]);
}

static void tv_vp_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size)
{
    tv_trace("vp", offset, value);
    REG((uint32_t *)opaque, offset) = value;
}

static void tv_mxr_write(void *opaque, hwaddr offset, uint64_t value,
                         unsigned size)
{
    tv_trace("mxr", offset, value);
    REG((uint32_t *)opaque, offset) = value;
}

static uint64_t tv_sdo_read(void *opaque, hwaddr offset, unsigned size)
{
    IPodClassicTVOutState *s = opaque;

    return tv_plain_read(s->sdo, offset, size);
}

static void tv_sdo_write(void *opaque, hwaddr offset, uint64_t value,
                         unsigned size)
{
    IPodClassicTVOutState *s = opaque;
    bool was_running = tv_running(s);

    tv_trace("sdo", offset, value);
    if (offset == S5L8702_SDO_IRQ) {
        REG(s->sdo, offset) &= ~value;
    } else {
        REG(s->sdo, offset) = value;
    }
    if (offset == S5L8702_SDO_IRQ || offset == S5L8702_SDO_IRQMASK) {
        tv_update_irq(s);
    }

    if (tv_running(s) && !was_running) {
        s->fields = 0;
        s->next_field = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + tv_field_ns(s);
        timer_mod(s->field_timer, s->next_field);
    } else if (!tv_running(s) && was_running) {
        timer_del(s->field_timer);
    }
}

#define TV_OPS(name, reader, writer)                \
    static const MemoryRegionOps name = {           \
        .read = reader,                             \
        .write = writer,                            \
        .endianness = DEVICE_NATIVE_ENDIAN,         \
        .valid.min_access_size = 4,                 \
        .valid.max_access_size = 4,                 \
    }

TV_OPS(tv_vp_ops, tv_plain_read, tv_vp_write);
TV_OPS(tv_mxr_ops, tv_plain_read, tv_mxr_write);
TV_OPS(tv_sdo_ops, tv_sdo_read, tv_sdo_write);

/* --------------------------------------------------------------- picture */

static uint32_t tv_rgb(int r, int g, int b)
{
    return MIN(MAX(r, 0), 255) << 16 | MIN(MAX(g, 0), 255) << 8 |
           MIN(MAX(b, 0), 255);
}

/* Limited-range BT.601, as ipod_classic_disp.c reads the same surfaces. */
static uint32_t tv_yuv(int y, int cb, int cr)
{
    int l = 76284 * (y - 16);

    return tv_rgb((l + 104595 * (cr - 128)) >> 16,
                  (l - 25690 * (cb - 128) - 53281 * (cr - 128)) >> 16,
                  (l + 132186 * (cb - 128)) >> 16);
}

/*
 * Source over: `a` is the coverage of the pixel, `k` what its colour is
 * multiplied by (`a`, or the global alpha alone for premultiplied pixels).
 */
static uint32_t tv_blend(uint32_t under, unsigned r, unsigned g, unsigned b,
                         unsigned a, unsigned k)
{
    unsigned n = 255 - a;

    return tv_rgb((r * k + ((under >> 16) & 0xff) * n) / 255,
                  (g * k + ((under >> 8) & 0xff) * n) / 255,
                  (b * k + (under & 0xff) * n) / 255);
}

static void tv_draw_video(IPodClassicTVOutState *s, int height)
{
    uint32_t *r = s->vp;
    uint32_t luma = REG(r, S5L8702_VP_SCAN_LUMA);
    uint32_t cb = REG(r, S5L8702_VP_SCAN_CB);
    uint32_t cr = REG(r, S5L8702_VP_SCAN_CR);
    uint32_t cfg = REG(s->mxr, S5L8702_MXR_VIDEO_CFG);
    unsigned alpha = cfg & S5L8702_MXR_VIDEO_BLEND ? cfg & 0xff : 255;
    bool planar = REG(r, S5L8702_VP_PLANAR) & 1;
    unsigned ystride = REG(r, S5L8702_VP_LUMA_STRIDE) & 0xffff;
    unsigned cstride = REG(r, S5L8702_VP_CHROMA_STRIDE) & 0xffff;
    int sx = (REG(r, S5L8702_VP_SRC_X) >> 4) & 0x7ff;
    int sy = REG(r, S5L8702_VP_SRC_Y) & 0x7ff;
    int sw = REG(r, S5L8702_VP_SRC_W) & 0x7ff;
    int sh = REG(r, S5L8702_VP_SRC_H) & 0x7ff;
    int x = REG(r, S5L8702_VP_DST_X) & 0x7ff;
    int y = REG(r, S5L8702_VP_DST_Y) & 0x7ff;
    int w = REG(r, S5L8702_VP_DST_W) & 0x7ff;
    int h = REG(r, S5L8702_VP_DST_H) & 0x7ff;
    uint8_t *yrow = s->rowbuf;
    uint8_t *cbrow = yrow + S5L8702_TV_ROW;
    uint8_t *crrow = cbrow + S5L8702_TV_ROW;
    /* Chroma starts on an even column; interleaved pairs keep the byte count. */
    int cx = planar ? sx / 2 : sx & ~1;

    if (!(r[0] & S5L8702_TV_RUN) || !luma || !sw || !sh || !w || !h ||
        !(REG(s->mxr, S5L8702_MXR_CFG) & S5L8702_MXR_CFG_VIDEO)) {
        return;
    }
    /* A source wider than the TV is cut. */
    int visible = MIN(sw, S5L8702_TV_WIDTH);

    for (int dy = 0; dy < h && y + dy < height; dy++) {
        int row = sy + dy * sh / h;
        uint32_t *out = s->frame + (y + dy) * S5L8702_TV_WIDTH;
        size_t cbytes = planar ? visible / 2 + 1 : visible + 2;

        address_space_read(&address_space_memory,
                           luma + (hwaddr)row * ystride + sx,
                           MEMTXATTRS_UNSPECIFIED, yrow, visible);
        address_space_read(&address_space_memory,
                           cb + (hwaddr)(row / 2) * cstride + cx,
                           MEMTXATTRS_UNSPECIFIED, cbrow, cbytes);
        if (planar) {
            address_space_read(&address_space_memory,
                               cr + (hwaddr)(row / 2) * cstride + cx,
                               MEMTXATTRS_UNSPECIFIED, crrow, cbytes);
        }
        for (int dx = 0; dx < w && x + dx < S5L8702_TV_WIDTH; dx++) {
            int col = dx * sw / w;
            int c = ((sx & 1) + col) / 2;
            uint32_t p;

            if (col >= visible) {
                break;
            }
            p = planar ? tv_yuv(yrow[col], cbrow[c], crrow[c])
                       : tv_yuv(yrow[col], cbrow[c * 2], cbrow[c * 2 + 1]);
            out[x + dx] = alpha == 255 ? p :
                tv_blend(out[x + dx], p >> 16, (p >> 8) & 0xff, p & 0xff,
                         alpha, alpha);
        }
    }
}

static unsigned tv_window_priority(IPodClassicTVOutState *s, int k)
{
    return (REG(s->mxr, S5L8702_MXR_PRIORITY) >> (k * 4)) & 0xf;
}

static bool tv_window_on(IPodClassicTVOutState *s, int k)
{
    hwaddr base = k * S5L8702_MXR_WINDOW_STEP;
    uint32_t size = REG(s->mxr, S5L8702_MXR_SIZE0 + base);

    return (REG(s->mxr, S5L8702_MXR_CFG) & S5L8702_MXR_CFG_WINDOWS) &&
           tv_window_priority(s, k) &&
           REG(s->mxr, S5L8702_MXR_SCAN0 + base) && (size >> 16) &&
           (size & 0xffff);
}

static void tv_draw_window(IPodClassicTVOutState *s, int k, int height)
{
    hwaddr base = k * S5L8702_MXR_WINDOW_STEP;
    uint32_t cfg = REG(s->mxr, S5L8702_MXR_WINDOW_CFG);
    uint32_t src = REG(s->mxr, S5L8702_MXR_SCAN0 + base);
    uint32_t pos = REG(s->mxr, S5L8702_MXR_POS0 + base);
    uint32_t size = REG(s->mxr, S5L8702_MXR_SIZE0 + base);
    int x = (int16_t)(pos >> 16), y = (int16_t)pos;
    int w = size >> 16, h = size & 0xffff;
    unsigned fmt = (cfg >> 8) & 0xf;
    unsigned bpp = fmt == 7 ? 4 : 2;
    unsigned global = cfg & S5L8702_MXR_ALPHA_BLEND ? cfg & 0xff : 255;
    int x0 = MAX(x, 0), x1 = MIN(x + w, S5L8702_TV_WIDTH);

    if (!tv_window_on(s, k) || x0 >= x1) {
        return;
    }
    if (fmt < 4 || fmt > 7) {
        qemu_log_mask(LOG_UNIMP, "s5l8702.tvout: window %d has pixel format "
                      "%u, which this model does not decode; skipped\n", k, fmt);
        return;
    }
    for (int py = MAX(y, 0); py < MIN(y + h, height); py++) {
        uint32_t *out = s->frame + py * S5L8702_TV_WIDTH;

        address_space_read(&address_space_memory,
                           src + ((hwaddr)(py - y) * w + (x0 - x)) * bpp,
                           MEMTXATTRS_UNSPECIFIED, s->rowbuf, (x1 - x0) * bpp);
        for (int px = x0; px < x1; px++) {
            const uint8_t *p = s->rowbuf + (px - x0) * bpp;
            unsigned v = p[0] | p[1] << 8;
            unsigned r, g, b, a = 255;

            switch (fmt) {
            case 4:
                r = (v >> 11) * 255 / 31;
                g = ((v >> 5) & 0x3f) * 255 / 63;
                b = (v & 0x1f) * 255 / 31;
                break;
            case 5:
                r = ((v >> 10) & 0x1f) * 255 / 31;
                g = ((v >> 5) & 0x1f) * 255 / 31;
                b = (v & 0x1f) * 255 / 31;
                a = v >> 15 ? 255 : 0;
                break;
            case 6:
                r = ((v >> 8) & 0xf) * 17;
                g = ((v >> 4) & 0xf) * 17;
                b = (v & 0xf) * 17;
                a = (v >> 12) * 17;
                break;
            default:
                r = p[2];
                g = p[1];
                b = p[0];
                a = p[3];
                break;
            }
            if (!(cfg & S5L8702_MXR_PIXEL_BLEND)) {
                a = 255;
            }
            a = a * global / 255;
            out[px] = tv_blend(out[px], r, g, b, a,
                               cfg & S5L8702_MXR_PREMUL ? global : a);
        }
    }
}

static void tv_compose(IPodClassicTVOutState *s, int height)
{
    uint32_t bg = REG(s->mxr, S5L8702_MXR_BACKGROUND);
    uint32_t fill = tv_yuv((bg >> 16) & 0xff, (bg >> 8) & 0xff, bg & 0xff);

    for (int i = 0; i < S5L8702_TV_WIDTH * height; i++) {
        s->frame[i] = fill;
    }
    if (!(s->mxr[0] & S5L8702_TV_RUN)) {
        return;
    }
    tv_draw_video(s, height);
    if (REG(s->mxr, S5L8702_MXR_CFG) & S5L8702_MXR_CFG_WINDOW4) {
        qemu_log_mask(LOG_UNIMP, "s5l8702.tvout: window 4 is on; not drawn\n");
    }
    for (unsigned p = 1; p < 16; p++) {
        for (int k = 0; k < S5L8702_MXR_NWINDOW; k++) {
            if (tv_window_priority(s, k) == p) {
                tv_draw_window(s, k, height);
            }
        }
    }
}

/* Stretch a 720-pixel row to `width` square pixels, blending neighbours. */
static void tv_scale_row(uint32_t *out, unsigned width, const uint32_t *in)
{
    for (unsigned i = 0; i < width; i++) {
        unsigned at = i * (S5L8702_TV_WIDTH - 1) * 256 / (width - 1);
        unsigned n = at >> 8, f = at & 0xff;
        uint32_t a = in[n], b = in[MIN(n + 1, S5L8702_TV_WIDTH - 1)];
        uint32_t rb = ((a & 0xff00ff) * (256 - f) + (b & 0xff00ff) * f) >> 8;
        uint32_t g = ((a & 0xff00) * (256 - f) + (b & 0xff00) * f) >> 8;

        out[i] = (rb & 0xff00ff) | (g & 0xff00);
    }
}

static void tv_gfx_update(void *opaque)
{
    IPodClassicTVOutState *s = opaque;
    unsigned height = tv_running(s) && s->cable ? tv_height(s) : 0;
    unsigned width = tv_wide(s) ? (height * 16 / 9 + 1) & ~1 : height * 4 / 3;
    DisplaySurface *surface;

    width = height ? width : 0;
    if (width != s->shown_width || height != s->shown_height) {
        s->shown_width = width;
        s->shown_height = height;
        dpy_gfx_replace_surface(s->con, height ?
                                qemu_create_displaysurface(width, height) :
                                NULL);
    }
    if (!height) {
        return;
    }
    surface = qemu_console_surface(s->con);
    tv_compose(s, height);
    for (unsigned y = 0; y < height; y++) {
        tv_scale_row((uint32_t *)((uint8_t *)surface_data(surface) +
                                  y * surface_stride(surface)),
                     width, s->frame + y * S5L8702_TV_WIDTH);
    }
    dpy_gfx_update_full(s->con);
}

static const GraphicHwOps tv_gfx_ops = {
    .gfx_update = tv_gfx_update,
};

char *ipod_classic_tvout_status(IPodClassicTVOutState *s)
{
    uint32_t config = REG(s->sdo, S5L8702_SDO_CONFIG);
    g_autoptr(GString) layers = g_string_new("");

    if (tv_running(s)) {
        if ((s->vp[0] & S5L8702_TV_RUN) &&
            (REG(s->mxr, S5L8702_MXR_CFG) & S5L8702_MXR_CFG_VIDEO)) {
            g_string_append(layers, "video,");
        }
        for (int k = 0; k < S5L8702_MXR_NWINDOW; k++) {
            if (tv_window_on(s, k)) {
                g_string_append_printf(layers, "%d,", k);
            }
        }
    }
    if (layers->len) {
        g_string_truncate(layers, layers->len - 1);
    }
    return g_strdup_printf("cable=%d running=%d standard=%s output=%s scan=%s "
                           "aspect=%s "
                           "fields=%u layers=%s", s->cable, tv_running(s),
                           tv_pal(s) ? "pal" : "ntsc",
                           config & S5L8702_SDO_COMPONENT ? "component" :
                                                            "composite/s-video",
                           config & S5L8702_SDO_PROGRESSIVE ? "progressive" :
                                                              "interlaced",
                           tv_wide(s) ? "16:9" : "4:3",
                           s->fields, layers->len ? layers->str : "none");
}

/* ---------------------------------------------------------------- device */

static void ipod_classic_tvout_reset(DeviceState *dev)
{
    IPodClassicTVOutState *s = IPOD_CLASSIC_TVOUT(dev);

    /* Reset values are not known. Zero reads as three stopped blocks. */
    memset(s->vp, 0, sizeof(s->vp));
    memset(s->mxr, 0, sizeof(s->mxr));
    memset(s->sdo, 0, sizeof(s->sdo));
    s->next_field = 0;
    s->fields = 0;
    timer_del(s->field_timer);
    qemu_irq_lower(s->irq);
}

static void ipod_classic_tvout_realize(DeviceState *dev, Error **errp)
{
    IPodClassicTVOutState *s = IPOD_CLASSIC_TVOUT(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    memory_region_init_io(&s->vp_iomem, OBJECT(s), &tv_vp_ops, s->vp,
                          "s5l8702.tv-scaler", S5L8702_TV_MEM_SIZE);
    memory_region_init_io(&s->mxr_iomem, OBJECT(s), &tv_mxr_ops, s->mxr,
                          "s5l8702.tv-mixer", S5L8702_TV_MEM_SIZE);
    memory_region_init_io(&s->sdo_iomem, OBJECT(s), &tv_sdo_ops, s,
                          "s5l8702.tv-encoder", S5L8702_TV_MEM_SIZE);
    sysbus_init_mmio(sbd, &s->vp_iomem);
    sysbus_init_mmio(sbd, &s->mxr_iomem);
    sysbus_init_mmio(sbd, &s->sdo_iomem);
    sysbus_init_irq(sbd, &s->irq);
    s->field_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, tv_field, s);
    s->con = graphic_console_init(dev, 0, &tv_gfx_ops, s);
}

static const VMStateDescription vmstate_ipod_classic_tvout = {
    .name = TYPE_IPOD_CLASSIC_TVOUT,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (VMStateField[]) {
        VMSTATE_UINT32_ARRAY(vp, IPodClassicTVOutState, S5L8702_TV_NREG),
        VMSTATE_UINT32_ARRAY(mxr, IPodClassicTVOutState, S5L8702_TV_NREG),
        VMSTATE_UINT32_ARRAY(sdo, IPodClassicTVOutState, S5L8702_TV_NREG),
        VMSTATE_INT64(next_field, IPodClassicTVOutState),
        VMSTATE_UINT32(fields, IPodClassicTVOutState),
        VMSTATE_TIMER_PTR(field_timer, IPodClassicTVOutState),
        VMSTATE_END_OF_LIST()
    },
};

static void ipod_classic_tvout_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "S5L8702 TV out";
    dc->realize = ipod_classic_tvout_realize;
    dc->reset = ipod_classic_tvout_reset;
    dc->vmsd = &vmstate_ipod_classic_tvout;
    dc->user_creatable = false;
}

static const TypeInfo ipod_classic_tvout_info = {
    .name          = TYPE_IPOD_CLASSIC_TVOUT,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(IPodClassicTVOutState),
    .class_init    = ipod_classic_tvout_class_init,
};

static void ipod_classic_tvout_register_types(void)
{
    type_register_static(&ipod_classic_tvout_info);
}

type_init(ipod_classic_tvout_register_types)
