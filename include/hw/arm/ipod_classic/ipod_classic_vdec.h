/*
 * S5L8702 video decoder blocks.
 *
 * Read from Apple's driver in the 2.0.5 osos; no other source names them.
 *
 * H.264 (driver 0x081b6ee8, registers 0x081b65c4), interrupt 35:
 *
 *   +0x000 + n*12  reference n: Y, Cb, Cr address
 *   +0x0cc..0x0d4  output: Y, Cb, Cr address
 *   +0x0d8         scratch memory
 *   +0x0dc         slice table address
 *   +0x0e0         width in macroblocks (5..0), height (13..8)
 *   +0x0e4         luma stride (9..0), chroma stride (24..16)
 *   +0x0e8         macroblocks (11..1), slices (26..16); bits 31, 27, 13, 12
 *                  and 0 are set together to start
 *   +0x0ec         bit 0 cleared during reset
 *   +0x0f0         bit 0 is tested after a frame, purpose unverified
 *   +0x0f4         status; bits 28..18 not zero after a frame: failed
 *   +0x118         constant 0x82625a00, purpose unverified
 *   +0x120..0x128  second output, used when +0x12c is 1
 *
 * The slice table has eight words per slice. Word 5 is the address of the
 * slice's data past its header, word 4 the bit it starts at, word 6 its
 * length in bytes.
 *
 * MPEG-4 (driver 0x081a6058), interrupt 45, seven sub-blocks 0x10000 apart:
 *
 *   +0x00000       interrupt status; bit 6: a frame is done
 *   +0x1000c       12 starts a frame
 *   +0x6000c       3 starts the bit reader, before that
 *   +0x60000       status; bit 1: the frame decoded
 *   +0x60018       address of the frame's data past the VOP header
 *   +0x6001c       address of its end, plus 0x103
 *   +0x6002c, 34   reference: Y, CbCr address
 *   +0x6003c, 44   output: Y, CbCr address; the stride is the width
 *   +0x6006c       width in macroblocks (21..16), height (5..0)
 *
 * Writing ones to a status register clears it. The driver writes many more
 * registers whose purpose is unverified.
 *
 * JPEG, read from the JpegDecoder module of Apple's 2.0.5 boot loader.
 * Software reads the Huffman codes. The block turns coefficients into samples.
 * It takes 16x16 macroblocks of 4:2:0. The loader polls for the result.
 *
 *   +0x00010       0x100 selects this mode
 *   +0x41200       quantisation table for Y, 64 words in row order
 *   +0x41300       the one for Cb and Cr
 *   +0x41800       starts a block: 0x20341, and bit 19 for the second table
 *   +0x41808       bit 1: busy with a block
 *   +0x50014       bit 16: busy with a command written to +0x5000c
 *   +0x60000       bit 1: a pair of blocks is done
 *   +0x60018       address of the coefficients: blocks Y Y Y Y Cb Cr, each 64
 *                  big-endian words in zigzag order. +0x6000c = 3 starts there
 *   +0x6002c, 3c   output: upper and lower eight rows of Y
 *   +0x6004c       output: eight rows of Cb, and of Cr eight bytes further
 *
 * The rows are 32 bytes apart. Every four bytes of them are in reverse order.
 *
 * The osos (0x08090d50) decodes two blocks at a time, with an interrupt after
 * each pair:
 *
 *   +0x00004       bit 6: interrupt when a pair is done, with bit 1 of +0x60004
 *   +0x00010       0x10100 selects this mode
 *   +0x5000c       0x80 before a pair. Bit 30 picks the output address:
 *                  +0x6002c when clear, +0x6003c when set
 *   +0x60004       bit 1: see +0x00004
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef IPOD_CLASSIC_VDEC_H
#define IPOD_CLASSIC_VDEC_H

#include "hw/sysbus.h"
#include "qom/object.h"
#include "hw/arm/ipod_classic/ipod_classic_hle_video.h"

#define TYPE_IPOD_CLASSIC_VDEC "ipod-classic.vdec"
OBJECT_DECLARE_SIMPLE_TYPE(IPodClassicVDecState, IPOD_CLASSIC_VDEC)

#define S5L8702_H264_MEM_SIZE   0x1000
#define S5L8702_H264_OUT_Y      0x0cc
#define S5L8702_H264_SLICES     0x0dc
#define S5L8702_H264_SIZE       0x0e0
#define S5L8702_H264_STRIDE     0x0e4
#define S5L8702_H264_START      0x0e8
#define S5L8702_H264_START_BITS 0x88000001
#define S5L8702_H264_STATUS     0x0f4
#define S5L8702_H264_OUT2_Y     0x120
#define S5L8702_H264_OUT2_ON    0x12c

#define S5L8702_MPEG4_MEM_SIZE  0x70000
#define S5L8702_MPEG4_IRQSTAT   0x00000
#define S5L8702_MPEG4_IRQ_DONE  (1u << 6)
#define S5L8702_MPEG4_IRQMASK   0x00004 /* the handler of the osos reads it */
#define S5L8702_MPEG4_START     0x1000c
#define S5L8702_MPEG4_START_GO  12
#define S5L8702_MPEG4_REGS      0x60000 /* the sub-block that is kept */
#define S5L8702_MPEG4_STATUS    0x000
#define S5L8702_MPEG4_DECODED   (1u << 1)
#define S5L8702_MPEG4_IRQ_ENABLE 0x004  /* bits of STATUS */
#define S5L8702_MPEG4_DATA      0x018
#define S5L8702_MPEG4_DATA_END  0x01c
#define S5L8702_MPEG4_OUT_Y     0x03c
#define S5L8702_MPEG4_OUT_CBCR  0x044
#define S5L8702_MPEG4_SIZE      0x06c

