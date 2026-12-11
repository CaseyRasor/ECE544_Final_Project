/**
 * @file    boardio_task.c
 * @brief   BoardIo task: switches, buttons, LEDs and 7-segment display, woken
 *          by the board I/O interrupt.
 *
 * @author    Casey Rasor and Claude
 * @copyright Copyright (c) 2026 Casey Rasor
 * @license   MIT
 *
 * @date    10-Dec-2026
 * @version 1.0
 *
 * @detail
 * Synchronization (the pattern of the FreeRTOS demo app, mbc_wb_freertos_demo.c):
 *
 *   board I/O ISR (MBWB_BIO_INTERRUPT_ID, any button or switch changed)
 *      -> clears IRQ_STATUS, gives gBoardIoSemaphore
 *      -> BoardIoTask reads the buttons and switches
 *           -> each new press (after BTN_LOCKOUT_MS) into gButtonQueue
 *           -> any press or switch change: task notification to CameraTask
 *
 * The other tasks never read the board directly: BoardIo_Switches() and
 * BoardIo_TakeButtons().  The board-test console ("@sw", "@btn") feeds the
 * same paths, so a test drives the application exactly like the board does.
 * BoardIoTask also reads the inputs every BOARDIO_POLL_MS, so nothing is lost
 * if an interrupt is.
 *
 * The 7-segment display is shared (LinkTask: results, CameraTask: fps and
 * shots, StreamTask: website viewers), so every write takes gSsegMutex.
 * LEDs and RGB LEDs are single register writes and need no mutex.
 */
/* SPDX-License-Identifier: MIT */

#include "app.h"
#include "MBWB_BIO.h"
#include "MBWB_HW.h"
#include "MBWB_SSEG.h"

/* -------------------------------------------------------------------------- */
/*  State                                                                     */
/* -------------------------------------------------------------------------- */

static volatile u32 gIsrStatus;         /* IRQ_STATUS seen by the last interrupt */
static volatile u32 gBoardIoIrqCount;   /* interrupts taken (diagnostics) */

static volatile bool test_sw_on;        /* "@sw XXXX" given: switches read test_sw */
static volatile u16  test_sw;
static u16           sw_seen;           /* switches at the last check (BoardIoTask) */
static u8            btn_prev;          /* buttons held at the last check */
static TickType_t    btn_t_last;        /* last accepted press */

/* -------------------------------------------------------------------------- */
/*  Interrupt                                                                 */
/* -------------------------------------------------------------------------- */

/**
 * @brief BoardIoIntrHandler()
 *
 * Board I/O interrupt: clear the cause and wake BoardIoTask.
 *
 * Level-sensitive: every status bit seen is written back (W1C) before
 * returning.  The task reads the inputs itself, so a burst of switch bounce
 * interrupts costs one task wake-up.
 */
static void BoardIoIntrHandler(void *CallbackRef)
{
    BaseType_t woken = pdFALSE;
    (void)CallbackRef;

    gIsrStatus = MBWB_BIO_getInterruptStatus();
    MBWB_BIO_clearInterruptStatus(gIsrStatus);
    gBoardIoIrqCount++;
    (void)xSemaphoreGiveFromISR(gBoardIoSemaphore, &woken);
    portYIELD_FROM_ISR(woken);
}

/**
 * @brief InitBoardIoInterrupt()
 *
 * Install the handler and enable the button and switch interrupts.
 * Called by BoardIoTask (the scheduler is running).
 */
static void InitBoardIoInterrupt(void)
{
    MBWB_BIO_setInterruptEnable(0U);                    /* source off */
    MBWB_BIO_clearInterruptStatus(BOARDIO_INPUT_IRQ_MASK);   /* nothing pending */
    if (xPortInstallInterruptHandler(MBWB_BIO_INTERRUPT_ID, (XInterruptHandler)BoardIoIntrHandler,
                                     NULL) != pdPASS) {
        Console_Printf("BoardIO     cannot install the interrupt handler: polling every %u ms\r\n",
                       (unsigned)BOARDIO_POLL_MS);
        return;
    }
    vPortEnableInterrupt(MBWB_BIO_INTERRUPT_ID);
    MBWB_BIO_setInterruptEnable(BOARDIO_INPUT_IRQ_MASK);
}

