/**
 * @file    camera_live.c
 * @brief   Camera task helpers: live classification, the SW4 CNN view and the
 *          live-view frame rate.
 *
 * @author    Casey Rasor and Claude
 * @copyright Copyright (c) 2026 Casey Rasor
 * @license   MIT
 *
 * @date    10-Dec-2026
 * @version 1.0
 *
 * @detail
 * Run by CameraTask; cam_fps_frame() is called by DisplayTask.
 *
 * Live classification: while the live view runs, the hardware CNN classifies
 * the camera frames continuously.  A capture to the downscaler only (DS sink,
 * no LCD) leaves the live view running, so the same frame goes to the LCD and
 * becomes the CNN input; CnnTask starts the CNN when the frame is in and it
 * is done 0.8 ms later, then the next frame is armed.  The result goes in the
 * bottom band: the class, or "No animal detected" when the best score is
 * below CAM_NO_ANIMAL_SCORE.  The camera owns the LCD FIFO in the live view,
 * so the band is redrawn only when the verdict changes, or at most every
 * CAM_CLS_DRAW_MS for new scores; a redraw costs about one skipped frame.
 * Always the hardware CNN (the software CNN takes far longer than a frame).
 */
/* SPDX-License-Identifier: MIT */

#include "app.h"
#include "MBWB_CAM.h"
#include "MBWB_ESPSPI.h"
#include "MBWB_LCD.h"
#include "sleep.h"

/* Live classification */
static bool       cls_armed;            /* a DS capture is armed */
static TickType_t cls_t_arm, cls_t_draw, cls_win_t;
s32  cls_scores[4];
int  cls_verdict = -2;
static int        cls_shown = -2;       /* verdict on the LCD */
static s32        cls_shown_scores[4];
u32  cls_results, cls_fails, cls_cnn10, cls_rate10;
static u32        cls_win_n;

/* Live-view frame rate.  The hardware path counts the frames the camera
 * peripheral sent to the LCD; the CPU path and the CNN view count the
 * pictures DisplayTask drew. */
volatile bool cam_fps_on;               /* CPU path showing: count + show */
volatile bool cam_fps_reset;            /* start a new window */
volatile u32  cam_cap_ok, cam_cap_bad, cam_cap_clocks, cv_drawn;
u32  cam_fps10, cam_draw_ms10, cam_cap_ms10;
u32  cam_win_drawn, cam_win_captured, cam_win_bad, cam_win_cut, cam_win_skipped;
bool cam_hw_reset;

/* -------------------------------------------------------------------------- */
/*  The result band                                                           */
/* -------------------------------------------------------------------------- */

/***** cls_band() - draws the live classification band ("classifying..." until the first result) *****/
void cls_band(void)
{
    Str s;
    if (!lcd_ok) return;
    /* 80 px band, 40 characters per line at scale 1:
     *   +0..31   verdict (scale 2)
     *   +32..47  the four scores
     *   +48..63  CNN time and results per second
     *   +64..79  buttons */
    if (!cnn_ok) {
        lcd_box(0, LCD_BOTTOM_Y, LCD_W, 32, "no CNN in this bitstream", LCD_BAD, 1U);
        return;
    }
    if (cls_verdict == -2)
        lcd_box(0, LCD_BOTTOM_Y, LCD_W, 32, "classifying...", LCD_BUSY, 2U);
    else if (cls_verdict < 0)
        lcd_box(0, LCD_BOTTOM_Y, LCD_W, 32, "No animal detected", LCD_BUSY, 2U);
    else
        lcd_box(0, LCD_BOTTOM_Y, LCD_W, 32, class_names[cls_verdict], LCD_GOOD, 2U);
    s_reset(&s);
    if (cls_verdict != -2) {
        for (u32 i = 0; i < 4U; i++) {
            if (i) s_str(&s, " ");
            s_str(&s, class_names[i]); s_str(&s, " "); s_int(&s, cls_scores[i]);
        }
    }
    lcd_box(0, LCD_BOTTOM_Y + 32, LCD_W, 16, s.buf, LCD_TEXT, 1U);
    s_reset(&s);
    if (cls_verdict != -2) {
        s_str(&s, "CNN "); s_ms10(&s, cls_cnn10); s_str(&s, " ms   ");
        s_ms10(&s, cls_rate10); s_str(&s, " results/s");
    }
    lcd_box(0, LCD_BOTTOM_Y + 48, LCD_W, 16, s.buf, LCD_DIM, 1U);
    lcd_box(0, LCD_BOTTOM_Y + 64, LCD_W, 16,
            cam_tp ? "BTNC freeze  BTND info" : "BTNC freeze  BTNL/R zoom  BTND info", LCD_DIM, 1U);
    cls_shown = cls_verdict;
    for (u32 i = 0; i < 4U; i++) cls_shown_scores[i] = cls_scores[i];
    cls_t_draw = xTaskGetTickCount();
}

