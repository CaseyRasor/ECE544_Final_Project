/**
 * @file    display_task.c
 * @brief   Display task: draws queued frames on the LCD; LCD panel drawing
 *          helpers.
 *
 * @author    Casey Rasor and Claude
 * @copyright Copyright (c) 2026 Casey Rasor
 * @license   MIT
 *
 * @date    10-Dec-2026
 * @version 1.0
 *
 * @detail
 * The LCD is the ST7796S behind wb_lcd.
 *
 * LCD layout (320 x 480, portrait):
 *     y   0.. 79   top band: image number / "CAMERA LIVE" / "SHOT n", class, zoom
 *     y  80..399   the picture (320 x 320), result bar over its bottom
 *     y 400..479   bottom band: state | times | scores, or button help
 *
 * Who draws:  the owner of gPipelineMutex (LinkTask for a photo, CameraTask
 * in camera mode) draws the bands itself; whole frames go through
 * video_display (a queue of RGB565 buffers in DDR2) to DisplayTask, so the
 * next frame can be received while this one is drawn.  Before drawing
 * anything else, the pipeline's owner calls video_display_wait(), which
 * returns once DisplayTask is idle.  In camera mode the camera peripheral
 * itself writes the live view into the LCD's FIFO (MBWB_CAM_liveStart) and
 * the CPU must not touch the LCD until MBWB_CAM_liveStop().
 */
/* SPDX-License-Identifier: MIT */

#include <string.h>
#include "app.h"
#include "MBWB_ESPSPI.h"
#include "MBWB_LCD.h"

/* RGB565 frames in DDR2 (see DISPLAY_FRAMES) */
u16 frames[DISPLAY_FRAMES][IMG_W * IMG_H] __attribute__((aligned(4)));
u16 *frame = frames[0];
VideoDisplay video_display;
bool video_layout;
u8   displayed_count;

/* -------------------------------------------------------------------------- */
/*  Drawing helpers                                                           */
/* -------------------------------------------------------------------------- */

/*
 * Text centred in a box; the box is cleared first.  Text too wide for the
 * box is drawn smaller (down to scale 1) and then cut to the characters
 * that fit, so it never runs off the box (or the screen).
 */
/***** lcd_box() - draws text centred in a cleared box *****/
void lcd_box(s32 x, s32 y, s32 w, s32 h, const char *text, u16 fg, u32 scale)
{
    char buf[64];
    size_t n = strlen(text);
    while (scale > 1U && (s32)(MBWB_LCD_FONT_WIDTH * scale * n) > w) scale--;
    const size_t fit = (size_t)(w / (s32)(MBWB_LCD_FONT_WIDTH * scale));
    if (n > fit) n = fit;
    if (n > sizeof buf - 1U) n = sizeof buf - 1U;
    memcpy(buf, text, n);
    buf[n] = '\0';
    s32 tw = (s32)(MBWB_LCD_FONT_WIDTH * scale) * (s32)n;
    s32 th = (s32)(MBWB_LCD_FONT_HEIGHT * scale);
    MBWB_LCD_fillRect(x, y, w, h, LCD_BG);
    MBWB_LCD_drawString(x + (w - tw) / 2, y + (h - th) / 2, buf, fg, LCD_BG, scale);
}

/***** lcd_waiting() - draws the "waiting for an image" screen *****/
void lcd_waiting(void)
{
    if (!lcd_ok) return;
    MBWB_LCD_fillScreen(LCD_BG);
    lcd_box(0, 200, LCD_W, 40, "Waiting for images", LCD_BUSY, 2U);
    lcd_box(0, 240, LCD_W, 24, "type /img all in the ESP32 monitor", LCD_DIM, 1U);
    lcd_box(0, 420, LCD_W, 24, "SW15 up: camera mode", LCD_DIM, 1U);
}

/***** lcd_top() - draws the top band: image number and expected class *****/
void lcd_top(u32 index, u32 label)
{
    Str s;
    const s32 half = LCD_W / 2;
    if (!lcd_ok) return;
    MBWB_LCD_fillRect(0, 0, LCD_W, LCD_PANEL_H, LCD_BG);
    lcd_box(0, 6, half, 20, cam_shot ? "SHOT" : "IMAGE", LCD_DIM, 1U);
    s_reset(&s); s_uint(&s, index);
    lcd_box(0, 26, half, 50, s.buf, LCD_TEXT, 3U);
    if (label < 4U) {
        lcd_box(half, 6, half, 20, "expected", LCD_DIM, 1U);
        lcd_box(half, 30, half, 40, class_names[label], LCD_TEXT, 2U);
    }
}

