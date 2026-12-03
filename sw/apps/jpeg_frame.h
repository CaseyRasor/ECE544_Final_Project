#ifndef JPEG_FRAME_H
#define JPEG_FRAME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define JPEG_FRAME_WIDTH 320U
#define JPEG_FRAME_HEIGHT 320U
#define JPEG_FRAME_MAX_BYTES (JPEG_FRAME_WIDTH * JPEG_FRAME_HEIGHT * 3U)

/* Decode a baseline 4:2:0 image into a 320x320 raster of native RGB565 words. */
bool jpeg_frame_decode(const uint8_t *data, size_t size, uint16_t *pixels);

#endif
