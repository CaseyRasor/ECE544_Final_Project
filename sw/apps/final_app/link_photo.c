/**
 * @file    link_photo.c
 * @brief   Link task helpers: receiving and classifying Wi-Fi photos (RGB565,
 *          RGB888, JPEG).
 *
 * @author    Casey Rasor and Claude
 * @copyright Copyright (c) 2026 Casey Rasor
 * @license   MIT
 *
 * @date    10-Dec-2026
 * @version 1.0
 *
 * @detail
 * Run by LinkTask while it holds gPipelineMutex.
 *
 * A photo: the demo switches are read (read_mode), the ESP32 sends the image
 * through the SPI link, the link's hardware CRC-32 and downscaler (or the
 * JPEG decoder) work on it as it arrives and load the CNN input, the CNN
 * starts the moment the last byte is in, the picture is drawn while the CNN
 * runs, and cnn_result() shows and sends the class.
 *
 * DEMO SWITCHES for photos (up = the slow version):
 *   SW0   software CNN on the MicroBlaze instead of the hardware CNN
 *   SW1   single-line SPI from the ESP32 instead of quad
 *   SW2   software JPEG decoder (sw_jpeg.c) instead of the link's hardware
 *         decoder; the CNN input is then downscaled in software too
 *   SW3   MicroBlaze caches off (very slow)
 *   SW13  LCD SPI clock 25 MHz instead of 50
 */
/* SPDX-License-Identifier: MIT */

#include <string.h>
#include "app.h"
#include "MBWB_ESPSPI.h"
#include "MBWB_HW.h"
#include "sw_jpeg.h"

static u32 row_words[IMG_ROW_BYTES / 4U];               /* one row off the wire */
#define    row_bytes ((u8 *)row_words)                  /* same row as bytes */
static u16 row_px[IMG_W] __attribute__((aligned(4)));   /* streaming: one LCD row */
static u32 jpeg_file[JPEG_MAX_BYTES / 4U + 1U];         /* SW2 up: the JPEG for sw_jpeg */

/**
 * @brief img_row()
 *
 * Where image row `row` goes in RGB565: the frame buffer, or the one-row
 * buffer that is written to the LCD straight away (streaming).
 */
static inline u16 *img_row(u32 row)
{
    return mode.buffered ? &frame[row * IMG_W] : row_px;
}

/**
 * @brief photo_begin()
 *
 * A photo: let queued video finish (it owns the LCD and the frame buffers),
 * then receive into frames[0].
 */
static void photo_begin(void)
{
    video_display_wait(&video_display);
    frame = frames[0];
    video_layout = false;
}

/**
 * @brief read_mode()
 *
 * Read the demo switches, show them on the LEDs and apply them.
 */
static void read_mode(u32 index)
{
    u16 sw = BoardIo_Switches() & SW_MODES;

    mode.sw         = sw;
    mode.buffered   = true;             /* the fast settings, no switch any more */
    mode.fifo_words = true;
    mode.crc4       = true;
    mode.down_fast  = true;
    mode.hw_crc     = true;
    mode.hw_down    = true;
    mode.lcd_fast   = (sw & SW_LCD_SLOW) == 0U;
    mode.caches     = (sw & SW_NO_CACHE) == 0U;
    mode.quad       = (sw & SW_SINGLE) == 0U;
    mode.soft_cnn   = (sw & SW_SOFT_CNN) != 0U;
    mode.soft_jpeg  = (sw & SW_SOFT_JPEG) != 0U;
    BoardIo_SetLeds(sw);

    if (lcd_ok) MBWB_LCD_setClockDivider(mode.lcd_fast ? LCD_CLKDIV : LCD_CLKDIV_SLOW);
    caches_apply(mode.caches);

    Console_Printf("[img %lu] modes: %s CNN (SW0), SPI %s (SW1), %s JPEG (SW2), caches %s (SW3), "
                   "LCD %s MHz (SW13)\r\n",
                   (unsigned long)index,
                   mode.soft_cnn ? "software" : "hardware",
                   mode.quad ? "quad offered" : "single-line",
                   mode.soft_jpeg ? "software" : "hardware",
                   mode.caches ? "on" : "off",
                   mode.lcd_fast ? "50" : "25");
}

/* -------------------------------------------------------------------------- */
/*  RGB565 / RGB888 photos                                                    */
/* -------------------------------------------------------------------------- */

