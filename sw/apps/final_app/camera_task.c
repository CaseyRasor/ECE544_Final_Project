/**
 * @file    camera_task.c
 * @brief   Camera task: camera mode with the OV5640 (live view, capture,
 *          zoom, recovery).
 *
 * @author    Casey Rasor and Claude
 * @copyright Copyright (c) 2026 Casey Rasor
 * @license   MIT
 *
 * @date    10-Dec-2026
 * @version 1.0
 *
 * @detail
 * The OV5640 sits on Pmods JA/JB behind wb_camera (Wishbone region 6).
 *
 * State machine (cam_state):
 *
 *            SW15 up                BTNC                 BTNU / BTNC / 5 s
 *   CAM_OFF ---------> CAM_LIVE ------------> CAM_RESULT ------------------> CAM_LIVE
 *      ^                  |  BTNL/BTNR zoom, BTND info, SW4/SW13 changes,
 *      |    SW15 down     |  watchdog requests: stay in CAM_LIVE
 *      +------------------+  (from any state)
 *
 * Synchronization:
 *   - BoardIoTask notifies this task on every press or switch change; the
 *     presses come from gButtonQueue (BoardIo_TakeButtons()).
 *   - Camera mode holds gPipelineMutex from cam_enter() to cam_leave(): the
 *     LCD and the link's downscaler (which loads the CNN input) are the
 *     camera's then, and LinkTask refuses ESP32 images.
 *   - WatchdogTask checks the live view once a second and asks for a
 *     restart or a sensor reset through gCameraRequestQueue.
 *   - Live classification uses CnnTask (camera_live.c); raw website frames are
 *     captured here and sent by StreamTask (stream_task.c).
 *
 * Live view: the camera's 320x320 RGB565 frames go straight from wb_camera
 * into the LCD's FIFO (no CPU per pixel), ~25 fps at 50 MHz SPI.
 *   BTNC        freeze: the next whole frame goes to the LCD (where it stays
 *               frozen) and to the CNN downscaler; the CNN starts the moment
 *               the frame is in; the result is shown as for a Wi-Fi image.
 *               SW0 up uses the software CNN.
 *   BTNU        back to the live view (also after CAM_HOLD_MS)
 *   BTNL/BTNR   zoom out / in (1920 .. 320 sensor pixels square)
 *   BTND        camera measurements on the console
 *   SW4         what the CNN sees (camera_live.c)
 *   SW13        LCD clock 50 / 25 MHz with 116 / 232 us camera lines
 * No camera: if the OV5640 does not answer, the peripheral's built-in moving
 * colour bars stand in for it, so the whole path can be tried without one.
 */
/* SPDX-License-Identifier: MIT */

#include "app.h"
#include "MBWB_CAM.h"
#include "MBWB_ESPSPI.h"
#include "MBWB_HW.h"
#include "MBWB_LCD.h"
#include "xstatus.h"

volatile CamState cam_state = CAM_OFF;
bool cam_sensor_ok;                     /* the OV5640 answered and is set up */
bool cam_tp;                            /* test bars instead of the sensor */
bool cam_refused;                       /* SW15 up but no camera peripheral: said so once */
bool cam_cpu_view;                      /* live view through the CPU (CAM_CPU_VIEW) */
bool cv_on;                             /* SW4: the live view shows the CNN input */
bool cam_lost;                          /* the last recovery failed: retrying */
bool cam_lcd_slow;                      /* SW13 up when the live view started */
u32  cam_zoom = CAM_ZOOM_DEFAULT;
u32  cam_shots, cam_wake_redo, cam_recoveries;
static TickType_t cam_t_result;         /* when the last result went up */
static TickType_t cam_t_info;           /* console report due (0 = none) */

/* -------------------------------------------------------------------------- */
/*  LCD speed and zoom limits (SW13)                                          */
/* -------------------------------------------------------------------------- */

/***** cam_line_us() - returns the camera line time in us for the LCD speed (SW13) *****/
u32 cam_line_us(void)
{
    return cam_lcd_slow ? CAM_LINE_US_SLOW : CAM_LINE_US;
}

/***** cam_lcd_div() - returns the LCD clock divider for the LCD speed (SW13) *****/
u8 cam_lcd_div(void)
{
    return cam_lcd_slow ? CAM_LCD_CLKDIV_SLOW : CAM_LCD_CLKDIV;
}

