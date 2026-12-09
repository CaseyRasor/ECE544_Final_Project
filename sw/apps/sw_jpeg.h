/**
 * @file    sw_jpeg.h
 * @brief   Baseline JPEG decoder in plain C for the MicroBlaze (the software
 *          counterpart of the link's hardware JPEG decoder).
 *
 * @date    06-Dec-2026
 * @version 1.0
 *
 * @detail
 * Decodes a baseline (SOF0, Huffman, 8-bit) JPEG with 1 or 3 components and
 * sampling factors of 1 or 2 (4:4:4, 4:2:2, 4:2:0), with or without restart
 * markers, straight into an RGB565 image.  Integer IDCT (the libjpeg "islow"
 * algorithm), chroma upsampling by replication, JFIF YCbCr -> RGB.  The
 * result is close to, but not bit-identical with, the hardware decoder.
 * No dynamic memory; not reentrant (one decode at a time).
 */
/* SPDX-License-Identifier: MIT */
#ifndef SW_JPEG_H
#define SW_JPEG_H

#include "xil_types.h"

/** Result codes (SWJPEG_OK = 0). */
enum {
    SWJPEG_OK = 0,
    SWJPEG_ERR_FORMAT,      /* not a JPEG, or a damaged marker segment */
    SWJPEG_ERR_UNSUPPORTED, /* progressive, arithmetic, 12-bit, odd sampling ... */
    SWJPEG_ERR_SIZE,        /* the image is not OutW x OutH */
    SWJPEG_ERR_DATA         /* bad Huffman code or the data ended early */
};

/** Time spent in each stage (in whatever unit Clock returns). */
typedef struct {
    u32 entropy;            /* Huffman decoding */
    u32 idct;               /* dequantise + IDCT */
    u32 color;              /* upsampling + YCbCr -> RGB565 */
} SwJpegTimes;

/**
 * Decode Data[0 .. Len-1] into Out (OutW x OutH RGB565 pixels, row-major).
 * The image must be exactly OutW x OutH.  Clock (may be NULL) is a free-
 * running counter used to fill Times (may be NULL).  Returns SWJPEG_*.
 */
int sw_jpeg_decode(const u8 *Data, u32 Len, u16 *Out, u32 OutW, u32 OutH,
                   u32 (*Clock)(void), SwJpegTimes *Times);

/** Short text for a result code. */
const char *sw_jpeg_error(int Code);

#endif /* SW_JPEG_H */