/***** receive_image() - receives a raw RGB565 / RGB888 photo, classifies it and shows the result *****/
void receive_image(u32 index, u32 label, u32 depth)
{
    /* Bytes per row on the wire: 640 (RGB565) or 960 (RGB888), no padding. */
    const u32 row_length = IMG_W * (depth == 24U ? 3U : 2U);
    u32 crc = 0xFFFFFFFFU;
    u32 got = 0;
    u32 row;
    bool ok = true;
    Str s;

    Console_Printf("[img %lu] receiving (expected %s)...\r\n", (unsigned long)index,
                   (label < 4U) ? class_names[label] : "?");
    photo_begin();
    read_mode(index);

    /* Side panels first: once the window is set, only pixels may follow. */
    lcd_top(index, label);
    lcd_bottom_state("rx...", LCD_BUSY);
    if (lcd_ok && !mode.buffered) {
        MBWB_LCD_setWindow((u32)LCD_IMG_X, (u32)LCD_IMG_Y,
                           (u32)LCD_IMG_X + IMG_W - 1U, (u32)LCD_IMG_Y + IMG_H - 1U);
    }
    cnn_downscale_reset();
    memset(&rx_t, 0, sizeof(rx_t));
    if (cnn_ok) Cnn_Abort();
    /* Hardware CRC and downscaler restart before the first byte; the
     * downscaler writes the CNN input itself (after the ABORT). */
    const bool hw_down = mode.hw_down && cnn_ok;
    MBWB_ESPSPI_crcRestart();
    MBWB_ESPSPI_downscaleStart(hw_down, depth == 24U);

    /* Stopwatch starts as the FPGA tells the ESP32 to send the image. */
    stopwatch_init();
    const u32 xfers0 = MBWB_ESPSPI_getTransferCount();
    u32 t_start = stopwatch_now();
    set_link_status(STATUS_IDLE | STATUS_IMAGE | (mode.quad ? STATUS_QUAD : 0U));

    for (row = 0; row < IMG_H; row++) {
        /* Whole 32-bit words from the FIFO.  With the hardware CRC (and, for
         * RGB888, the hardware downscale) the raw bytes are not needed, so the
         * words come as ready-made RGB565 pixel pairs straight into the row:
         * RGB565 swapped, RGB888 converted, by the link hardware. */
        const bool words  = mode.fifo_words && depth != 24U;
        const bool pix888 = mode.fifo_words && depth == 24U && mode.hw_crc && hw_down;
        const bool pixels = (words && mode.hw_crc) || pix888;
        u16 *const row565 = img_row(row);
        if (pixels ? !read_words_exact((u32 *)row565, IMG_W / 2U,
                                       pix888 ? RD_PIX888 : RD_PIX565, &got)
            : words ? !read_words_exact(row_words, row_length / 4U, RD_WORDS, &got)
                    : !read_exact(row_bytes, row_length, &got)) {
            ok = false;
            break;
        }
        u32 ta = stopwatch_now();
        /* CRC over the raw wire bytes (row_words and row_bytes are the same row) */
        if (!mode.hw_crc)
            crc = mode.crc4 ? crc_update_words(crc, row_words, row_length / 4U)
                            : crc_update_bytes(crc, row_bytes, row_length);
        u32 tb = stopwatch_now();
        const bool draw = lcd_ok && !mode.buffered;
        u32 tc, td;
        if (pixels) {
            /* already in place; streaming: write the pairs to the LCD */
            if (draw) {
                const u32 *w = (const u32 *)row565;
                for (u32 i = 0; i < IMG_W / 2U; i++) {
                    MBWB_L_writeReg(MBWB_LCD_BASEADDR, MBWB_LCD_DATA16_REG, w[i] & 0xFFFFU);
                    MBWB_L_writeReg(MBWB_LCD_BASEADDR, MBWB_LCD_DATA16_REG, w[i] >> 16);
                }
            }
            tc = td = stopwatch_now();
            if (draw) rx_t.lcd += tc - tb;
        } else if (words) {
            /* One pass: build each pixel from the word (wire order is high
             * byte first) and, when streaming, write it straight to the LCD. */
            u16 *px = row565;
            if (draw) {
                for (u32 i = 0; i < row_length / 4U; i++) {
                    u32 w  = row_words[i];
                    u32 p0 = ((w & 0xFFU) << 8) | ((w >> 8) & 0xFFU);
                    u32 p1 = ((w >> 8) & 0xFF00U) | (w >> 24);
                    MBWB_L_writeReg(MBWB_LCD_BASEADDR, MBWB_LCD_DATA16_REG, p0);
                    MBWB_L_writeReg(MBWB_LCD_BASEADDR, MBWB_LCD_DATA16_REG, p1);
                    *px++ = (u16)p0;
                    *px++ = (u16)p1;
                }
            } else {
                for (u32 i = 0; i < row_length / 4U; i++) {
                    u32 w = row_words[i];
                    *px++ = (u16)(((w & 0xFFU) << 8) | ((w >> 8) & 0xFFU));
                    *px++ = (u16)(((w >> 8) & 0xFF00U) | (w >> 24));
                }
            }
            tc = td = stopwatch_now();
            if (draw) rx_t.lcd  += tc - tb;
            else      rx_t.swap += tc - tb;
        } else {
            if (depth == 24U) {
                /* LCD copy only: RGB888 -> RGB565.  CRC and CNN use the raw bytes. */
                for (u32 x = 0; x < IMG_W; x++) {
                    const u8 *rgb = &row_bytes[3U * x];
                    row565[x] = (u16)(((u32)(rgb[0] >> 3) << 11) |
                                      ((u32)(rgb[1] >> 2) << 5) | (rgb[2] >> 3));
                }
            } else {
                for (u32 x = 0; x < IMG_W; x++) {
                    row565[x] = (u16)((row_bytes[2U * x] << 8) | row_bytes[2U * x + 1U]);
                }
            }
            tc = stopwatch_now();
            if (draw) MBWB_LCD_writePixels(row565, IMG_W);
            td = stopwatch_now();
            rx_t.swap += tc - tb;
            rx_t.lcd  += td - tc;
        }
        /* Software downscale.  Source row phases 2 and 4 complete a CNN row:
         * send it to the CNN now, while the rest is still arriving. */
        if (!hw_down) downscale_row(row, depth, row565, row_bytes, mode.down_fast);
        u32 te = stopwatch_now();
        u32 phase = row % AREA_GROUP;
        if (!hw_down && cnn_ok && (phase == 2U || phase == 4U))
            cnn_load_row(2U * (row / AREA_GROUP) + (phase == 4U));
        u32 tf = stopwatch_now();
        rx_t.crc  += tb - ta;
        rx_t.down += te - td;
        rx_t.load += tf - te;
    }

    u32 t_rx = stopwatch_now();
    const u32 xfers = (MBWB_ESPSPI_getTransferCount() - xfers0) & 0xFFFFU;
    set_link_status(STATUS_IDLE);

    if (!ok) {
        /* Partial rows were not CRC'd; report what arrived and drop any stragglers. */
        vTaskDelay(pdMS_TO_TICKS(100));
        MBWB_ESPSPI_flushRx();
    }
    crc = mode.hw_crc ? MBWB_ESPSPI_getCrc() : ~crc;

    /* The hardware downscaler must have written the whole CNN input (the
     * CNN would refuse START otherwise).  Then stop it until the next image. */
    u32 ds_words = hw_down ? MBWB_ESPSPI_getDownscaleCount() : 0U;
    MBWB_ESPSPI_downscaleStart(false, false);
    if (ok && hw_down && ds_words != CNN_INPUT_BYTES / 4U) {
        Console_Printf("[img %lu] downscaler wrote %lu of %lu CNN input words\r\n", (unsigned long)index,
                       (unsigned long)ds_words, (unsigned long)(CNN_INPUT_BYTES / 4U));
        ok = false;
    }

    u32 errors = MBWB_ESPSPI_getErrors();
    if (errors != 0U) {
        ok = false;
        MBWB_ESPSPI_clearErrors(errors);
    }

    /* "IMAGE <i> <bytes> bytes crc32=<hex>" for the ESP32 */
    s_reset(&s);
    s_str(&s, "IMAGE "); s_uint(&s, index);
    s_str(&s, " ");      s_uint(&s, got);
    s_str(&s, " bytes crc32="); s_hex8(&s, crc);
    s_str(&s, "\r\n");
    reply(s.buf);

    /* ---- START the CNN at once: its input was loaded row by row above ---- */
    const bool classify = ok && cnn_ok;
    if (classify) Cnn_Start(CNN_TIMEOUT_MS);

    /* ---- while the CNN runs: draw the image (buffered) or a status bar ---- */
    u32 t_ov0 = stopwatch_now();
    if (mode.buffered) {
        lcd_draw_frame(row);                /* the rows that arrived */
    } else if (classify) {
        lcd_bar("Classifying...", LCD_BUSY, NULL);
        lcd_bottom_state("CNN...", LCD_BUSY);
    }
    u32 t_ov1 = stopwatch_now();
    s_reset(&s); s_ms10(&s, to_ms10(t_start, t_rx));
    Console_Printf("[img %lu] %lu bytes in %s ms, crc32=%08x%s%s\r\n", (unsigned long)index,
                   (unsigned long)got, s.buf, (unsigned)crc,
                   ok ? "" : " - INCOMPLETE",
                   (errors & MBWB_ESPSPI_ERR_OVERRUN) ? " (RX overrun)" : "");
    print_rx_timing(index, t_rx - t_start);
    /* How the ESP32 paced the image: SPI transactions (writes and status
     * polls), and the link rate seen by the FPGA. */
    {
        u32 ms10 = to_ms10(t_start, t_rx);
        u32 kbps = ms10 ? (got * 80U) / ms10 : 0U;          /* bytes per 0.1 ms * 8 = kbit/s */
        Console_Printf("[img %lu] link: %lu SPI transactions (%lu bytes each on average), %lu kbit/s\r\n",
                       (unsigned long)index, (unsigned long)xfers,
                       (unsigned long)(xfers ? got / xfers : 0U), (unsigned long)kbps);
    }
    u32 t_ov2 = stopwatch_now();

    if (!classify) {
        lcd_bottom_state(ok ? "no CNN" : "FAILED", ok ? LCD_BUSY : LCD_BAD);
        sseg_blank(MBWB_SSEG_HI);
        if (ok) sseg_ms10(MBWB_SSEG_LO, to_ms10(t_start, t_rx));
        else    sseg_err(MBWB_SSEG_LO);
        image_hold();
        return;
    }

    cnn_result(index, label, t_start, t_rx, t_ov0, t_ov1, t_ov2,
               mode.buffered ? "LCD image" : "LCD status");
}

