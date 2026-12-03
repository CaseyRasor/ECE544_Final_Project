#include "jpeg_frame.h"
#include "tjpgd/tjpgd.h"

typedef struct {
    const uint8_t *next;
    size_t remaining;
    uint16_t *pixels;
} JpegInput;

/* Validate the exact frame and scan layout used by the browser encoder.
 * TJpgDec handles the tables and entropy decoding after this check. */
static bool jpeg_layout_valid(const uint8_t *data, size_t size)
{
    static const uint8_t frame[] = {
        8, JPEG_FRAME_HEIGHT >> 8, JPEG_FRAME_HEIGHT & 0xFFU,
        JPEG_FRAME_WIDTH >> 8, JPEG_FRAME_WIDTH & 0xFFU, 3,
    };
    static const uint8_t scan[] = {3, 1, 0x00, 2, 0x11, 3, 0x11, 0, 63, 0};
    if (size < 4U || size > JPEG_FRAME_MAX_BYTES || data[0] != 0xFF || data[1] != 0xD8 ||
        data[size - 2U] != 0xFF || data[size - 1U] != 0xD9) return false;

    bool frame_seen = false;
    for (size_t offset = 2U; size - offset >= 4U;) {
        const uint8_t *segment = data + offset;
        const uint8_t marker = segment[1];
        const size_t length = (size_t)segment[2] << 8 | segment[3];
        if (segment[0] != 0xFF || length <= 2U || length > size - offset - 2U) return false;
        offset += 2U + length;
        if (marker == 0xC0) {
            if (frame_seen || length != 17U || memcmp(segment + 4, frame, sizeof(frame)) != 0 ||
                segment[10] != 1 || segment[11] != 0x22 ||
                segment[13] != 2 || segment[14] != 0x11 ||
                segment[16] != 3 || segment[17] != 0x11) return false;
            frame_seen = true;
        } else if (marker == 0xDA) {
            if (!frame_seen || length != sizeof(scan) + 2U ||
                memcmp(segment + 4, scan, sizeof(scan)) != 0) return false;
            // Entropy data may contain stuffed FF bytes and restart markers.
            // Only the final EOI may end this single baseline scan.
            for (; offset + 1U < size; ++offset) {
                if (data[offset] != 0xFF) continue;
                const uint8_t code = data[++offset];
                if (code == 0xD9) return offset == size - 1U;
                if (code != 0 && (code < 0xD0 || code > 0xD7)) return false;
            }
            return false;
        } else if (marker != 0xDB && marker != 0xC4 && marker != 0xFE &&
                   !(marker == 0xDD && length == 4U) && (marker < 0xE0 || marker > 0xEF)) {
            return false;
        }
    }
    return false;
}

static size_t read_jpeg(JDEC *decoder, uint8_t *destination, size_t count)
{
    JpegInput *input = decoder->device;
    if (count > input->remaining) count = input->remaining;
    if (destination) memcpy(destination, input->next, count);
    input->next += count;
    input->remaining -= count;
    return count;
}

static int write_pixels(JDEC *decoder, void *bitmap, JRECT *block)
{
    JpegInput *input = decoder->device;
    const uint16_t *pixels = bitmap;
    const size_t width = block->right - block->left + 1U;
    for (unsigned row = block->top; row <= block->bottom; ++row, pixels += width)
        memcpy(input->pixels + row * JPEG_FRAME_WIDTH + block->left, pixels, width * sizeof(*pixels));
    return 1;
}

bool jpeg_frame_decode(const uint8_t *data, size_t size, uint16_t *pixels)
{
    static uint32_t work[4096U / sizeof(uint32_t)];
    if (!jpeg_layout_valid(data, size)) return false;
    JpegInput input = {data, size, pixels};
    JDEC decoder;
    return jd_prepare(&decoder, read_jpeg, work, sizeof(work), &input) == JDR_OK &&
           jd_decomp(&decoder, write_pixels, 0) == JDR_OK;
}
