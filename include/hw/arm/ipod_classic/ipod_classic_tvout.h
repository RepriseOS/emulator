/*
 * S5L8702 TV out: scaler 0x39100000, mixer 0x39200000, encoder 0x39300000.
 *
 * The three blocks have the addresses and the interrupt, 30, of the iPod touch
 * 2G's TV out (qemu-ios, hw/arm/ipod_touch_2g.h). The register meanings
 * come from the TV driver in Apple's 2.0.5 osos, 0x0815e3d4..0x08160050, read
 * from disassembly. "As in s5p-tv" marks a bit whose position also matches the
 * Linux driver for Samsung's later S5P TV blocks (drivers/media/platform/
 * s5p-tv). No code is taken from it.
 *
 * SDO, the encoder
 *   +0x000  bit 0 clock on, bit 1 stopped (as in s5p-tv)
 *   +0x008  bits 3..0 standard: 0 NTSC, 2 PAL. bit 4 progressive.
 *           bit 6 component output, bits 9 and 12 composite and S-Video.
 *   +0x03c  bits 3..0 the DACs, cleared by the stop path
 *   +0x280  bit 0 field interrupt pending, write 1 to clear
 *   +0x284  bit 0 masks it
 *   +0x3c4, +0x3c8  the 16:9 signal for NTSC and PAL
 *
 * MIXER
 *   +0x000  bit 0 run, bit 1 stopped, bit 2 written with every video layer
 *           change (meaning unverified)
 *   +0x004  bit 0 written by the layer order call (meaning unverified),
 *           bit 1 set for every scan mode, bit 2 PAL, bit 3 windows 0..3,
 *           bit 4 video, bit 5 window 4
 *   +0x008  video: alpha 7..0, bit 16 blend with it
 *   +0x00c  windows 0..3: alpha 7..0, format 11..8 (4 RGB565, 5 ARGB1555,
 *           6 ARGB4444, 7 ARGB8888, as in s5p-tv), bit 16 blend with the pixel
 *           alpha, bit 17 blend with alpha 7..0, bit 20 premultiplied
 *   +0x010 + k * 0xc  window k (0..3): pixels, x << 16 | y, width << 16 | height
 *   +0x040  stacking priority, four bits per window, 0 hides it (as in
 *           s5p-tv; the driver sets 15 for every shown window)
 *   +0x048  background, Y << 16 | Cb << 8 | Cr
 *   +0x050  window 4: pixels, position, size
 *   +0x0b0 + k * 0xc  the address window k is scanned from, read by the driver
 *           before it frees a surface
 *
 * SCALER, planar YUV 4:2:0 or 4:2:0 with interleaved chroma
 *   +0x000  bit 0 run, bit 1 stopped
 *   +0x028  luma, +0x02c Cb or interleaved chroma, +0x030 Cr
 *   +0x034, +0x038  second-field luma and chroma, interleaved format only
 *   +0x03c, +0x040  picture width and height
 *   +0x044  source x << 4, +0x048 source y, +0x04c and +0x050 source size
 *   +0x054, +0x058  position on the TV, +0x05c and +0x060 size on the TV
 *   +0x064, +0x068  scale steps
 *   +0x190, +0x194, +0x198  the addresses being scanned
 *   +0x3c0  bit 0 planar, +0x3c4 luma stride, +0x3c8 chroma stride
 */

#ifndef HW_ARM_IPOD_CLASSIC_TVOUT_H
#define HW_ARM_IPOD_CLASSIC_TVOUT_H

#include "hw/sysbus.h"
#include "qom/object.h"
#include "ui/console.h"

#define TYPE_IPOD_CLASSIC_TVOUT "s5l8702.tvout"
OBJECT_DECLARE_SIMPLE_TYPE(IPodClassicTVOutState, IPOD_CLASSIC_TVOUT)

/* The device id, which names the screen in QMP screendump. */
#define S5L8702_TV_ID           "tv"

#define S5L8702_TV_MEM_SIZE     0x1000
#define S5L8702_TV_NREG         (S5L8702_TV_MEM_SIZE / 4)
#define S5L8702_TV_WIDTH        720
#define S5L8702_TV_MAX_HEIGHT   576
#define S5L8702_TV_ROW          (S5L8702_TV_WIDTH + 2)  /* odd start column */