/***** cam_lcd_mhz() - returns the LCD clock as text, "50" or "25" *****/
const char *cam_lcd_mhz(void)
{
    return cam_lcd_slow ? "25" : "50";
}

/***** cam_max_zoom() - returns the highest zoom level the current line time allows *****/
u32 cam_max_zoom(void)
{
    return MBWB_CAM_ov5640MaxZoom(cam_line_us());
}

/**
 * @brief cam_speed_moved()
 *
 * Returns true if SW13 moved since cam_apply_speed().
 */
static bool cam_speed_moved(void)
{
    return ((BoardIo_Switches() & SW_LCD_SLOW) != 0U) != cam_lcd_slow;
}

/* -------------------------------------------------------------------------- */
/*  Console and LCD panels                                                    */
/* -------------------------------------------------------------------------- */

/***** cam_print_info() - prints the camera's measurements on the console *****/
void cam_print_info(void)
{
    MBWB_CAM_Info i;
    Str a, b, c, d;
    MBWB_CAM_getInfo(&i);
    Console_Lock();
    s_reset(&a); s_ms10(&a, i.frame_clocks / 10000U);                     /* ms */
    s_reset(&b); s_ms10(&b, i.frame_clocks ? 1000000000U / i.frame_clocks : 0U); /* fps */
    s_reset(&c); s_ms10(&c, i.line_clocks / 10U);                         /* us */
    s_reset(&d); s_ms10(&d, i.href_clocks / 10U);                         /* us */
    Console_Printf("[camera] %s, zoom %lu (%lu sensor px), LCD %s MHz\r\n",
                   cam_tp ? "test bars (no camera)" : "OV5640", (unsigned long)cam_zoom,
                   (unsigned long)MBWB_CAM_ov5640ZoomSide(cam_zoom), cam_lcd_mhz());
    Console_Printf("         PCLK %lu kHz, frame %s ms (%s fps), line %s us (HREF %s us), last frame %lux%lu\r\n",
                   (unsigned long)i.pclk_khz, a.buf, b.buf, c.buf, d.buf,
                   (unsigned long)i.last_w, (unsigned long)i.last_h);
    Console_Printf("         frames %lu, to the LCD %lu, cut short %lu, skipped %lu, status 0x%06lx, CTRL 0x%03lx\r\n",
                   (unsigned long)i.frames, (unsigned long)i.lcd_frames, (unsigned long)i.lcd_cut,
                   (unsigned long)i.lcd_skipped, (unsigned long)i.status, (unsigned long)MBWB_CAM_getCtrl());
    s_reset(&a); s_ms10(&a, cam_fps10);
    s_reset(&b); s_ms10(&b, cam_draw_ms10);
    s_reset(&c); s_ms10(&c, cam_cap_ms10);
    if (cam_cpu_view)
        Console_Printf("         live view (CPU path) %s fps: LCD draw %s ms/frame, capture %s ms/frame; "
                       "last 1 s: %lu captured, %lu drawn, %lu failed\r\n",
                       a.buf, b.buf, c.buf, (unsigned long)cam_win_captured,
                       (unsigned long)cam_win_drawn, (unsigned long)cam_win_bad);
    else
        Console_Printf("         live view (hardware path, LCD %s MHz) %s fps; last 1 s: %lu frames to the LCD, "
                       "%lu cut short, %lu skipped\r\n", cam_lcd_mhz(), a.buf, (unsigned long)cam_win_drawn,
                       (unsigned long)cam_win_cut, (unsigned long)cam_win_skipped);
    if (cnn_ok && cam_state == CAM_LIVE) {
        s_reset(&a); s_ms10(&a, cls_rate10);
        Console_Printf("         live CNN: %s results/s, %lu results, %lu failed frames, last %s "
                       "(scores %ld %ld %ld %ld; no animal below %d)\r\n", a.buf,
                       (unsigned long)cls_results, (unsigned long)cls_fails,
                       cls_verdict == -2 ? "-" : cls_verdict < 0 ? "no animal" : class_names[cls_verdict],
                       (long)cls_scores[0], (long)cls_scores[1], (long)cls_scores[2], (long)cls_scores[3],
                       (int)CAM_NO_ANIMAL_SCORE);
    }
    if (i.pclk_khz == 0U)
        Console_Printf("         no PCLK: check the JA/JB wiring and the camera's power\r\n");
    else if (i.last_w != MBWB_CAM_IMG_W || i.last_h != MBWB_CAM_IMG_H)
        Console_Printf("         frames are not 320x320: HREF/VSYNC polarity or the camera setup\r\n");
    else if (i.lcd_cut != 0U)
        Console_Printf("         frames cut short: camera lines come faster than the LCD takes them\r\n");
    Console_Unlock();
}