/* -------------------------------------------------------------------------- */
/*  Task                                                                      */
/* -------------------------------------------------------------------------- */

/**
 * @brief BoardIoUpdate()
 *
 * Read the inputs: new presses into the queue, changes to CameraTask.
 */
static void BoardIoUpdate(void)
{
    bool changed = false;
    const u8 b = (u8)(MBWB_BIO_getButtons() & BTN_ALL);
    u8 pressed = b & (u8)~btn_prev;
    btn_prev = b;
    if (pressed != 0U &&
        (xTaskGetTickCount() - btn_t_last) >= pdMS_TO_TICKS(BTN_LOCKOUT_MS)) {
        btn_t_last = xTaskGetTickCount();
        (void)xQueueSend(gButtonQueue, &pressed, 0);
        changed = true;
    }
    const u16 s = BoardIo_Switches();
    if (s != sw_seen) {
        sw_seen = s;
        changed = true;
    }
    if (changed && gCameraTask != NULL) xTaskNotifyGive(gCameraTask);
}

/***** BoardIoTask() - waits for the board I/O interrupt (or BOARDIO_POLL_MS) and handles the inputs *****/
void BoardIoTask(void *unused)
{
    (void)unused;
    sw_seen = BoardIo_Switches();
    InitBoardIoInterrupt();
    for (;;) {
        /* The ISR gives the semaphore; the timeout is the polling fallback. */
        (void)xSemaphoreTake(gBoardIoSemaphore, pdMS_TO_TICKS(BOARDIO_POLL_MS));
        BoardIoUpdate();
    }
}

/* -------------------------------------------------------------------------- */
/*  Inputs for the other tasks                                                */
/* -------------------------------------------------------------------------- */

/***** BoardIo_Switches() - returns the switches (the console's test value while one is set) *****/
u16 BoardIo_Switches(void)
{
    return test_sw_on ? test_sw : MBWB_BIO_getSwitches();
}

/***** BoardIo_TakeButtons() - returns every press queued since the last call, as one BTN_* mask *****/
u8 BoardIo_TakeButtons(void)
{
    u8 all = 0U, b;
    while (xQueueReceive(gButtonQueue, &b, 0) == pdPASS) all |= b;
    return all;
}

/***** BoardIo_DropButtons() - discards the queued presses *****/
void BoardIo_DropButtons(void)
{
    (void)xQueueReset(gButtonQueue);
}

/***** BoardIo_TestSwitches() - sets or clears the console's switch override ("@sw") *****/
void BoardIo_TestSwitches(bool on, u16 value)
{
    test_sw    = value;
    test_sw_on = on;
    (void)xSemaphoreGive(gBoardIoSemaphore);    /* BoardIoTask: look at them now */
}

/***** BoardIo_TestPress() - queues one button press from the console ("@btn") *****/
void BoardIo_TestPress(u8 button)
{
    (void)xQueueSend(gButtonQueue, &button, 0);
    if (gCameraTask != NULL) xTaskNotifyGive(gCameraTask);
}

/* -------------------------------------------------------------------------- */
/*  LEDs                                                                      */
/* -------------------------------------------------------------------------- */

/***** BoardIo_SetLeds() - sets the 16 LEDs *****/
void BoardIo_SetLeds(u16 value)
{
    MBWB_BIO_setLEDs(value);
}

/***** BoardIo_SetRgb() - sets both RGB LEDs *****/
void BoardIo_SetRgb(u32 value)
{
    MBWB_BIO_setRGB(MBWB_BIO_RGB1, value);
    MBWB_BIO_setRGB(MBWB_BIO_RGB2, value);
}

/* -------------------------------------------------------------------------- */
/*  Seven-segment display                                                     */
/* -------------------------------------------------------------------------- */

#define SS_BLANK            MBWB_SSEG_CC_SPACE

/**
 * @brief sseg_lock()
 *
 * gSsegMutex once the scheduler runs (the boot screen is drawn before).
 */
static void sseg_lock(void)
{
    if (xTaskGetSchedulerState() == taskSCHEDULER_RUNNING)
        (void)xSemaphoreTake(gSsegMutex, portMAX_DELAY);
}

