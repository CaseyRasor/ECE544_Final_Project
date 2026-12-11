/**
 * @file    console_task.c
 * @brief   Console task: board-test commands on the USB-UART console.
 *
 * @author    Casey Rasor and Claude
 * @copyright Copyright (c) 2026 Casey Rasor
 * @license   MIT
 *
 * @date    10-Dec-2026
 * @version 1.0
 *
 * @detail
 * The console is the UART Lite at 0x4060_0000 (USB-UART, 115200 baud).
 *
 * scripts/board_test/board_test.py runs every feature without anyone at the
 * board.  Commands, one per line, each answered with one line starting '@':
 *   @sw XXXX   the switches read as hex XXXX (all 16) until "@sw -"
 *   @btn C     one press of a button: C, U, D, L or R (camera mode)
 *   @state     one line: mode, switches, zoom, fps, CNN, stream, viewers ...
 *   @tasks     the FreeRTOS tasks: state, priority, unused stack (words)
 * "@sw" and "@btn" go through BoardIoTask's paths (BoardIo_TestSwitches,
 * BoardIo_TestPress), so the application sees them exactly like the board.
 * The UART Lite RX FIFO holds 16 characters; this task reads it every
 * CONSOLE_POLL_MS, whatever the other tasks are doing.
 */
/* SPDX-License-Identifier: MIT */

#include <string.h>
#include "app.h"
#include "MBWB_BIO.h"

/**
 * @brief test_state()
 *
 * "@state": everything the board test checks, in one line.
 */
static void test_state(void)
{
    const u16 sw = BoardIo_Switches();
    const char *st = cam_state == CAM_OFF ? "wifi" : cam_state == CAM_LIVE ? "live" : "result";
    const char *cls = cls_verdict == -2 ? "-" : cls_verdict < 0 ? "none" : class_names[cls_verdict];
    const bool allowed = cam_state != CAM_OFF && cam_periph_ok && !cam_refused &&
                         (sw & SW_NO_STREAM) == 0U;
    const char *rgb = rgb_now == MBWB_BIO_RGB_OFF ? "off" : (rgb_now & 0xFF00U) ? "green" :
                      (rgb_now & 0xFF0000U) ? "red" : "?";
    Console_Printf("@state mode=%s sw=%04x zoom=%lu max=%lu lcd=%s fps10=%lu view=%s cls=%s rate10=%lu "
                   "res=%lu fail=%lu stream=%s viewers=%ld shown=%ld rgb=%s seq=%lu sent=%lu abort=%lu "
                   "capbad=%lu shots=%lu recov=%lu redo=%lu tp=%u cnn=%u jpg=%s jq=%lu jframes=%lu jdrop=%lu jbad=%lu jresync=%lu\r\n",
                   st, (unsigned)sw, (unsigned long)cam_zoom, (unsigned long)cam_max_zoom(),
                   cam_lcd_mhz(), (unsigned long)cam_fps10, cv_on ? "cnn" : "camera", cls,
                   (unsigned long)cls_rate10, (unsigned long)cls_results, (unsigned long)cls_fails,
                   allowed ? (stream_wanted() ? "watched" : "on") : "off", (long)stream_viewers,
                   (long)vw_shown, rgb, (unsigned long)stream_seq, (unsigned long)stream_sent,
                   (unsigned long)stream_aborts, (unsigned long)stream_cap_bad, (unsigned long)cam_shots,
                   (unsigned long)cam_recoveries, (unsigned long)cam_wake_redo, cam_tp ? 1U : 0U, cnn_ok ? 1U : 0U,
                   !jpg_hw ? "none" : jpg_on ? "on" : stream_hw_jpeg() ? "ready" : "raw",
                   (unsigned long)stream_quality, (unsigned long)jpg_frames, (unsigned long)jpg_drops,
                   (unsigned long)jpg_bad, (unsigned long)jpg_resyncs);
}

/**
 * @brief test_tasks()
 *
 * "@tasks": one line per FreeRTOS task.
 */