/* -------------------------------------------------------------------------- */
/*  JPEG photos                                                               */
/* -------------------------------------------------------------------------- */

/**
 * @brief jpeg_classify()
 *
 * After either JPEG path: frame and CNN input are ready (if ok).
 */
static void jpeg_classify(u32 index, u32 label, bool ok, u32 len, u32 got, u32 crc,
                          u32 t_start, u32 t_rx)
{
    u32 errors = MBWB_ESPSPI_getErrors();
    if (errors != 0U) {
        ok = false;
        MBWB_ESPSPI_clearErrors(errors);
    }

    /* ---- START the CNN at once: the downscaler has loaded its input ---- */
    const bool classify = ok && cnn_ok;
    if (classify) Cnn_Start(CNN_TIMEOUT_MS);

    const u32 t_ov0 = stopwatch_now();
    if (ok && mode.buffered) lcd_draw_frame(IMG_H);
    const u32 t_ov1 = stopwatch_now();
    Console_Printf("[img %lu] JPEG %lu bytes (stream %lu), crc32=%08x%s\r\n",
                   (unsigned long)index, (unsigned long)len, (unsigned long)got,
                   (unsigned)crc, ok ? "" : " - FAILED");
    const u32 t_ov2 = stopwatch_now();

    if (!classify) {
        lcd_bottom_state(ok ? "no CNN" : "FAILED", ok ? LCD_BUSY : LCD_BAD);
        if (!ok) lcd_bar("JPEG failed", LCD_BAD, NULL);
        sseg_blank(MBWB_SSEG_HI);
        if (ok) sseg_ms10(MBWB_SSEG_LO, to_ms10(t_start, t_rx));
        else    sseg_err(MBWB_SSEG_LO);
        image_hold();
        return;
    }
    cnn_result(index, label, t_start, t_rx, t_ov0, t_ov1, t_ov2, "LCD image");
}