/***** lcd_bottom_state() - draws the state part of the bottom band ("rx...", "FAILED" ...) *****/
void lcd_bottom_state(const char *state, u16 color)
{
    if (!lcd_ok) return;
    MBWB_LCD_fillRect(0, LCD_BOTTOM_Y, LCD_W, LCD_PANEL_H, LCD_BG);
    lcd_box(0, LCD_BOTTOM_Y, LCD_STATE_W, LCD_PANEL_H, state, color, 2U);
}

/***** lcd_bar() - draws the result bar over the bottom of the image *****/
void lcd_bar(const char *line1, u16 c1, const char *line2)
{
    if (!lcd_ok) return;
    if (line2 == NULL) {
        lcd_box(LCD_IMG_X, LCD_BAR_Y, (s32)IMG_W, LCD_BAR_H, line1, c1, 2U);
        return;
    }
    lcd_box(LCD_IMG_X, LCD_BAR_Y, (s32)IMG_W, LCD_BAR_H / 2, line1, c1, 2U);
    lcd_box(LCD_IMG_X, LCD_BAR_Y + LCD_BAR_H / 2, (s32)IMG_W, LCD_BAR_H / 2, line2, LCD_TEXT, 2U);
}

/**
 * @brief lcd_ms()
 *
 * "24.6 ms" below 100 ms, else "140 ms" (the times column is narrow).
 */
static void lcd_ms(Str *s, u32 ms10)
{
    if (ms10 < 1000U) s_ms10(s, ms10);
    else s_uint(s, (ms10 + 5U) / 10U);
    s_str(s, " ms");
}

/***** lcd_bottom_result() - draws the bottom band after a classification: state, times, scores *****/
void lcd_bottom_result(const char *verdict, u16 color, u32 rx_ms10, u32 cnn_ms10, const s32 *scores)
{
    Str s;
    if (!lcd_ok) return;
    lcd_bottom_state(verdict, color);
    lcd_box(LCD_TIMES_X, LCD_BOTTOM_Y + 4, LCD_TIMES_W, 16, cam_shot ? "capture" : "receive", LCD_DIM, 1U);
    s_reset(&s); lcd_ms(&s, rx_ms10);
    lcd_box(LCD_TIMES_X, LCD_BOTTOM_Y + 20, LCD_TIMES_W, 16, s.buf, LCD_TEXT, 1U);
    lcd_box(LCD_TIMES_X, LCD_BOTTOM_Y + 42, LCD_TIMES_W, 16, "CNN", LCD_DIM, 1U);
    s_reset(&s); lcd_ms(&s, cnn_ms10);
    lcd_box(LCD_TIMES_X, LCD_BOTTOM_Y + 58, LCD_TIMES_W, 16, s.buf, LCD_TEXT, 1U);
    for (u32 i = 0; i < 4U; i++) {
        s_reset(&s); s_str(&s, class_names[i]); s_str(&s, " "); s_int(&s, scores[i]);
        lcd_box(LCD_SCORES_X, LCD_BOTTOM_Y + 4 + 18 * (s32)i, LCD_SCORES_W, 18, s.buf, LCD_TEXT, 1U);
    }
}

/***** lcd_draw_frame() - draws the first rows of the photo frame buffer *****/
void lcd_draw_frame(u32 rows)
{
    if (!lcd_ok || rows == 0U) return;
    MBWB_LCD_setWindow((u32)LCD_IMG_X, (u32)LCD_IMG_Y,
                       (u32)LCD_IMG_X + IMG_W - 1U, (u32)LCD_IMG_Y + rows - 1U);
    MBWB_LCD_writePixels(frame, rows * IMG_W);
}