/**
 * @brief cam_top()
 *
 * Top band: "CAMERA LIVE" / "SHOT n" on the left, the zoom on the right.
 */
static void cam_top(const char *label, const char *value)
{
    const s32 half = LCD_W / 2;
    Str s;
    if (!lcd_ok) return;
    MBWB_LCD_fillRect(0, 0, LCD_W, LCD_PANEL_H, LCD_BG);
    lcd_box(0, 6, half, 20, label, LCD_DIM, 1U);
    lcd_box(0, 26, half, 50, value, LCD_TEXT, 3U);
    if (cam_tp) {
        lcd_box(half, 6, half, 20, "no camera", LCD_DIM, 1U);
        lcd_box(half, 30, half, 40, "test bars", LCD_BUSY, 2U);
        return;
    }
    lcd_box(half, 6, half, 20, "zoom", LCD_DIM, 1U);
    s_reset(&s); s_uint(&s, cam_zoom + 1U); s_str(&s, " of "); s_uint(&s, cam_max_zoom() + 1U);
    lcd_box(half, 30, half, 40, s.buf, LCD_TEXT, 2U);
}

/**
 * @brief cam_help()
 *
 * Draws the camera-mode button help in the bottom band.
 */
static void cam_help(void)
{
    if (!lcd_ok) return;
    MBWB_LCD_fillRect(0, LCD_BOTTOM_Y, LCD_W, LCD_PANEL_H, LCD_BG);
    lcd_box(0, LCD_BOTTOM_Y + 2,  LCD_W, 18, "BTNC  capture + classify", LCD_TEXT, 1U);
    lcd_box(0, LCD_BOTTOM_Y + 20, LCD_W, 18, cam_tp ? "(no zoom with the test bars)"
                                                    : "BTNL / BTNR  zoom out / in", LCD_TEXT, 1U);
    lcd_box(0, LCD_BOTTOM_Y + 38, LCD_W, 18, "BTND  camera info on the console", LCD_DIM, 1U);
    lcd_box(0, LCD_BOTTOM_Y + 56, LCD_W, 18, cam_lcd_slow ? "SW13 down: LCD 50 MHz  SW15 down: Wi-Fi"
                                                          : "SW13 up: LCD 25 MHz  SW15 down: Wi-Fi",
            LCD_DIM, 1U);
}

/* -------------------------------------------------------------------------- */
/*  The sensor                                                                */
/* -------------------------------------------------------------------------- */

/**
 * @brief cam_sensor_setup()
 *
 * Reset the OV5640 (RESETB low 5 ms with XCLK running), set it up from
 * scratch for the current zoom and line time, and check that 320x320 frames
 * arrive.  Sets cam_sensor_ok.  Used on entering camera mode and by the
 * live-view recovery.  Takes ~0.2-1 s.
 */
static bool cam_sensor_setup(void)
{
    MBWB_CAM_Ov5640Config cfg;
    u16 id = 0U;

    cam_sensor_ok = false;
    MBWB_CAM_ov5640Defaults(&cfg);
    cfg.line_us = cam_line_us();
    if (cam_zoom > MBWB_CAM_ov5640MaxZoom(cfg.line_us)) cam_zoom = MBWB_CAM_ov5640MaxZoom(cfg.line_us);
    cfg.zoom   = cam_zoom;
    cfg.flip   = CAM_FLIP;
    cfg.mirror = CAM_MIRROR;
    MBWB_CAM_testPattern(false, CAM_TP_PCLKDIV, CAM_TP_HBLANK, CAM_TP_VBLANK);
    MBWB_CAM_ov5640PowerUp();
    if (MBWB_CAM_ov5640ReadId(&id) != XST_SUCCESS) {
        Console_Printf("Camera      no OV5640 on the SCCB bus (chip ID 0x%04x)\r\n", (unsigned)id);
        return false;
    }
    u32 t0 = stopwatch_now();
    int st = MBWB_CAM_ov5640Init(&cfg);
    Str a;
    s_reset(&a); s_ms10(&a, to_ms10(t0, stopwatch_now()));
    Console_Printf("Camera      OV5640 (chip ID 0x%04x) set up in %s ms%s\r\n", (unsigned)id, a.buf,
                   (st == XST_SUCCESS) ? "" : " - some register writes were not acknowledged");
    if (MBWB_CAM_detectPolarity() != XST_SUCCESS) {
        Console_Printf("Camera      no 320x320 frames from the OV5640\r\n");
        cam_print_info();
        (void)MBWB_CAM_ov5640Stream(false);
        return false;
    }
    Console_Printf("Camera      320x320 frames arriving (HREF %s, VSYNC %s edge)\r\n",
                   (MBWB_CAM_getCtrl() & MBWB_CAM_CTRL_HREF_POL_MASK) ? "active low" : "active high",
                   (MBWB_CAM_getCtrl() & MBWB_CAM_CTRL_VSYNC_POL_MASK) ? "falling" : "rising");
    cam_sensor_ok = true;
    return true;
}