/**
 * @brief cls_show()
 *
 * Redraw the band if the verdict changed (or the scores, rate-limited).
 */
static void cls_show(void)
{
    bool scores_moved = false;
    for (u32 i = 0; i < 4U; i++) scores_moved = scores_moved || (cls_scores[i] != cls_shown_scores[i]);
    if (cls_verdict == cls_shown &&
        (!scores_moved || (xTaskGetTickCount() - cls_t_draw) < pdMS_TO_TICKS(CAM_CLS_DRAW_MS)))
        return;
    if (cls_verdict != cls_shown) {
        if (cls_verdict < 0)
            Console_Printf("[live] no animal detected (scores %ld %ld %ld %ld)\r\n", (long)cls_scores[0],
                           (long)cls_scores[1], (long)cls_scores[2], (long)cls_scores[3]);
        else
            Console_Printf("[live] %s (scores %ld %ld %ld %ld)\r\n", class_names[cls_verdict],
                           (long)cls_scores[0], (long)cls_scores[1], (long)cls_scores[2], (long)cls_scores[3]);
    }
    if (!lcd_ok) return;
    if (cam_cpu_view || cv_on) {
        video_display_wait(&video_display);     /* DisplayTask is idle */
        cls_band();
    } else {
        MBWB_CAM_liveStop();                    /* waits for the end of the frame */
        cls_band();
        MBWB_CAM_liveStart((u32)LCD_IMG_X, (u32)LCD_IMG_Y);
    }
}

/* -------------------------------------------------------------------------- */
/*  SW4 up: what the CNN sees                                                 */
/* -------------------------------------------------------------------------- */
/*
 * Instead of the camera's 320x320 picture, the image area shows the 128x128
 * RGB888 image the CNN classified (read back from its input RAM after each
 * live result), doubled to 256x256, and under it the four int8 scores as
 * bars on a -128..127 scale: the winner green, a yellow mark at
 * CAM_NO_ANIMAL_SCORE.  The hardware live view is off meanwhile (the CPU
 * owns the LCD) and each picture goes through DisplayTask.
 */
#define CV_SIDE             256U        /* 128 x 2 */
#define CV_X                ((IMG_W - CV_SIDE) / 2U)
#define CV_BAR_X            48U
#define CV_BAR_W            216U
#define CV_TRACK            0x2104U     /* dark grey */

/**
 * @brief rgb565()
 *
 * Packs 8-bit red, green and blue into one RGB565 pixel.
 */
static inline u16 rgb565(u32 r, u32 g, u32 b)
{
    return (u16)(((r & 0xF8U) << 8) | ((g & 0xFCU) << 3) | (b >> 3));
}

/**
 * @brief cv_text()
 *
 * Text into an IMG_W-wide RGB565 buffer (transparent background).
 */
static void cv_text(u16 *px, u32 x, u32 y, const char *t, u16 fg)
{
    for (; *t != '\0' && x + MBWB_LCD_FONT_WIDTH <= IMG_W; t++, x += MBWB_LCD_FONT_WIDTH) {
        const u8 *g = &MBWB_LCD_Font8x16[(u32)(u8)*t * MBWB_LCD_FONT_HEIGHT];
        for (u32 r = 0; r < MBWB_LCD_FONT_HEIGHT && y + r < IMG_H; r++)
            for (u32 c = 0; c < MBWB_LCD_FONT_WIDTH; c++)
                if (g[r] & (0x80U >> c)) px[(y + r) * IMG_W + x + c] = fg;
    }
}

/**
 * @brief cv_render()
 *
 * Draws the CNN-view picture: the 128x128 CNN input doubled, with the four
 * scores as bars.
 */
