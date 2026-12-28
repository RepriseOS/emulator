/*
 * Video frames for the decoder blocks (ipod_classic_vdec.c), decoded on the
 * host by the ffmpeg program. See ipod_classic_hle_video.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef IPOD_CLASSIC_HLE_VIDEO_H
#define IPOD_CLASSIC_HLE_VIDEO_H

typedef enum {
    IPOD_VIDEO_NONE,
    IPOD_VIDEO_H264,
    IPOD_VIDEO_MPEG4,
} IPodVideoCodec;

/* Planar 4:2:0, rows packed; chroma rows are (width + 1) / 2 bytes. */
typedef struct {
    uint32_t sample;        /* number in the file, from 0 */
    unsigned width, height;
    const uint8_t *y, *cb, *cr;
} IPodVideoFrame;

/*
 * The picture that `data`, a piece of compressed stream from a video file on
 * the guest's disk, decodes to. Call with the BQL held; guest time stands
 * still while the decoder catches up. NULL when the bytes are in no video file
 * or ffmpeg does not deliver. The frame is valid until the next call.
 */
const IPodVideoFrame *ipod_classic_hle_video_frame(IPodVideoCodec codec,
                                                   const uint8_t *data,
                                                   size_t len);

/* Stop the running ffmpeg, if any. */
void ipod_classic_hle_video_stop(void);

#endif