/**
 * @brief cam_frames_resume()
 *
 * After a zoom or line-time change (the OV5640 goes to standby and back):
 * wait for two whole 320x320 frames.  Waking from standby fails now and then
 * on the board (about 1 in 10, PCLK stopped or 320x0 frames); then set the
 * sensor up from scratch at once (~0.2 s) instead of leaving the watchdog
 * to notice a blank screen 2-3 s later.
 */
static void cam_frames_resume(int st)
{
    MBWB_CAM_Info i;
    MBWB_CAM_getInfo(&i);
    if (st == XST_SUCCESS) {
        const u32 f0 = i.frames;
        for (u32 t = 0; t < 600U; t += 10U) {
            vTaskDelay(pdMS_TO_TICKS(10U));
            MBWB_CAM_getInfo(&i);
            if (i.pclk_khz != 0U && ((i.frames - f0) & 0xFFFFU) >= 2U &&
                i.last_w == MBWB_CAM_IMG_W && i.last_h == MBWB_CAM_IMG_H) return;
        }
    }
    cam_wake_redo++;
    const u32 bad = MBWB_CAM_ov5640LastBad();
    if (st != XST_SUCCESS)
        Console_Printf("Camera      register 0x%04x did not take (read 0x%02x, wanted 0x%02x%s): "
                       "setting the OV5640 up again\r\n", (unsigned)((bad >> 16) & 0x7FFFU),
                       (unsigned)((bad >> 8) & 0xFFU), (unsigned)(bad & 0xFFU),
                       (bad & 0x80000000UL) ? ", no ACK" : "");
    else
        Console_Printf("Camera      no frames after the timing change (PCLK %lu kHz, last %lux%lu): "
                       "setting the OV5640 up again\r\n", (unsigned long)i.pclk_khz,
                       (unsigned long)i.last_w, (unsigned long)i.last_h);
    (void)MBWB_CAM_ov5640Stream(false);
    if (!cam_sensor_setup()) Console_Printf("Camera      set-up failed: the watchdog will retry\r\n");
}

/**
 * @brief cam_apply_speed_ex()
 *
 * SW13: LCD clock and camera line time (the live view must be off).
 * sensor = false right after a fresh cam_sensor_setup(), which already used
 * this line time and zoom.
 */
static void cam_apply_speed_ex(bool sensor)
{
    cam_lcd_slow = (BoardIo_Switches() & SW_LCD_SLOW) != 0U;
    if (lcd_ok) MBWB_LCD_setClockDivider(cam_lcd_div());
    if (cam_tp) {
        MBWB_CAM_testPattern(true, CAM_TP_PCLKDIV, cam_lcd_slow ? CAM_TP_HBLANK_SLOW : CAM_TP_HBLANK,
                             CAM_TP_VBLANK);
    } else if (sensor) {
        if (cam_zoom > cam_max_zoom()) cam_zoom = cam_max_zoom();
        cam_frames_resume(MBWB_CAM_ov5640SetLineTime(cam_line_us()));    /* + zoom window */
    }
}
/**
 * @brief cam_apply_speed()
 *
 * cam_apply_speed_ex() with the sensor update.
 */
static void cam_apply_speed(void)
{
    cam_apply_speed_ex(true);
}

/* -------------------------------------------------------------------------- */
/*  Going live, entering, leaving                                             */
/* -------------------------------------------------------------------------- */

/**
 * @brief cam_go_live()
 *
 * Redraw the camera panels after any queued picture finishes, then live.
 */
