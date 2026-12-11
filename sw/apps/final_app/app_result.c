/**
 * @file    app_result.c
 * @brief   Shows a classification on the LCD, 7-segment display, console and
 *          ESP32; runs the software CNN.
 *
 * @author    Casey Rasor and Claude
 * @copyright Copyright (c) 2026 Casey Rasor
 * @license   MIT
 *
 * @date    10-Dec-2026
 * @version 1.0
 *
 * @detail
 * Used for Wi-Fi photos (LinkTask) and camera shots (CameraTask, cam_shot):
 * whichever task owns gPipelineMutex.
 *
 * SOFTWARE CNN (SW0 up): the same int8 network in plain C on the MicroBlaze
 * (sw_cnn.c, bit-exact with the hardware).  The CPU reads the 128x128 CNN
 * input back from the CNN's image RAM (exactly what the accelerator
 * classifies) and runs sw_cnn_run() on it.  The LCD, the 7-segment display
 * and the CLASS reply show the software class and time.  The hardware CNN
 * still runs (0.8 ms) so the console can show both scores, whether they are
 * identical, the speedup and where the software time goes, by layer type.
 */
/* SPDX-License-Identifier: MIT */

#include "app.h"
#include "sw_cnn.h"

Mode mode = { 0U, true, true, true, true, true, true, true, true, true, false, false };
bool cam_shot;

/***** image_hold() - keeps a result on screen for IMAGE_HOLD_MS (the ESP32 waits meanwhile) *****/
void image_hold(void)
{
    vTaskDelay(pdMS_TO_TICKS(IMAGE_HOLD_MS));
}

/* -------------------------------------------------------------------------- */
/*  Software CNN (sw_cnn.c)                                                   */
/* -------------------------------------------------------------------------- */

static u32 sw_ticks[SWCNN_TICKS];

/**
 * @brief sw_clock()
 *
 * The software CNN's clock: the stopwatch.
 */
static uint32_t sw_clock(void)
{
    return stopwatch_now();
}

/**
 * @brief sw_cnn_timed()
 *
 * Software CNN on rgb; *counts = stopwatch counts for the whole network.
 */
static u32 sw_cnn_timed(const u8 *rgb, int8_t scores[4], u32 *counts)
{
    u32 cls = sw_cnn_run(rgb, scores, sw_clock, sw_ticks);
    *counts = sw_ticks[SWCNN_TICKS - 1U] - sw_ticks[0];
    return cls;
}

/**
 * @brief sw_cnn_profile()
 *
 * Console: where the last software run spent its time, by layer type.
 */
static void sw_cnn_profile(void)
{
    u32 t_conv = 0, t_dw = 0, t_pw = 0, t_rest = 0;
    for (u32 n = 0; n < SWCNN_LAYERS; n++) {
        const SwCnnLayer *L = &swcnn_layers[n];
        u32 d = sw_ticks[n + 2U] - sw_ticks[n + 1U];
        if (L->kind == 1U) { if (L->kh == 1U) t_pw += d; else t_conv += d; }
        else if (L->kind == 2U) t_dw += d;
        else t_rest += d;
    }
    Str a, b, c, d, e;
    s_reset(&a); s_ms10(&a, to_ms10(0U, sw_ticks[1] - sw_ticks[0]));
    s_reset(&b); s_ms10(&b, to_ms10(0U, t_conv));
    s_reset(&c); s_ms10(&c, to_ms10(0U, t_dw));
    s_reset(&d); s_ms10(&d, to_ms10(0U, t_pw));
    s_reset(&e); s_ms10(&e, to_ms10(0U, t_rest));
    Console_Printf("          software layers: input LUT %s, first conv %s, depthwise %s, "
                   "pointwise %s, pool + FC %s ms\r\n", a.buf, b.buf, c.buf, d.buf, e.buf);
}

/* -------------------------------------------------------------------------- */
/*  The result                                                                */
/* -------------------------------------------------------------------------- */

/*
 * t_start..t_rx was the receive; t_ov0..t_ov1 the
 * work done while the CNN ran (`overlap` names it), t_ov1..t_ov2 the console
 * report.
 */