/* +0x000 of all three blocks. */
#define S5L8702_TV_RUN          0x1
#define S5L8702_TV_STOPPED      0x2

#define S5L8702_SDO_CONFIG      0x008
#define S5L8702_SDO_STD_MASK    0xf
#define S5L8702_SDO_STD_PAL     0x2
#define S5L8702_SDO_PROGRESSIVE 0x10
#define S5L8702_SDO_COMPONENT   0x40
#define S5L8702_SDO_IRQ         0x280
#define S5L8702_SDO_IRQMASK     0x284
/* Widescreen signalling, per the names in Samsung's later encoders. */
#define S5L8702_SDO_WSS525      0x3c4   /* bit 0: 16:9 */
#define S5L8702_SDO_WSS625      0x3c8   /* low 4 bits: 8 is 4:3, 7 is 16:9 */

#define S5L8702_MXR_CFG         0x004
#define S5L8702_MXR_CFG_WINDOWS 0x08
#define S5L8702_MXR_CFG_VIDEO   0x10
#define S5L8702_MXR_CFG_WINDOW4 0x20
#define S5L8702_MXR_VIDEO_CFG   0x008
#define S5L8702_MXR_VIDEO_BLEND 0x10000
#define S5L8702_MXR_WINDOW_CFG  0x00c
#define S5L8702_MXR_PIXEL_BLEND 0x10000
#define S5L8702_MXR_ALPHA_BLEND 0x20000
#define S5L8702_MXR_PREMUL      0x100000
#define S5L8702_MXR_NWINDOW     4
#define S5L8702_MXR_WINDOW_STEP 0xc
#define S5L8702_MXR_BASE0       0x010
#define S5L8702_MXR_POS0        0x014
#define S5L8702_MXR_SIZE0       0x018
#define S5L8702_MXR_PRIORITY    0x040
#define S5L8702_MXR_BACKGROUND  0x048
#define S5L8702_MXR_SCAN0       0x0b0

#define S5L8702_VP_LUMA         0x028
#define S5L8702_VP_CB           0x02c
#define S5L8702_VP_CR           0x030
#define S5L8702_VP_SRC_X        0x044
#define S5L8702_VP_SRC_Y        0x048
#define S5L8702_VP_SRC_W        0x04c
#define S5L8702_VP_SRC_H        0x050
#define S5L8702_VP_DST_X        0x054
#define S5L8702_VP_DST_Y        0x058
#define S5L8702_VP_DST_W        0x05c
#define S5L8702_VP_DST_H        0x060
#define S5L8702_VP_SCAN_LUMA    0x190
#define S5L8702_VP_SCAN_CB      0x194
#define S5L8702_VP_SCAN_CR      0x198
#define S5L8702_VP_PLANAR       0x3c0
#define S5L8702_VP_LUMA_STRIDE  0x3c4
#define S5L8702_VP_CHROMA_STRIDE 0x3c8

struct IPodClassicTVOutState {
    SysBusDevice parent_obj;

    MemoryRegion vp_iomem;
    MemoryRegion mxr_iomem;
    MemoryRegion sdo_iomem;
    qemu_irq irq;
    QEMUTimer *field_timer;
    QemuConsole *con;

    uint32_t vp[S5L8702_TV_NREG];
    uint32_t mxr[S5L8702_TV_NREG];
    uint32_t sdo[S5L8702_TV_NREG];
    int64_t next_field;     /* virtual time of the next field interrupt */
    uint32_t fields;        /* since the encoder last started */
    bool cable;                 /* a TV is connected, set from outside */

    /* Host side, rebuilt on every refresh. */
    unsigned shown_width;   /* of the surface on the console, 0 for none */
    unsigned shown_height;
    uint32_t frame[S5L8702_TV_WIDTH * S5L8702_TV_MAX_HEIGHT];
    uint8_t rowbuf[S5L8702_TV_ROW * 4];
};

/* `key=value` pairs for the machine's tv-status property. */
char *ipod_classic_tvout_status(IPodClassicTVOutState *s);

#endif