static void cam_go_live(void)
{
    video_display_wait(&video_display);
    cls_stop();                             /* disarm the CNN frame */
    MBWB_CAM_liveStop();                    /* the LCD is ours until liveStart */
    if (cam_speed_moved()) cam_apply_speed();
    cam_cpu_view = CAM_CPU_VIEW;
    cv_on = cnn_ok && lcd_ok && !cam_cpu_view && (BoardIo_Switches() & SW_CNN_VIEW) != 0U;
    cam_top(cv_on ? "WHAT THE CNN SEES" : cam_cpu_view ? "CAMERA (CPU path)" : "CAMERA (hw path)",
            cv_on ? "128x128" : "LIVE");
    if (cv_on) {                            /* until the first CNN picture */
        MBWB_LCD_fillRect(LCD_IMG_X, LCD_IMG_Y, (s32)IMG_W, (s32)IMG_H, LCD_BG);
        lcd_box(0, LCD_IMG_Y + 120, LCD_W, 40, "CNN input...", LCD_BUSY, 2U);
    }
    cls_reset();
    if (cnn_ok) {
        if (lcd_ok) MBWB_LCD_fillRect(0, LCD_BOTTOM_Y, LCD_W, LCD_PANEL_H, LCD_BG);
        cls_band();                         /* "classifying..." */
    } else {
        cam_help();
    }
    BoardIo_SetLeds((u16)((BoardIo_Switches() & SW_MODES) | SW_CAMERA));
    stopwatch_init();
    cam_win_drawn = 0U;                     /* DisplayTask idle: safe to clear */
    cam_fps10     = 0U;
    cam_fps_reset = true;
    cam_hw_reset  = true;
    cam_fps_on    = cam_cpu_view;
    sseg_blank(MBWB_SSEG_HI);
    if (!cam_cpu_view && !cv_on && lcd_ok) MBWB_CAM_liveStart((u32)LCD_IMG_X, (u32)LCD_IMG_Y);
    cam_lost = false;
    Watchdog_Arm(1500U, true, 0U);          /* the first frames after a change */
    cam_state = CAM_LIVE;
}

/**
 * @brief cam_enter()
 *
 * SW15 up: take the pipeline, set up the camera (or the test bars), go live.
 */
static void cam_enter(void)
{
    (void)xSemaphoreTake(gPipelineMutex, portMAX_DELAY);    /* a photo finishes first */
    Console_Printf("\r\n=== camera mode (SW15 up) ===\r\n");
    video_display_wait(&video_display);         /* queued browser video first */
    video_layout = false;
    set_link_status(STATUS_CAMERA);             /* no video while the camera runs */
    if (!cam_periph_ok) {
        Console_Printf("Camera      no camera peripheral (region 6) in this bitstream\r\n");
        if (lcd_ok) lcd_box(0, 304, LCD_W, 24, "No camera peripheral in this bitstream", LCD_BAD, 1U);
        cam_refused = true;
        (void)xSemaphoreGive(gPipelineMutex);
        return;
    }
    if (lcd_ok) {
        MBWB_LCD_fillScreen(LCD_BG);
        lcd_box(0, 200, LCD_W, 40, "Camera...", LCD_BUSY, 2U);
    }
    MBWB_ESPSPI_downscaleStart(false, false);
    MBWB_CAM_setDownscalerOwner(true);
    /* Every entry resets the OV5640 and sets it up from scratch (~0.2 s):
     * waking it from software standby failed about 1 in 10 times. */
    cam_lcd_slow = (BoardIo_Switches() & SW_LCD_SLOW) != 0U;   /* line time for the setup */
    if (!cam_sensor_setup()) {
        Console_Printf("Camera      using the test bars\r\n");
    }
    cam_tp = !cam_sensor_ok;
    cam_apply_speed_ex(false);
    sseg_blank(MBWB_SSEG_HI);
    sseg_blank(MBWB_SSEG_LO);
    BoardIo_DropButtons();                      /* presses from before camera mode */
    cam_go_live();
    cam_t_info = xTaskGetTickCount() + pdMS_TO_TICKS(1000U);
    Console_Printf("Camera      live, CNN classifying continuously: BTNC freeze + details, BTNL/BTNR zoom, "
                   "BTND info, SW15 down for Wi-Fi images\r\n");
}

/**
 * @brief cam_leave()
 *
 * SW15 down: give the LCD and the downscaler back to the Wi-Fi image path.
 */