static void cv_render(void)
{
    if (!lcd_ok) return;
    cnn_read_input(sw_img);
    u16 *px = video_display_acquire(&video_display, true);
    for (u32 y = 0; y < CV_SIDE; y++) {
        u16 *row = &px[y * IMG_W];
        const u8 *src = &sw_img[(y / 2U) * CNN_W * 3U];
        for (u32 x = 0; x < CV_X; x++) row[x] = row[IMG_W - 1U - x] = LCD_BG;
        for (u32 x = 0; x < CNN_W; x++, src += 3)
            row[CV_X + 2U * x] = row[CV_X + 2U * x + 1U] = rgb565(src[0], src[1], src[2]);
    }
    for (u32 i = CV_SIDE * IMG_W; i < IMG_W * IMG_H; i++) px[i] = LCD_BG;
    const u32 mark = (u32)(CAM_NO_ANIMAL_SCORE + 128) * CV_BAR_W / 255U;
    for (u32 k = 0; k < 4U; k++) {
        const u32 y0 = CV_SIDE + 16U * k;
        const bool win = (int)k == cls_verdict;
        s32 v = cls_scores[k];
        if (v < -128) v = -128;
        if (v > 127) v = 127;
        const u32 len = (u32)(v + 128) * CV_BAR_W / 255U;
        cv_text(px, 4U, y0, class_names[k], win ? LCD_GOOD : LCD_TEXT);
        for (u32 r = 3U; r < 13U; r++)
            for (u32 x = 0; x < CV_BAR_W; x++)
                px[(y0 + r) * IMG_W + CV_BAR_X + x] = x < len ? (win ? LCD_GOOD : LCD_DIM) : CV_TRACK;
        for (u32 r = 1U; r < 15U; r++) px[(y0 + r) * IMG_W + CV_BAR_X + mark] = LCD_BUSY;
        Str s;
        s_reset(&s); s_int(&s, v);
        cv_text(px, CV_BAR_X + CV_BAR_W + 6U, y0, s.buf, win ? LCD_GOOD : LCD_TEXT);
    }
    const DisplayFrame job = { px, CAM_JOB, cam_lcd_div(), 0U };
    video_display_submit(&video_display, &job);
}

/* -------------------------------------------------------------------------- */
/*  One live classification                                                   */
/* -------------------------------------------------------------------------- */

/***** cls_prepare() - readies the downscaler for a camera frame (before arming the capture) *****/
void cls_prepare(void)
{
    Cnn_Abort();                                /* clear a partial load */
    MBWB_ESPSPI_downscaleStart(true, false);    /* row 0, RGB565 */
}

/***** cls_frame_done() - checks a captured frame's CNN input, classifies it and shows the result *****/
void cls_frame_done(u32 status)
{
    u32 ds = 0U;
    bool ok = (status & MBWB_CAM_STATUS_SIZE_ERR_MASK) == 0U;
    /* the downscaler's last words leave its pipeline a few clocks later */
    for (int i = 0; i < 100 && ok; i++) {
        ds = MBWB_ESPSPI_getDownscaleCount();
        if (ds >= CNN_INPUT_BYTES / 4U) break;
    }
    MBWB_ESPSPI_downscaleStart(false, false);
    if (!ok || ds != CNN_INPUT_BYTES / 4U) {
        cls_fails++;
        return;
    }

    CnnResult r;
    Cnn_Start(100U);
    if (!Cnn_Wait(&r)) {
        cls_fails++;
        Console_Printf("[live] CNN %s (status 0x%08x, error 0x%08x)\r\n", r.done ? "error" : "timed out",
                       (unsigned)r.status, (unsigned)r.error);
        return;
    }
    cls_cnn10 = to_ms10(r.t_start, r.t_done);
    s32 best = -0x7FFFFFFF;
    for (u32 i = 0; i < 4U; i++) {
        cls_scores[i] = r.scores[i];
        if (cls_scores[i] > best) best = cls_scores[i];
    }
    cls_verdict = (best < CAM_NO_ANIMAL_SCORE) ? -1 : (int)r.cls;
    cls_results++;
    if (cv_on && cam_state == CAM_LIVE) cv_render();

    /* results per second over ~1 s windows */
    const TickType_t now = xTaskGetTickCount();
    cls_win_n++;
    if ((now - cls_win_t) >= pdMS_TO_TICKS(1000U)) {
        const u32 ms = (u32)((now - cls_win_t) * portTICK_PERIOD_MS);
        cls_rate10 = (cls_win_n * 10000U + ms / 2U) / (ms ? ms : 1U);
        cls_win_t = now;
        cls_win_n = 0U;
    }
    cls_show();
}

