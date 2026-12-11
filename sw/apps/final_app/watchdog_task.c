/**
 * @file    watchdog_task.c
 * @brief   Watchdog task: checks the camera live view once a second and asks
 *          the Camera task to fix it.
 *
 * @author    Casey Rasor and Claude
 * @copyright Copyright (c) 2026 Casey Rasor
 * @license   MIT
 *
 * @date    10-Dec-2026
 * @version 1.0
 *
 * @detail
 * Camera only, not the test bars, and only in CAM_LIVE.  Once a second:
 * PCLK running, the last frame 320x320 and >= CAM_HEALTH_MIN_FRAMES new
 * frames, and on the hardware path >= CAM_HEALTH_MIN_FRAMES of them on the
 * LCD.  The camera can be fine while the LCD shows a frozen picture: then
 * the live view is restarted once (CAM_REQ_RESTART_LIVE); a second stall in
 * a row counts as bad.  Two bad seconds in a row (a power dip or a RESET/PWDN
 * glitch resets the sensor to its defaults; a loose wire garbles the sync)
 * -> CAM_REQ_RECOVER: CameraTask resets the sensor and sets it up again,
 * retrying every CAM_RETRY_MS until it works or SW15 goes down.
 *
 * Synchronization:
 *   WatchdogTask --CamRequest--> gCameraRequestQueue --> CameraTask (+ notification)
 *   CameraTask calls Watchdog_Arm() whenever it (re)starts the live view.
 *   Each Arm starts a new generation; a request carries the generation its
 *   measurement belongs to, and CameraTask drops it if the view was
 *   restarted since (e.g. a zoom stopped the frames on purpose).
 */
/* SPDX-License-Identifier: MIT */

#include <string.h>
#include "app.h"
#include "MBWB_CAM.h"
#include "MBWB_HW.h"

/* Under taskENTER_CRITICAL (written by both tasks) */
static TickType_t wd_next;              /* next check */
static bool       wd_first;             /* the next check only takes the frame count */
static u32        wd_bad;               /* bad seconds in a row */
static volatile u32 wd_gen;             /* Watchdog_Arm() generation */
/* WatchdogTask only */
static u32  wd_frames, wd_lcd;          /* counters at the last check */
static bool wd_lcd_restarted;           /* the last LCD stall restarted the live view */

/***** Watchdog_Arm() - starts a new watch period (and generation) after the live view (re)starts *****/
void Watchdog_Arm(u32 delay_ms, bool first, u32 bad)
{
    taskENTER_CRITICAL();
    wd_next  = xTaskGetTickCount() + pdMS_TO_TICKS(delay_ms);
    wd_first = first;
    wd_bad   = bad;
    wd_gen++;
    taskEXIT_CRITICAL();
}

/***** Watchdog_Generation() - returns the current watch generation *****/
u32 Watchdog_Generation(void)
{
    return wd_gen;
}

/**
 * @brief WatchdogRequest()
 *
 * Sends a restart or recover request to CameraTask and notifies it.
 */
static void WatchdogRequest(u32 kind, u32 gen, const char *why)
{
    CamRequest req;
    req.kind = kind;
    req.gen  = gen;
    strncpy(req.why, why, sizeof(req.why) - 1U);
    req.why[sizeof(req.why) - 1U] = '\0';
    if (xQueueSend(gCameraRequestQueue, &req, 0) == pdPASS) xTaskNotifyGive(gCameraTask);
}

/**
 * @brief WatchdogCheck()
 *
 * One check, if one is due.
 */
static void WatchdogCheck(void)
{
    MBWB_CAM_Info i;
    Str s;
    u32 gen;
    bool first;

    if (cam_state != CAM_LIVE || cam_tp) return;
    taskENTER_CRITICAL();
    const bool due = (s32)(xTaskGetTickCount() - wd_next) >= 0;
    gen   = wd_gen;
    first = wd_first;
    if (due) {
        wd_next  = xTaskGetTickCount() + pdMS_TO_TICKS(1000U);
        wd_first = false;
    }
    taskEXIT_CRITICAL();
    if (!due) return;

    MBWB_CAM_getInfo(&i);
    const u32 frames = (i.frames - wd_frames) & 0xFFFFU;
    const u32 lcd    = (i.lcd_frames - wd_lcd) & 0xFFFFU;
    wd_frames = i.frames;
    wd_lcd    = i.lcd_frames;
    if (first) return;

    s_reset(&s);
    if (i.pclk_khz == 0U)                    s_str(&s, "no PCLK");
    else if (i.last_w != MBWB_CAM_IMG_W || i.last_h != MBWB_CAM_IMG_H) {
        s_str(&s, "frames ");  s_uint(&s, i.last_w); s_str(&s, "x"); s_uint(&s, i.last_h);
    }
    else if (frames < CAM_HEALTH_MIN_FRAMES) {
        s_uint(&s, frames); s_str(&s, " frames in 1 s");
    }
    else if (!cam_cpu_view && !cv_on && lcd_ok && !cam_lost && lcd < CAM_HEALTH_MIN_FRAMES) {
        /* the camera is fine, but its frames are not reaching the LCD */
        Console_Printf("[camera] %lu camera frames but %lu on the LCD in 1 s (cut %lu, skipped %lu, "
                       "live %u, LCD FIFO %lu)\r\n", (unsigned long)frames, (unsigned long)lcd,
                       (unsigned long)i.lcd_cut, (unsigned long)i.lcd_skipped,
                       MBWB_CAM_liveIsOn() ? 1U : 0U,
                       (unsigned long)((Xil_In32(MBWB_LCD_BASEADDR + MBWB_LCD_STATUS_REG) &
                                        MBWB_LCD_STATUS_LEVEL_MASK) >> MBWB_LCD_STATUS_LEVEL_SHIFT));
        if (!wd_lcd_restarted) {
            wd_lcd_restarted = true;
            WatchdogRequest(CAM_REQ_RESTART_LIVE, gen, "LCD frozen");
            return;
        }
        s_str(&s, "LCD frozen");
    }
    u32 bad = 0U;
    taskENTER_CRITICAL();
    if (gen == wd_gen) {                    /* not re-armed meanwhile */
        if (s.n == 0U && !cam_lost) wd_bad = 0U;   /* healthy */
        else bad = ++wd_bad;
    }
    taskEXIT_CRITICAL();
    if (s.n == 0U && !cam_lost) {
        wd_lcd_restarted = false;
        return;
    }
    if (s.n == 0U) s_str(&s, "camera lost");
    if (bad >= 2U) WatchdogRequest(CAM_REQ_RECOVER, gen, s.buf);
}

/***** WatchdogTask() - runs one health check every WATCHDOG_POLL_MS *****/
void WatchdogTask(void *unused)
{
    (void)unused;
    TickType_t wake = xTaskGetTickCount();
    for (;;) {
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(WATCHDOG_POLL_MS));
        WatchdogCheck();
    }
}