/***** cnn_result() - waits for the CNN result, then shows, sends and holds it *****/
void cnn_result(u32 index, u32 label, u32 t_start, u32 t_rx,
                u32 t_ov0, u32 t_ov1, u32 t_ov2, const char *overlap)
{
    Str s;
    CnnResult r;
    /* camera shots: "[shot n]", "capture" instead of "receive" */
    const char *tag = cam_shot ? "shot" : "img";
    const char *rx_name = cam_shot ? "capture" : "receive";

    /* ---- CNN result: CnnTask took the stopwatch in the ISR (r.t_done) ---- */
    const bool ok = Cnn_Wait(&r);
    const u32 t_wake = stopwatch_now();
    const u32 t_cnn = r.t_start;

    if (!ok) {
        Console_Printf("[%s %lu] CNN %s (status 0x%08x, error 0x%08x)\r\n", tag, (unsigned long)index,
                       r.done ? "error" : "timed out", (unsigned)r.status, (unsigned)r.error);
        if (!cam_shot) reply("CLASS error\r\n");
        lcd_bar("CNN error", LCD_BAD, NULL);
        lcd_bottom_state("FAILED", LCD_BAD);
        sseg_err(MBWB_SSEG_HI);
        sseg_ms10(MBWB_SSEG_LO, to_ms10(t_start, t_rx));
        if (!cam_shot) image_hold();
        return;
    }
    const u32 t_done = r.t_done;
    const u32 hw_cls = r.cls;
    const u32 cycles = r.cycles;
    const s32 *hw_scores = r.scores;
    const u32 hw10 = to_ms10(t_cnn, t_done);

    /* classified = receive + start + CNN (all from the same stopwatch) */
    u32 cls     = hw_cls;
    s32 scores[4] = { hw_scores[0], hw_scores[1], hw_scores[2], hw_scores[3] };
    u32 total10 = to_ms10(t_start, t_done);
    u32 rx10    = to_ms10(t_start, t_rx);
    u32 cnn10   = hw10;

    /* SW0 up: the software CNN classifies the same input; the hardware
     * result above is only the console's check that the two are identical. */
    u32 sw_counts = 0U;
    bool same = true;
    if (mode.soft_cnn) {
        int8_t sw_scores[4];
        lcd_bar("Software CNN...", LCD_BUSY, NULL);
        lcd_bottom_state("CNN (SW)", LCD_BUSY);
        cnn_read_input(sw_img);
        cls = sw_cnn_timed(sw_img, sw_scores, &sw_counts) & 3U;
        same = cls == hw_cls;
        for (u32 i = 0; i < 4U; i++) {
            scores[i] = sw_scores[i];
            same = same && (scores[i] == hw_scores[i]);
        }
        cnn10   = to_ms10(0U, sw_counts);
        total10 = rx10 + cnn10;
    }
    const char *verdict = (label >= 4U) ? "-" : (cls == label) ? "PASS" : "FAIL";
    u16 color = (label >= 4U) ? LCD_TEXT : (cls == label) ? LCD_GOOD : LCD_BAD;

    /* "Classified as cat" / "in 523.4 ms" (camera: "No animal detected"
     * when even the best score is below CAM_NO_ANIMAL_SCORE) */
    s32 best = scores[0];
    for (u32 i = 1; i < 4U; i++) if (scores[i] > best) best = scores[i];
    Str l1, l2;
    s_reset(&l1);
    if (cam_shot && best < CAM_NO_ANIMAL_SCORE) {
        s_str(&l1, "No animal detected");
        color = LCD_BUSY;
    } else {
        s_str(&l1, "Classified as "); s_str(&l1, class_names[cls]);
    }
    s_reset(&l2); s_str(&l2, "in "); s_ms10(&l2, total10); s_str(&l2, " ms");
    if (mode.soft_cnn) s_str(&l2, " (SW)");
    /* For the web page: processing after the receive and the CNN time, then
     * (below) the LCD time: the image drawn during the CNN + the result. */
    if (!cam_shot) reply_timing("TIMING", index, to_ms10(t_rx, t_cnn), cnn10);
    const u32 t_draw = stopwatch_now();
    lcd_bar(l1.buf, color, l2.buf);
    lcd_bottom_result(verdict, color, rx10, cnn10, scores);
    if (lcd_ok) MBWB_LCD_waitIdle();
    sseg_ms10(MBWB_SSEG_HI, cnn10);         /* left: CNN */
    sseg_ms10(MBWB_SSEG_LO, rx10);          /* right: receive */
    u32 t_shown = stopwatch_now();
    if (!cam_shot && lcd_ok)
        reply_timing("LCD", index, to_ms10(0U, (t_ov1 - t_ov0) + (t_shown - t_draw)), 0U);

    /* "CLASS <i> <class> <ms> ms <verdict>" for the ESP32 */
    s_reset(&s);
    s_str(&s, "CLASS "); s_uint(&s, index); s_str(&s, " ");
    s_str(&s, class_names[cls]); s_str(&s, " ");
    s_ms10(&s, total10); s_str(&s, " ms "); s_str(&s, verdict); s_str(&s, "\r\n");
    if (!cam_shot) reply(s.buf);

    /*
     * Console timeline (every interval from the same stopwatch):
     *   classified = receive + start + CNN                 (t_start .. t_done)
     *   overlapped with the CNN: LCD status + console      (t_ov0 .. t_ov2)
     *   on screen  = classified + CPU still busy + result  (t_start .. t_shown)
     */
    Str a, b, c, d;
    Console_Lock();
    s_reset(&a); s_ms10(&a, total10);
    s_reset(&b); s_ms10(&b, rx10);
    s_reset(&c); s_ms10(&c, to_ms10(t_rx, t_cnn));
    s_reset(&d); s_ms10(&d, cnn10);
    if (mode.soft_cnn)
        Console_Printf("[%s %lu] %s (expected %s) %s: classified in %s ms = %s %s + software CNN %s ms\r\n",
                       tag, (unsigned long)index, class_names[cls], (label < 4U) ? class_names[label] : "?",
                       verdict, a.buf, rx_name, b.buf, d.buf);
    else
        Console_Printf("[%s %lu] %s (expected %s) %s: classified in %s ms = %s %s + start %s + CNN %s ms\r\n",
                       tag, (unsigned long)index, class_names[cls], (label < 4U) ? class_names[label] : "?",
                       verdict, a.buf, rx_name, b.buf, c.buf, d.buf);
    s_reset(&a); s_ms10(&a, to_ms10(t_ov0, t_ov1));
    s_reset(&b); s_ms10(&b, to_ms10(t_ov1, t_ov2));
    s_reset(&c); s_ms10(&c, to_ms10(t_done, t_wake));
    Console_Printf("          during the CNN: %s %s + console %s ms (CPU still busy %s ms after it finished)\r\n",
                   overlap, a.buf, b.buf, c.buf);
    s_reset(&a); s_ms10(&a, to_ms10(t_start, t_shown));
    s_reset(&b); s_ms10(&b, to_ms10(t_wake, t_shown));
    Console_Printf("          result on screen at %s ms (classified + CPU busy + result drawing %s ms)\r\n",
                   a.buf, b.buf);
    s_reset(&a); s_ms10(&a, (cycles + CNN_HZ / 20000U) / (CNN_HZ / 10000U));
    Console_Printf("          hardware scores %ld %ld %ld %ld, CNN cycles %lu (%s ms at 150 MHz)\r\n",
                   (long)hw_scores[0], (long)hw_scores[1], (long)hw_scores[2], (long)hw_scores[3],
                   (unsigned long)cycles, a.buf);
    if (mode.soft_cnn) {
        const u32 hw_counts = t_done - t_cnn;
        const u32 speedup = hw_counts ? (sw_counts + hw_counts / 2U) / hw_counts : 0U;
        s_reset(&b); s_ms10(&b, hw10);
        Console_Printf("          software scores %ld %ld %ld %ld - %s the hardware's; software %s ms, "
                       "hardware %s ms (hardware %lu x faster)\r\n",
                       (long)scores[0], (long)scores[1], (long)scores[2], (long)scores[3],
                       same ? "identical to" : "DIFFERENT from", d.buf, b.buf, (unsigned long)speedup);
        sw_cnn_profile();
    }
    Console_Unlock();

    /* Hold: the ESP32 waits for STATUS_IMAGE, which is only set for the next image.
     * (Camera shots: CameraTask holds the result and watches the buttons.) */
    if (!cam_shot) image_hold();
}