static void cam_leave(void)
{
    video_display_wait(&video_display);
    cam_fps_on = false;
    cv_on = false;
    cls_stop();
    MBWB_CAM_captureCancel();
    MBWB_CAM_liveStop();
    MBWB_ESPSPI_downscaleStart(false, false);
    MBWB_CAM_setDownscalerOwner(false);
    if (cam_sensor_ok) (void)MBWB_CAM_ov5640Stream(false);      /* software standby */
    MBWB_CAM_testPattern(false, CAM_TP_PCLKDIV, CAM_TP_HBLANK, CAM_TP_VBLANK);
    if (lcd_ok) MBWB_LCD_setClockDivider((BoardIo_Switches() & SW_LCD_SLOW) ? LCD_CLKDIV_SLOW : LCD_CLKDIV);
    cam_state = CAM_OFF;
    BoardIo_DropButtons();
    Stream_Stop();                              /* a frame part-way out goes out whole */
    BoardIo_SetLeds(BoardIo_Switches() & SW_MODES);
    video_layout = false;
    set_link_status(STATUS_IDLE);
    lcd_waiting();
    sseg_ready();
    Console_Printf("=== Wi-Fi image mode (SW15 down) ===\r\n");
    (void)xSemaphoreGive(gPipelineMutex);
}

/* -------------------------------------------------------------------------- */
/*  Watchdog requests                                                         */
/* -------------------------------------------------------------------------- */

/**
 * @brief cam_recover()
 *
 * Reset the sensor and set it up again; on failure retry in CAM_RETRY_MS.
 */
static void cam_recover(const char *why)
{
    video_display_wait(&video_display);
    cam_fps_on = false;
    cls_stop();
    MBWB_CAM_captureCancel();
    MBWB_CAM_liveStop();
    cam_recoveries++;
    Console_Printf("[camera] %s: resetting and setting up the OV5640 again (recovery %lu)\r\n",
                   why, (unsigned long)cam_recoveries);
    if (!cam_lost) cam_print_info();        /* what it looked like (once per loss) */
    if (lcd_ok) {
        MBWB_LCD_fillRect(LCD_IMG_X, LCD_IMG_Y, (s32)IMG_W, (s32)IMG_H, LCD_BG);
        lcd_box(0, LCD_IMG_Y + 120, LCD_W, 40, "Resetting camera", LCD_BUSY, 2U);
        lcd_box(0, LCD_IMG_Y + 160, LCD_W, 20, why, LCD_DIM, 1U);
    }
    (void)MBWB_CAM_ov5640Stream(false);
    cam_lcd_slow = (BoardIo_Switches() & SW_LCD_SLOW) != 0U;   /* line time for the setup */
    if (cam_sensor_setup()) {
        cam_lost = false;
        cam_apply_speed_ex(false);
        cam_go_live();
        Console_Printf("[camera] recovered: live again\r\n");
        return;
    }
    cam_lost = true;
    Console_Printf("[camera] still no good frames: retrying in %lu s (check the JA/JB wires and 3.3V)\r\n",
                   (unsigned long)(CAM_RETRY_MS / 1000U));
    if (lcd_ok) lcd_box(0, LCD_IMG_Y + 120, LCD_W, 40, "Camera lost: retrying", LCD_BAD, 2U);
    Watchdog_Arm(CAM_RETRY_MS, false, 1U);  /* retry straight after the wait */
}

/**
 * @brief cam_watchdog_step()
 *
 * A request from WatchdogTask, if one is waiting and still current.
 */
static void cam_watchdog_step(void)
{
    CamRequest req;
    if (xQueueReceive(gCameraRequestQueue, &req, 0) != pdPASS) return;
    if (req.gen != Watchdog_Generation()) return;      /* the view changed since */
    if (req.kind == CAM_REQ_RESTART_LIVE) {
        Console_Printf("[camera] LCD frozen: restarting the live view\r\n");
        cam_go_live();                                  /* also re-arms the watchdog */
    } else {
        cam_recover(req.why);
    }
}

/* -------------------------------------------------------------------------- */
/*  Zoom and capture                                                          */
/* -------------------------------------------------------------------------- */

/**
 * @brief cam_zoom_step()
 *
 * Zooms out (dir < 0) or in (dir > 0) by one level, then restarts the live view.
 */