/**
 * @brief receive_jpeg_soft()
 *
 * Software path for a JPEG (SW2 up): the whole file comes in through the RX
 * FIFO (the hardware decoder stays off), sw_jpeg_decode() turns it into the
 * RGB565 frame, and the CNN input is downscaled from that frame in software
 * (the hardware downscaler only takes the SPI stream).
 */
static bool receive_jpeg_soft(u32 index, u32 len, u32 *got)
{
    const u32 words = (len + 3U) / 4U;          /* the file + 0..3 padding bytes */
    const u32 t0 = stopwatch_now();
    bool ok = read_words_exact(jpeg_file, words, RD_WORDS, got);
    set_link_status(STATUS_IDLE);
    if (!ok) {
        vTaskDelay(pdMS_TO_TICKS(100));
        MBWB_ESPSPI_flushRx();
        return false;
    }
    const u32 t1 = stopwatch_now();
    SwJpegTimes jt;
    const int rc = sw_jpeg_decode((const u8 *)jpeg_file, len, frame, IMG_W, IMG_H, stopwatch_now, &jt);
    const u32 t2 = stopwatch_now();
    if (rc != SWJPEG_OK) {
        Console_Printf("[img %lu] software JPEG decoder: %s\r\n", (unsigned long)index, sw_jpeg_error(rc));
        return false;
    }
    if (cnn_ok) {
        for (u32 row = 0; row < IMG_H; row++) {
            const u32 phase = row % AREA_GROUP;
            downscale_row(row, 16U, &frame[row * IMG_W], NULL, true);
            if (phase == 2U || phase == 4U) cnn_load_row(2U * (row / AREA_GROUP) + (phase == 4U));
        }
    }
    const u32 t3 = stopwatch_now();
    Str a, b, c, d, e, f;
    s_reset(&a); s_ms10(&a, to_ms10(t0, t1));
    s_reset(&b); s_ms10(&b, to_ms10(t1, t2));
    s_reset(&c); s_ms10(&c, to_ms10(0U, jt.entropy));
    s_reset(&d); s_ms10(&d, to_ms10(0U, jt.idct));
    s_reset(&e); s_ms10(&e, to_ms10(0U, jt.color));
    s_reset(&f); s_ms10(&f, to_ms10(t2, t3));
    Console_Printf("[img %lu] software JPEG: transfer %s ms, decode %s ms (Huffman %s + IDCT %s + colour %s), "
                   "CNN downscale %s ms\r\n", (unsigned long)index, a.buf, b.buf, c.buf, d.buf, e.buf, f.buf);
    return true;
}