/* -------------------------------------------------------------------------- */
/*  Browser video pacing                                                      */
/* -------------------------------------------------------------------------- */
/**
 * @brief video_pace()
 *
 * Browser video plays out on a clock.  Frames reach the FPGA unevenly (Wi-Fi
 * and the relay deliver them in bunches; the ESP32 queues them), so instead
 * of drawing each one the moment it is decoded, DisplayTask draws it one
 * frame interval after the previous one.  The interval is the running
 * average of the arrival intervals, 3% shorter while another frame already
 * waits behind this one (12% with two) and 3% longer while none does: the
 * queue settles at about one waiting frame.  The wait sleeps whole RTOS
 * ticks (to within 5 ms of the due time).  A pause over VIDEO_PACE_RESET_MS
 * restarts the clock.
 */
static void video_pace(const DisplayFrame *job)
{
    static u32 last_in, last_out, avg;      /* stopwatch counts */
    static bool running;
    const u32 reset = (SW_HZ / 1000U) * VIDEO_PACE_RESET_MS;
    const u32 now = stopwatch_now();
    if (!running || job->queued_at - last_in > reset) {
        running = true;
        avg = 0U;
        last_in = job->queued_at;
        last_out = now;
        return;
    }
    const u32 d = job->queued_at - last_in;
    last_in = job->queued_at;
    avg = avg ? avg - avg / 8U + d / 8U : d;
    const u32 waiting = video_display_waiting(&video_display);
    const u32 interval = waiting >= 2U ? avg - avg / 8U : waiting ? avg - avg / 32U : avg + avg / 32U;
    const u32 due = last_out + interval;
    if ((s32)(due - now) <= 0 || due - now > reset) {   /* late: show now */
        last_out = now;
        return;
    }
    /* Sleep to the nearest RTOS tick (10 ms): within 5 ms of the due time.
     * A finer wait (yielding until the stopwatch reaches it) took CPU turns
     * from the task receiving the next frame and cost ~10% of the frame rate. */
    const u32 tick = SW_HZ / configTICK_RATE_HZ;
    const u32 ticks = (due - now + tick / 2U) / tick;
    if (ticks > 0U) vTaskDelay((TickType_t)ticks);
    last_out = due;
}

/* -------------------------------------------------------------------------- */
/*  DisplayTask                                                               */
/* -------------------------------------------------------------------------- */

/*
 * Camera pictures (cls == CAM_JOB: the CPU live path and the CNN view) are
 * drawn at once.  Browser video frames (cls = their class) are paced, get the
 * "LIVE VIDEO" panels and their class, and each one finished counts in the
 * ESP32 user status word (USER[15:8]), which is how the ESP32 knows the LCD
 * has room for another.
 */
/***** DisplayTask() - draws each frame queued in video_display, oldest first *****/
void DisplayTask(void *unused)
{
    (void)unused;
    for (;;) {
        DisplayFrame job;
        (void)xQueueReceive(video_display.pending, &job, portMAX_DELAY);
        if (job.cls == CAM_JOB) {
            const u32 t0 = stopwatch_now();
            video_display_draw(&job, LCD_IMG_X, LCD_IMG_Y, IMG_W, IMG_H);
            if (cam_fps_on) cam_fps_frame(t0, stopwatch_now());
            if (cv_on) cv_drawn++;
        } else if (lcd_ok) {
            MBWB_LCD_setClockDivider(job.clock_divider);
            if (!video_layout) {
                MBWB_LCD_fillRect(0, 0, LCD_W, LCD_PANEL_H, LCD_BG);
                lcd_box(0, 20, LCD_W, 40, "LIVE VIDEO", LCD_TEXT, 2U);
                MBWB_LCD_fillRect(0, LCD_BOTTOM_Y, LCD_W, LCD_PANEL_H, LCD_BG);
                video_layout = true;
            }
            video_pace(&job);
            video_display_draw(&job, LCD_IMG_X, LCD_IMG_Y, IMG_W, IMG_H);
            lcd_box(0, LCD_BOTTOM_Y + 24, LCD_W, 32, class_names[job.cls & 3U], LCD_TEXT, 2U);
            MBWB_LCD_waitIdle();
        }
        if (job.cls != CAM_JOB) {
            taskENTER_CRITICAL();
            displayed_count++;
            MBWB_ESPSPI_setUserStatus(link_status | ((u16)displayed_count << 8));
            taskEXIT_CRITICAL();
        }
        video_display_release(&video_display, job.pixels);
    }
}