static void cam_zoom_step(int dir)
{
    if (cam_tp) {
        Console_Printf("[camera] test bars: no zoom\r\n");
        return;
    }
    u32 z = cam_zoom;
    if (dir < 0 && z > 0U) z--;
    if (dir > 0 && z < cam_max_zoom()) z++;
    if (z == cam_zoom) return;
    cam_zoom = z;
    cls_stop();
    MBWB_CAM_liveStop();                    /* no half-zoomed frame on the LCD */
    const int zst = MBWB_CAM_ov5640SetZoom(cam_zoom);
    Console_Printf("[camera] zoom %lu: %lu sensor pixels square\r\n", (unsigned long)cam_zoom,
                   (unsigned long)MBWB_CAM_ov5640ZoomSide(cam_zoom));
    cam_frames_resume(zst);
    cam_go_live();
}

/**
 * @brief cam_capture()
 *
 * BTNC: capture the next whole frame to the LCD (frozen there) and the CNN
 * downscaler, start the CNN the moment the frame is in, show the result.
 */
static void cam_capture(void)
{
    video_display_wait(&video_display);
    cls_stop();                             /* disarm the live CNN frame */
    cam_fps_on = false;                     /* the shot is not live view */
    const u32 index = ++cam_shots;
    const u16 sw = BoardIo_Switches();
    u32 status = 0U, ds_words = 0U;
    Str s;

    cam_shot = true;
    mode.sw       = sw & SW_MODES;
    mode.soft_cnn = (sw & SW_SOFT_CNN) != 0U;
    mode.caches   = (sw & SW_NO_CACHE) == 0U;
    caches_apply(mode.caches);
    BoardIo_SetLeds((u16)(mode.sw | SW_CAMERA));
    Console_Printf("[shot %lu] capture (%s CNN, zoom %lu%s)...\r\n", (unsigned long)index,
                   mode.soft_cnn ? "software" : "hardware", (unsigned long)cam_zoom, cam_tp ? ", test bars" : "");

    /* The CNN input comes from the downscaler, fed by the camera (DS_OWN). */
    if (cnn_ok) Cnn_Abort();                                /* clear a partial load */
    MBWB_ESPSPI_downscaleStart(cnn_ok, false);             /* restart at row 0, RGB565 */

    if (cv_on && lcd_ok) {          /* CNN view: the LCD's window is wherever the CPU drew last */
        MBWB_LCD_setWindow(LCD_IMG_X, LCD_IMG_Y, LCD_IMG_X + IMG_W - 1U, LCD_IMG_Y + IMG_H - 1U);
        MBWB_LCD_waitIdle();
    }
    stopwatch_init();
    const u32 t_start = stopwatch_now();
    MBWB_CAM_capture(MBWB_CAM_CAPTURE_LCD_MASK | (cnn_ok ? MBWB_CAM_CAPTURE_DS_MASK : 0U));
    bool ok = MBWB_CAM_waitCapture(CAM_CAPTURE_MS, &status) == XST_SUCCESS;
    const u32 t_rx = stopwatch_now();
    if (cnn_ok) {
        /* The downscaler's last words leave its pipeline a few clocks after
         * the camera's last pixel (which ends the capture). */
        for (int i = 0; i < 100; i++) {
            ds_words = MBWB_ESPSPI_getDownscaleCount();
            if (!ok || ds_words >= CNN_INPUT_BYTES / 4U) break;
        }
        if (ok && ds_words != CNN_INPUT_BYTES / 4U) ok = false;
    }
    MBWB_ESPSPI_downscaleStart(false, false);

    /* ---- START the CNN at once ---- */
    const bool classify = ok && cnn_ok;
    if (classify) Cnn_Start(CNN_TIMEOUT_MS);

    /* ---- while the CNN runs: the LCD finishes the frozen frame, then the panels ---- */
    const u32 t_ov0 = stopwatch_now();
    MBWB_CAM_captureCancel();
    MBWB_CAM_liveStop();            /* live is already off after an LCD capture; waits for the LCD */
    s_reset(&s); s_uint(&s, index);
    cam_top("SHOT", s.buf);
    lcd_bottom_state(classify ? "CNN..." : "FAILED", classify ? LCD_BUSY : LCD_BAD);
    const u32 t_ov1 = stopwatch_now();
    s_reset(&s); s_ms10(&s, to_ms10(t_start, t_rx));
    Console_Printf("[shot %lu] frame captured in %s ms (waits for the next frame start)%s\r\n",
                   (unsigned long)index, s.buf, ok ? "" : " - FAILED");
    if (!ok) {
        Console_Printf("[shot %lu] status 0x%06lx%s%s%s%s, %lu CNN input words\r\n", (unsigned long)index,
                       (unsigned long)status,
                       (status & MBWB_CAM_STATUS_CAP_DONE_MASK) ? "" : " (no whole frame: timeout)",
                       (status & MBWB_CAM_STATUS_SIZE_ERR_MASK) ? " (frame not 320x320)" : "",
                       (status & MBWB_CAM_STATUS_LCD_OVF_MASK) ? " (LCD too slow)" : "",
                       (status & MBWB_CAM_STATUS_FIFO_OVF_MASK) ? " (pixel FIFO overflow)" : "",
                       (unsigned long)ds_words);
        cam_print_info();
    }
    const u32 t_ov2 = stopwatch_now();

    if (!classify) {
        lcd_bar(ok ? "No CNN" : "Capture failed", ok ? LCD_BUSY : LCD_BAD, NULL);
        sseg_blank(MBWB_SSEG_HI);
        if (ok) sseg_ms10(MBWB_SSEG_LO, to_ms10(t_start, t_rx));
        else    sseg_err(MBWB_SSEG_LO);
    } else {
        cnn_result(index, 0xFFU, t_start, t_rx, t_ov0, t_ov1, t_ov2, "LCD panels");
    }
    cam_shot = false;
    cam_t_result = xTaskGetTickCount();
    cam_state = CAM_RESULT;
}