/**
 * @brief sseg_unlock()
 *
 * Gives gSsegMutex back (see sseg_lock()).
 */
static void sseg_unlock(void)
{
    if (xTaskGetSchedulerState() == taskSCHEDULER_RUNNING)
        (void)xSemaphoreGive(gSsegMutex);
}

/***** sseg_ready() - shows "rEAd4" on the 7-segment display (there is no 'y') *****/
void sseg_ready(void)
{
    sseg_lock();
    (void)MBWB_SSEG_setAllDigits(MBWB_SSEG_HI, MBWB_SSEG_CC_LCR, MBWB_SSEG_CC_E,
                                 MBWB_SSEG_CC_A, MBWB_SSEG_CC_D, MBWB_SSEG_DP_NONE);
    (void)MBWB_SSEG_setAllDigits(MBWB_SSEG_LO, MBWB_SSEG_CC_4, SS_BLANK,
                                 SS_BLANK, SS_BLANK, MBWB_SSEG_DP_NONE);
    sseg_unlock();
}

/***** sseg_err() - shows " Err" on one 7-segment bank *****/
void sseg_err(MBWB_SSEG_banks_t bank)
{
    sseg_lock();
    (void)MBWB_SSEG_setAllDigits(bank, SS_BLANK, MBWB_SSEG_CC_E, MBWB_SSEG_CC_LCR,
                                 MBWB_SSEG_CC_LCR, MBWB_SSEG_DP_NONE);
    sseg_unlock();
}

/***** sseg_blank() - blanks one 7-segment bank *****/
void sseg_blank(MBWB_SSEG_banks_t bank)
{
    sseg_lock();
    (void)MBWB_SSEG_setAllDigits(bank, SS_BLANK, SS_BLANK, SS_BLANK, SS_BLANK,
                                 MBWB_SSEG_DP_NONE);
    sseg_unlock();
}

/***** sseg_ms10() - shows a time in 0.1 ms units on one 7-segment bank *****/
void sseg_ms10(MBWB_SSEG_banks_t bank, u32 ms10)
{
    u32 v = ms10;
    u32 shown = 2U;                         /* digits always shown ("0.0") */
    MBWB_SSEG_decpts_t dp = MBWB_SSEG_DP_1; /* point after digit 1 */
    MBWB_SSEG_charcodes_t d[4];

    if (ms10 > 9999U) {
        v = (ms10 + 5U) / 10U;
        if (v > 9999U) v = 9999U;
        shown = 1U;
        dp = MBWB_SSEG_DP_NONE;
    }
    for (u32 i = 0; i < 4U; i++) {          /* d[0] = rightmost digit */
        d[i] = (v == 0U && i >= shown) ? SS_BLANK : (MBWB_SSEG_charcodes_t)(v % 10U);
        v /= 10U;
    }
    sseg_lock();
    (void)MBWB_SSEG_setAllDigits(bank, d[3], d[2], d[1], d[0], dp);
    sseg_unlock();
}

/***** sseg_viewers() - shows the website viewer count on the right digits ("0FF", "--" or a count) *****/
void sseg_viewers(s32 v)
{
    MBWB_SSEG_charcodes_t d[4];
    if (v == VW_OFF) {
        d[3] = SS_BLANK; d[2] = MBWB_SSEG_CC_0; d[1] = MBWB_SSEG_CC_F; d[0] = MBWB_SSEG_CC_F;
    } else if (v < 0) {                 /* count unknown: "--" */
        d[3] = SS_BLANK; d[2] = SS_BLANK; d[1] = MBWB_SSEG_CC_SEGg; d[0] = MBWB_SSEG_CC_SEGg;
    } else {
        u32 n = (u32)v > 9999U ? 9999U : (u32)v;
        for (u32 i = 0; i < 4U; i++) {
            d[i] = (n == 0U && i > 0U) ? SS_BLANK : (MBWB_SSEG_charcodes_t)(n % 10U);
            n /= 10U;
        }
    }
    sseg_lock();
    (void)MBWB_SSEG_setAllDigits(MBWB_SSEG_LO, d[3], d[2], d[1], d[0], MBWB_SSEG_DP_NONE);
    sseg_unlock();
}