/***** cls_stop() - disarms live classification; a capture already in its frame finishes first *****/
void cls_stop(void)
{
    if (!cls_armed) return;
    cls_armed = false;
    MBWB_CAM_captureCancel();
    for (int i = 0; i < 200; i++) {
        if ((MBWB_CAM_getStatus() & MBWB_CAM_STATUS_CAP_BUSY_MASK) == 0U) break;
        usleep(500);
    }
    MBWB_ESPSPI_downscaleStart(false, false);
}

/***** cls_reset() - restarts the result display when the live view starts *****/
void cls_reset(void)
{
    cls_verdict = -2;
    cls_shown   = -2;
    cls_rate10  = 0U;
    cls_win_n   = 0U;
    cls_win_t   = xTaskGetTickCount();
}

/***** cls_step() - arms the next live classification capture, or finishes one *****/
void cls_step(void)
{
    if (!cls_armed) {                           /* raw stream: frames through the CPU */
        const int b = Stream_ReserveRawBuffer();
        if (b >= 0) { stream_capture(b); return; }
    }
    if (!cnn_ok || cam_cpu_view) return;        /* CPU path: cam_preview() does it */
    if (!cls_armed) {
        cls_prepare();
        MBWB_CAM_capture(MBWB_CAM_CAPTURE_DS_MASK);
        cls_t_arm = xTaskGetTickCount();
        cls_armed = true;
        return;
    }
    const u32 status = MBWB_CAM_getStatus();
    if ((status & MBWB_CAM_STATUS_CAP_DONE_MASK) != 0U) {
        cls_armed = false;
        cls_frame_done(status);
    } else if ((xTaskGetTickCount() - cls_t_arm) >= pdMS_TO_TICKS(CAM_CAPTURE_MS)) {
        cls_stop();                             /* no frame: try again */
        cls_fails++;
    }
}

/* -------------------------------------------------------------------------- */
/*  CPU live path (CAM_CPU_VIEW, off by default)                              */
/* -------------------------------------------------------------------------- */

/***** cam_preview() - CPU path: drains the camera's pixel FIFO into a display buffer *****/
void cam_preview(void)
{
    if (!lcd_ok || (MBWB_CAM_getStatus() & MBWB_CAM_STATUS_CAP_BUSY_MASK)) return;

    u32 words[IMG_W / 2U];
    while (MBWB_CAM_readPixels(words, IMG_W / 2U) != 0U) { }
    u16 *pixels = video_display_acquire(&video_display, true);
    const TickType_t start = xTaskGetTickCount();
    const u32 t0 = stopwatch_now();         /* frame rate: wait + transfer */
    const u32 errors = MBWB_CAM_STATUS_SIZE_ERR_MASK | MBWB_CAM_STATUS_FIFO_OVF_MASK;
    u32 count = 0U;
    u32 status;
    /* the same frame also goes to the CNN (live classification) */
    if (cnn_ok) cls_prepare();
    MBWB_CAM_capture(MBWB_CAM_CAPTURE_FIFO_MASK | (cnn_ok ? MBWB_CAM_CAPTURE_DS_MASK : 0U));
    do {
        const u32 n = MBWB_CAM_readPixels(words, IMG_W / 2U);
        for (u32 i = 0; i < n && count < IMG_W * IMG_H; i++) {
            pixels[count++] = (u16)words[i];
            pixels[count++] = (u16)(words[i] >> 16);
        }
        status = MBWB_CAM_getStatus();
        if ((status & MBWB_CAM_STATUS_CAP_DONE_MASK) != 0U &&
            MBWB_CAM_pixelLevel() == 0U) break;
        taskYIELD();
    } while ((xTaskGetTickCount() - start) < pdMS_TO_TICKS(CAM_CAPTURE_MS));
    MBWB_CAM_captureCancel();

    if ((status & (MBWB_CAM_STATUS_CAP_DONE_MASK | errors)) == MBWB_CAM_STATUS_CAP_DONE_MASK &&
        count == IMG_W * IMG_H && MBWB_CAM_pixelLevel() == 0U) {
        cam_cap_clocks += stopwatch_now() - t0;
        cam_cap_ok++;
        const DisplayFrame job = { pixels, CAM_JOB, cam_lcd_div(), 0U };
        video_display_submit(&video_display, &job);
    } else {
        cam_cap_bad++;
        video_display_release(&video_display, pixels);
    }
    if (cnn_ok) {
        if ((status & MBWB_CAM_STATUS_CAP_DONE_MASK) != 0U) cls_frame_done(status);
        else MBWB_ESPSPI_downscaleStart(false, false);
    }
}

