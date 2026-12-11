/**
 * @file    link_video.c
 * @brief   Link task helpers: receiving and classifying live browser video
 *          frames.
 *
 * @author    Casey Rasor and Claude
 * @copyright Copyright (c) 2026 Casey Rasor
 * @license   MIT
 *
 * @date    10-Dec-2026
 * @version 1.0
 *
 * @detail
 * Browser video frames carry mailbox label 0xFF. One frame per call, run by
 * LinkTask while it holds gPipelineMutex.
 *
 * JPEG frames (DD = 0x4A) go through the link's hardware JPEG decoder, raw
 * RGB565 frames (DD = 0x80) carry a CRC-32 trailer checked by the link's
 * hardware CRC.  Either way the hardware downscaler loads the CNN input as
 * the frame arrives and CnnTask classifies it (0.8 ms).  The frame then goes
 * to DisplayTask through video_display, so the next frame is received while
 * this one is drawn: LinkTask answers TIMING, CLASS and IMAGE before the LCD
 * is done, and USER[15:8] counts the frames DisplayTask has finished.
 * Video always uses the hardware JPEG decoder and CNN (SW0 and SW2 apply to
 * photos and camera shots only); SW13 sets its LCD clock.  No console output
 * per frame (10-30 frames a second).
 */
/* SPDX-License-Identifier: MIT */

#include <string.h>
#include "app.h"
#include "MBWB_ESPSPI.h"