/***** receive_jpeg() - receives a JPEG photo (hardware or software decoder), classifies it and shows it *****/
void receive_jpeg(u32 index, u32 label)
{
    u32 got = 0U;
    bool ok;

    Console_Printf("[img %lu] receiving JPEG (expected %s)...\r\n", (unsigned long)index,
                   (label < 4U) ? class_names[label] : "?");
    photo_begin();
    read_mode(index);
    lcd_top(index, label);
    lcd_bottom_state("rx JPEG", LCD_BUSY);

    if (cnn_ok) Cnn_Abort();                        /* clear a partial load */
    MBWB_ESPSPI_jpegStop();                         /* RX FIFO to the CPU for the header */
    MBWB_ESPSPI_crcRestart();

    stopwatch_init();
    const u32 t_start = stopwatch_now();
    set_link_status(STATUS_IDLE | STATUS_IMAGE | (mode.quad ? STATUS_QUAD : 0U));
    const u32 len = jpeg_header(&got);
    ok = len != 0U;
    if (mode.soft_jpeg) {                           /* SW2 up: decode on the MicroBlaze */
        if (ok) ok = receive_jpeg_soft(index, len, &got);
        else    set_link_status(STATUS_IDLE);
        if (!ok) MBWB_ESPSPI_flushRx();
        const u32 crc = MBWB_ESPSPI_getCrc();
        const u32 t_rx = stopwatch_now();
        jpeg_receipt(index, ok ? got : 0U, ok ? crc : 0U);
        jpeg_classify(index, label, ok, len, got, crc, t_start, t_rx);
        return;
    }
    const bool draw = lcd_ok && !mode.buffered;
    if (draw) {
        MBWB_LCD_setWindow((u32)LCD_IMG_X, (u32)LCD_IMG_Y,
                           (u32)LCD_IMG_X + IMG_W - 1U, (u32)LCD_IMG_Y + IMG_H - 1U);
    }
    if (ok) {
        MBWB_ESPSPI_jpegStart(len, cnn_ok, true);
        for (u32 row = 0; row < IMG_H && ok; row++) {
            u32 decoded = 0U;
            u16 *const pixels = img_row(row);
            ok = read_words_exact((u32 *)pixels, IMG_W / 2U, RD_PIX565, &decoded);
            if (ok && draw) MBWB_LCD_writePixels(pixels, IMG_W);
        }
        if (ok) ok = jpeg_wait(len, cnn_ok);
        got += MBWB_ESPSPI_jpegCount();
    }
    const u32 size = MBWB_ESPSPI_jpegSize();
    if (ok && size != ((IMG_H << 16) | IMG_W)) {
        Console_Printf("[img %lu] JPEG is %lux%lu, expected %lux%lu\r\n", (unsigned long)index,
                       (unsigned long)(size & 0xFFFFU), (unsigned long)(size >> 16),
                       (unsigned long)IMG_W, (unsigned long)IMG_H);
        ok = false;
    }
    const u32 crc = jpeg_finish(len, &ok, &got);
    const u32 t_rx = stopwatch_now();
    jpeg_receipt(index, ok ? got : 0U, ok ? crc : 0U);
    jpeg_classify(index, label, ok, len, got, crc, t_start, t_rx);
}