/* -------------------------------------------------------------------------- */
/*  Frame rate                                                                */
/* -------------------------------------------------------------------------- */

/***** cam_fps_frame() - CPU path: times each drawn frame and shows the fps once a second *****/
void cam_fps_frame(u32 t0, u32 t1)
{
    static bool started;
    static u32  win_t, frames_n, draw_clocks, cap0, bad0;

    if (cam_fps_reset) {
        cam_fps_reset = false;
        started = false;
    }
    if (started) {
        frames_n++;
        draw_clocks += t1 - t0;
    }
    if (started && (t1 - win_t) < SW_HZ) return;    /* a 1 s window */

    if (started) {                          /* window complete: publish it */
        const u32 captured = cam_cap_ok - cap0;
        cam_fps10        = (u32)(((u64)SW_HZ * 10U * frames_n) / (t1 - win_t));
        cam_draw_ms10    = to_ms10(0U, draw_clocks / frames_n);
        cam_cap_ms10     = captured ? to_ms10(0U, cam_cap_clocks / captured) : 0U;
        cam_win_drawn    = frames_n;
        cam_win_captured = captured;
        cam_win_bad      = cam_cap_bad - bad0;
    }
    /* the next window starts at the end of this frame */
    started = true;
    win_t = t1; frames_n = 0U; draw_clocks = 0U;
    cap0 = cam_cap_ok; bad0 = cam_cap_bad; cam_cap_clocks = 0U;
    if (cam_win_drawn == 0U) return;        /* nothing measured yet */

    sseg_ms10(MBWB_SSEG_HI, cam_fps10);     /* fps, as for the hardware path */
    if (lcd_ok) {
        Str s;
        s_reset(&s); s_ms10(&s, cam_fps10); s_str(&s, " fps");
        lcd_box(0, 26, LCD_W / 2, 30, s.buf, LCD_TEXT, 2U);
        s_reset(&s); s_str(&s, "draw "); s_ms10(&s, cam_draw_ms10); s_str(&s, " ms");
        lcd_box(0, 56, LCD_W / 2, 20, s.buf, LCD_DIM, 1U);
    }
}

/*
 * Hardware path: once a second, the frames the peripheral sent to the LCD
 * (16-bit counters) over the stopwatch time -> fps on the left 7-segment
 * digits and for cam_print_info().  No LCD access.
 */
/***** cam_hw_fps_step() - hardware path: shows the live-view fps once a second *****/
void cam_hw_fps_step(void)
{
    static u32 win_t, lcd0, cut0, skip0, cv0;
    const u32 now = stopwatch_now();
    MBWB_CAM_Info i;

    if (!cam_hw_reset && (now - win_t) < SW_HZ) return;
    MBWB_CAM_getInfo(&i);
    if (!cam_hw_reset) {
        /* the CNN view counts its own pictures (the camera's live view is off) */
        const u32 n = cv_on ? cv_drawn - cv0 : (i.lcd_frames - lcd0) & 0xFFFFU;
        cam_fps10       = (u32)(((u64)SW_HZ * 10U * n) / (now - win_t));
        cam_win_drawn   = n;
        cam_win_cut     = (i.lcd_cut - cut0) & 0xFFFFU;
        cam_win_skipped = (i.lcd_skipped - skip0) & 0xFFFFU;
        sseg_ms10(MBWB_SSEG_HI, cam_fps10);
    }
    cam_hw_reset = false;
    win_t = now; lcd0 = i.lcd_frames; cut0 = i.lcd_cut; skip0 = i.lcd_skipped; cv0 = cv_drawn;
}