static void test_tasks(void)
{
    static TaskStatus_t tasks[12];
    static const char states[] = "XRBSD";   /* running, ready, blocked, suspended, deleted */
    const UBaseType_t n = uxTaskGetSystemState(tasks, 12U, NULL);
    Console_Lock();
    Console_Printf("@tasks %lu tasks, %lu bytes of heap free\r\n", (unsigned long)n,
                   (unsigned long)xPortGetFreeHeapSize());
    for (UBaseType_t i = 0; i < n; i++) {
        const unsigned s = (unsigned)tasks[i].eCurrentState;
        Console_Printf("@task %-9s %c prio %lu stack free %lu\r\n", tasks[i].pcTaskName,
                       s < 5U ? states[s] : '?', (unsigned long)tasks[i].uxCurrentPriority,
                       (unsigned long)tasks[i].usStackHighWaterMark);
    }
    Console_Unlock();
}

/**
 * @brief test_command()
 *
 * Runs one board-test command (the line after the '@').
 */
static void test_command(const char *c)
{
    if (c[0] == 's' && c[1] == 'w' && c[2] == ' ') {
        if (c[3] == '-') {
            BoardIo_TestSwitches(false, 0U);
            Console_Printf("@ok sw board %04x\r\n", (unsigned)MBWB_BIO_getSwitches());
            return;
        }
        u32 v = 0U, n = 0U;
        for (const char *p = c + 3; *p != '\0'; p++, n++) {
            const char h = *p;
            const u32 d = (h >= '0' && h <= '9') ? (u32)(h - '0') : (h >= 'a' && h <= 'f') ? (u32)(h - 'a' + 10) :
                          (h >= 'A' && h <= 'F') ? (u32)(h - 'A' + 10) : 16U;
            if (d > 15U || n >= 4U) { Console_Printf("@err sw %s\r\n", c + 3); return; }
            v = (v << 4) | d;
        }
        if (n == 0U) { Console_Printf("@err sw\r\n"); return; }
        BoardIo_TestSwitches(true, (u16)v);
        Console_Printf("@ok sw %04x\r\n", (unsigned)v);
        return;
    }
    if (c[0] == 'b' && c[1] == 't' && c[2] == 'n' && c[3] == ' ') {
        const u8 b = c[4] == 'C' ? BTN_C : c[4] == 'U' ? BTN_U : c[4] == 'D' ? BTN_D :
                     c[4] == 'L' ? BTN_L : c[4] == 'R' ? BTN_R : 0U;
        if (b == 0U || cam_state == CAM_OFF) { Console_Printf("@err btn %s\r\n", c + 4); return; }
        Console_Printf("@ok btn %c\r\n", c[4]);
        BoardIo_TestPress(b);
        return;
    }
    if (!strcmp(c, "state")) { test_state(); return; }
    if (!strcmp(c, "tasks")) { test_tasks(); return; }
    Console_Printf("@err unknown %s\r\n", c);
}

/**
 * @brief console_step()
 *
 * Collect console characters; a line that starts with '@' is a command.
 */
static void console_step(void)
{
    static char line[24];
    static u32  n;
    static bool lost;
    u32 st;
    while ((st = Xil_In32(CON_STAT)) & (CON_RX_VALID | CON_OVERRUN)) {
        if (st & CON_OVERRUN) lost = true;          /* the line being read is incomplete */
        if (!(st & CON_RX_VALID)) break;
        const char ch = (char)Xil_In32(CON_RX);
        if (ch == '\r' || ch == '\n') {
            line[n] = '\0';
            if (lost && n > 0U) Console_Printf("@err lost characters\r\n");
            else if (n > 1U && line[0] == '@') test_command(line + 1);
            n = 0U;
            lost = false;
        } else if (n < sizeof line - 1U) {
            line[n++] = ch;
        }
    }
}

/***** ConsoleTask() - reads console commands every CONSOLE_POLL_MS *****/
void ConsoleTask(void *unused)
{
    (void)unused;
    TickType_t wake = xTaskGetTickCount();
    for (;;) {
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(CONSOLE_POLL_MS));
        console_step();
    }
}