/***** receive_video() - receives one browser video frame, classifies it and queues it for display *****/
void receive_video(u32 index, bool jpeg, bool pipeline)
{
    u32 got = 0U, crc = 0U;
    bool ok = true;
    Str s;

    /* A free buffer, never the frame waiting for its turn on the LCD
     * (DisplayTask paces browser video). */
    frame = video_display_acquire(&video_display, false);
    /* switches that apply to video: SPI width, caches, LCD clock */
    const u16 sw = BoardIo_Switches();
    mode.sw       = sw & SW_MODES;
    mode.quad     = (sw & SW_SINGLE) == 0U;
    mode.caches   = (sw & SW_NO_CACHE) == 0U;
    mode.lcd_fast = (sw & SW_LCD_SLOW) == 0U;
    BoardIo_SetLeds(mode.sw);
    caches_apply(mode.caches);

    memset(&rx_t, 0, sizeof(rx_t));
    if (cnn_ok) Cnn_Abort();                        /* clear a partial load */
    MBWB_ESPSPI_jpegStop();                         /* RX FIFO to the CPU for the header */
    MBWB_ESPSPI_crcRestart();
    if (!jpeg) MBWB_ESPSPI_downscaleStart(cnn_ok, false);

    /* Error flags left from earlier traffic (camera stream, an aborted frame)
     * would fail this frame: clear them before the ESP32 starts sending. */
    const u32 stale = MBWB_ESPSPI_getErrors();
    if (stale != 0U) MBWB_ESPSPI_clearErrors(stale);
    const char *why = "";

    stopwatch_init();
    const u32 t_start = stopwatch_now();
    set_link_status(STATUS_IDLE | STATUS_IMAGE | (mode.quad ? STATUS_QUAD : 0U));

    if (jpeg) {
        const u32 len = jpeg_header(&got);
        ok = len != 0U;
        if (!ok) why = " header";
        if (ok) {
            MBWB_ESPSPI_jpegStart(len, cnn_ok, true);
            for (u32 row = 0; row < IMG_H && ok; row++) {
                u32 decoded = 0U;
                ok = read_words_exact((u32 *)&frame[row * IMG_W], IMG_W / 2U, RD_PIX565, &decoded);
                taskYIELD();                        /* let DisplayTask draw */
            }
            if (!ok) why = " pixels";
            if (ok) { ok = jpeg_wait(len, cnn_ok); if (!ok) why = " wait"; }
            if (ok) { ok = MBWB_ESPSPI_jpegSize() == ((IMG_H << 16) | IMG_W); if (!ok) why = " size"; }
            got += MBWB_ESPSPI_jpegCount();
        }
        crc = jpeg_finish(len, &ok, &got);          /* padding, STATUS_IMAGE off */
    } else {
        for (u32 row = 0; row < IMG_H && ok; row++) {
            ok = read_words_exact((u32 *)&frame[row * IMG_W], IMG_W / 2U, RD_PIX565, &got);
            if ((row % 4U) == 3U) taskYIELD();
        }
        if (pipeline && ok) {
            u8 trailer[4];
            u32 trailer_bytes = 0U;
            ok = read_exact(trailer, sizeof(trailer), &trailer_bytes);
            crc = (u32)trailer[0] | ((u32)trailer[1] << 8) |
                  ((u32)trailer[2] << 16) | ((u32)trailer[3] << 24);
            /* the CRC over data + trailer leaves the CRC-32 residue */
            if (ok) ok = MBWB_ESPSPI_getCrc() == VIDEO_CRC_RESIDUE;
        } else {
            crc = MBWB_ESPSPI_getCrc();
        }
        set_link_status(STATUS_IDLE);
        if (!ok) {
            vTaskDelay(pdMS_TO_TICKS(100));
            MBWB_ESPSPI_flushRx();
        }
        const u32 ds_words = cnn_ok ? MBWB_ESPSPI_getDownscaleCount() : 0U;
        MBWB_ESPSPI_downscaleStart(false, false);
        if (ok && cnn_ok && ds_words != CNN_INPUT_BYTES / 4U) ok = false;
    }
    const u32 t_rx = stopwatch_now();

    const u32 errors = MBWB_ESPSPI_getErrors();
    if (errors != 0U) {
        if (ok) why = " spi-errors";
        ok = false;
        MBWB_ESPSPI_clearErrors(errors);
    }

    /* The CNN: its input was loaded while the frame arrived. */
    CnnResult r;
    bool classified = false;
    if (ok && cnn_ok) {
        Cnn_Start(CNN_TIMEOUT_MS);
        classified = Cnn_Wait(&r);
    }
    if (!classified) {
        video_display_release(&video_display, frame);
        Console_Printf("[video %lu] %s frame failed%s%s (SPI errors 0x%x, stale 0x%x)\r\n", (unsigned long)index,
                       jpeg ? "JPEG" : "RGB565", ok ? " (CNN)" : "", why, (unsigned)errors, (unsigned)stale);
        s_reset(&s);
        s_str(&s, jpeg ? "JPEG ERROR " : "VIDEO ERROR "); s_uint(&s, index); s_str(&s, "\r\n");
        reply(s.buf);
        return;
    }

    const DisplayFrame job = { frame, (u8)r.cls,
                               mode.lcd_fast ? LCD_CLKDIV : LCD_CLKDIV_SLOW, stopwatch_now() };
    video_display_submit(&video_display, &job);
    if (!pipeline) video_display_wait(&video_display);
    /* DisplayTask owns the buffer now; answer so the next frame can come.
     * Video replies CLASS before IMAGE (the ESP32 waits for IMAGE only). */
    /* TIMING: processing after the last byte (the page's "FPGA processing")
     * and the CNN time ("CNN input transfer and classification"). */
    reply_timing("TIMING", index, to_ms10(t_rx, r.t_start), to_ms10(r.t_start, r.t_done));
    s_reset(&s);
    s_str(&s, "CLASS "); s_uint(&s, index); s_str(&s, " ");
    s_str(&s, class_names[job.cls]); s_str(&s, " ");
    s_ms10(&s, to_ms10(t_start, r.t_done)); s_str(&s, " ms -\r\n");
    reply(s.buf);
    s_reset(&s);
    s_str(&s, "IMAGE "); s_uint(&s, index);
    s_str(&s, " ");      s_uint(&s, got);
    s_str(&s, " bytes crc32="); s_hex8(&s, crc);
    s_str(&s, "\r\n");
    reply(s.buf);
}