/* -------------------------------------------------------------------------- */
/*  CameraTask                                                                */
/* -------------------------------------------------------------------------- */

/**
 * @brief cam_step()
 *
 * One step of camera mode: buttons, switches, watchdog, result hold.
 */
static void cam_step(void)
{
    const u8 p = BoardIo_TakeButtons();

    if (cam_t_info != 0U && (s32)(xTaskGetTickCount() - cam_t_info) >= 0) {
        cam_t_info = 0U;
        cam_print_info();
    }
    if (cam_state == CAM_LIVE) {
        cam_watchdog_step();                /* may restart the view or reset the camera */
        if (p & BTN_C)      cam_capture();
        else if (p & BTN_L) cam_zoom_step(-1);
        else if (p & BTN_R) cam_zoom_step(+1);
        else if (p & BTN_D) cam_print_info();
        else if (((BoardIo_Switches() & SW_CNN_VIEW) != 0U) != cv_on && cnn_ok && lcd_ok) {
            Console_Printf("[camera] %s\r\n", cv_on ? "camera view (SW4 down)" : "what the CNN sees (SW4 up)");
            cam_go_live();
        } else if (cam_speed_moved()) {
            video_display_wait(&video_display);
            cls_stop();
            MBWB_CAM_liveStop();
            cam_apply_speed();              /* SW13 moved: LCD clock + camera lines */
            Console_Printf("[camera] LCD %s MHz, %lu us camera lines, zoom %lu\r\n", cam_lcd_mhz(),
                           (unsigned long)cam_line_us(), (unsigned long)cam_zoom);
            cam_go_live();
        } else if (cam_cpu_view) {
            cam_preview();                  /* also classifies the frame */
        } else {
            cam_hw_fps_step();
            cls_step();                     /* live classification */
        }
        return;
    }
    if (cam_state == CAM_RESULT) {
        if ((p & (BTN_U | BTN_C)) != 0U ||
            (xTaskGetTickCount() - cam_t_result) >= pdMS_TO_TICKS(CAM_HOLD_MS)) {
            cam_go_live();
            if (p & BTN_C) cam_capture();
        } else if (p & BTN_D) {
            cam_print_info();
        }
    }
}

/***** CameraTask() - runs camera mode: enters and leaves on SW15, then one cam_step() per wake-up *****/
void CameraTask(void *unused)
{
    (void)unused;
    for (;;) {
        /* SW15: camera mode or Wi-Fi images */
        const bool wanted = (BoardIo_Switches() & SW_CAMERA) != 0U;
        if (wanted && cam_state == CAM_OFF && !cam_refused) cam_enter();
        else if (!wanted && cam_state != CAM_OFF) cam_leave();
        if (!wanted) cam_refused = false;

        if (cam_state == CAM_OFF) {
            /* Nothing to do until a switch moves (BoardIoTask notifies). */
            BoardIo_DropButtons();
            (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        cam_step();
        /* Streaming: back as soon as the other busy tasks had a turn.  Else
         * once a tick, or at once for a button, a switch or the watchdog. */
        if (Stream_Busy()) taskYIELD();
        else (void)ulTaskNotifyTake(pdTRUE, 1);
    }
}