#define S5L8702_JPEG_MODE       0x00010
#define S5L8702_JPEG_MODE_ON    0x100
#define S5L8702_JPEG_MODE_PAIRS 0x10100 /* the osos */
#define S5L8702_JPEG_COMMAND    0x5000c
#define S5L8702_JPEG_COMMAND_OUT2 (1u << 30)
#define S5L8702_JPEG_QUANT      0x41200 /* two tables */
#define S5L8702_JPEG_QUANT_END  0x41400
#define S5L8702_JPEG_BLOCK      0x41800
#define S5L8702_JPEG_BLOCK_GO   0x00020341
#define S5L8702_JPEG_BLOCK_CHROMA (1u << 19)
#define S5L8702_JPEG_READER     0x00c
#define S5L8702_JPEG_READER_GO  3
#define S5L8702_JPEG_OUT_Y      0x02c
#define S5L8702_JPEG_OUT_Y2     0x03c
#define S5L8702_JPEG_OUT_C      0x04c
#define S5L8702_JPEG_STRIDE     32
#define S5L8702_JPEG_BLOCKS     6       /* per macroblock */

/*
 * Edge interrupts of VIC1, at 0x38E02000: +0x04 enables a line, writing its
 * bit to +0x0c acknowledges it. Only the decoders' lines are modelled.
 */
#define S5L8702_EDGE_MEM_SIZE   0x1000
#define S5L8702_EDGE1_ACK       0x00c
#define S5L8702_EDGE1_H264      (1u << 3)
#define S5L8702_EDGE1_MPEG4     (1u << 13)

struct IPodClassicVDecState {
    SysBusDevice parent_obj;

    MemoryRegion h264_iomem;
    MemoryRegion mpeg4_iomem;
    MemoryRegion edge_iomem;
    qemu_irq h264_irq;
    qemu_irq mpeg4_irq;
    QEMUTimer *h264_timer;
    QEMUTimer *mpeg4_timer;

    uint32_t h264[S5L8702_H264_MEM_SIZE / 4];
    uint32_t mpeg4[0x100 / 4];  /* sub-block at +0x60000 */
    uint32_t mpeg4_irqstat;
    uint32_t mpeg4_irqmask;
    uint32_t jpeg_mode;
    uint32_t jpeg_quant[2 * 64];
    uint32_t jpeg_block;    /* index of the next block */
    uint32_t jpeg_command;
    uint32_t edge[S5L8702_EDGE_MEM_SIZE / 4];
    uint32_t pending;       /* latched edge interrupts, VIC1 bits */

    /* For video-status. */
    uint32_t codec;         /* IPodVideoCodec of the last frame */
    uint32_t width, height;
    uint32_t frames;        /* pictures written */
    uint32_t missed;        /* frames completed without a picture */
};

/* `key=value` pairs for the machine's video-status property. */
char *ipod_classic_vdec_status(IPodClassicVDecState *s);

#endif
