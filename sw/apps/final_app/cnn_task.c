/**
 * @file    cnn_task.c
 * @brief   Cnn task: runs the hardware CNN for other tasks, woken by its done
 *          interrupt; CNN input helpers.
 *
 * @author    Casey Rasor and Claude
 * @copyright Copyright (c) 2026 Casey Rasor
 * @license   MIT
 *
 * @date    10-Dec-2026
 * @version 1.0
 *
 * @detail
 * The CNN is wb_cnn (Wishbone region 5). This file also holds the CNN input
 * helpers: the software downscaler and reading the input RAM back.
 *
 * Synchronization:
 *
 *   LinkTask / CameraTask --Cnn_Start()--> gCnnRequestQueue --> CnnTask
 *        CnnTask: clear + enable the CNN interrupt, START
 *   CNN ISR (MBWB_CNN_INTERRUPT_ID, done or error)
 *        -> takes the stopwatch, clears the cause, vTaskNotifyGiveFromISR(CnnTask)
 *   CnnTask: reads class, scores, cycles --> gCnnResultQueue --Cnn_Wait()--> requester
 *
 * The requester loads the CNN input first (the link's or camera's hardware
 * downscaler, or cnn_load_row() in software) while it owns gPipelineMutex,
 * so only one image is ever in the CNN.  CnnTask runs above the requesters,
 * so Cnn_Start() starts the CNN at once; the requester then does other work
 * (draws the image) and collects the result with Cnn_Wait() (~0.8 ms later).
 */
/* SPDX-License-Identifier: MIT */

#include <string.h>
#include "app.h"
#include "MBWB_CNN.h"
#include "MBWB_HW.h"

/* -------------------------------------------------------------------------- */
/*  CnnTask and the CNN interrupt                                             */
/* -------------------------------------------------------------------------- */

static volatile u32 t_irq;              /* stopwatch when the CNN reported done */
static volatile u32 irq_causes;         /* IRQ_STATUS: bit 0 done, bit 1 error */
static u32 cnn_req_id;                  /* id of the last Cnn_Start() */

/**
 * @brief CnnIntrHandler()
 *
 * Level-sensitive IRQ: clear the cause in the CNN before returning.
 */
static void CnnIntrHandler(void *CallbackRef)
{
    BaseType_t woken = pdFALSE;
    (void)CallbackRef;
    t_irq = stopwatch_now();
    irq_causes = MBWB_CNN_Read(CNN_IRQ_STATUS);
    MBWB_CNN_Write(CNN_IRQ_STATUS, irq_causes);
    vTaskNotifyGiveFromISR(gCnnTask, &woken);
    portYIELD_FROM_ISR(woken);
}

/**
 * @brief CnnRun()
 *
 * One classification: START, wait for the interrupt, read the result.
 */
static void CnnRun(const CnnRequest *req, CnnResult *r)
{
    memset(r, 0, sizeof(*r));
    r->id = req->id;
    MBWB_CNN_Write(CNN_IRQ_STATUS, 3U);
    (void)ulTaskNotifyTake(pdTRUE, 0);              /* no stale notification */
    irq_causes = 0U;
    MBWB_CNN_Write(CNN_IRQ_ENABLE, 3U);
    r->t_start = stopwatch_now();
    MBWB_CNN_Write(CNN_COMMAND, 1U);                /* START */
    r->done = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(req->timeout_ms)) != 0U;
    MBWB_CNN_Write(CNN_IRQ_ENABLE, 0U);
    r->ok = r->done && (irq_causes & 2U) == 0U;
    r->t_done = r->done ? t_irq : stopwatch_now();
    if (!r->ok) {
        r->status = MBWB_CNN_Read(CNN_STATUS);
        r->error  = MBWB_CNN_Read(CNN_ERROR);
        return;
    }
    r->cls    = MBWB_CNN_Read(CNN_CLASS) & 3U;
    r->cycles = MBWB_CNN_Read(CNN_CYCLES);
    for (u32 i = 0; i < 4U; i++) r->scores[i] = (s32)MBWB_CNN_Read(CNN_LOGITS + i * 4U);
}

/***** CnnTask() - installs the CNN interrupt, then runs each requested classification *****/
void CnnTask(void *unused)
{
    (void)unused;
    if (cnn_ok) {
        MBWB_CNN_Write(CNN_IRQ_ENABLE, 0U);
        MBWB_CNN_Write(CNN_IRQ_STATUS, 3U);
        if (xPortInstallInterruptHandler(MBWB_CNN_INTERRUPT_ID, (XInterruptHandler)CnnIntrHandler,
                                         NULL) != pdPASS) {
            Console_Printf("CNN         cannot install the interrupt handler\r\n");
            cnn_ok = false;
        } else {
            vPortEnableInterrupt(MBWB_CNN_INTERRUPT_ID);
        }
    }
    for (;;) {
        CnnRequest req;
        CnnResult  res;
        (void)xQueueReceive(gCnnRequestQueue, &req, portMAX_DELAY);
        CnnRun(&req, &res);
        (void)xQueueSend(gCnnResultQueue, &res, 0);
    }
}

/* -------------------------------------------------------------------------- */
/*  API for LinkTask and CameraTask                                           */
/* -------------------------------------------------------------------------- */

/***** Cnn_Abort() - clears a partial CNN input load (harmless when idle) *****/
void Cnn_Abort(void)
{
    MBWB_CNN_Write(CNN_COMMAND, 2U);
}

/***** Cnn_Start() - asks CnnTask to start the CNN on the loaded input *****/
void Cnn_Start(u32 timeout_ms)
{
    const CnnRequest req = { ++cnn_req_id, timeout_ms };
    (void)xQueueReset(gCnnResultQueue);             /* drop a late, stale result */
    (void)xQueueSend(gCnnRequestQueue, &req, portMAX_DELAY);
}

/***** Cnn_Wait() - waits for the result of the last Cnn_Start(); false on a timeout *****/
bool Cnn_Wait(CnnResult *r)
{
    for (;;) {
        if (xQueueReceive(gCnnResultQueue, r, pdMS_TO_TICKS(CNN_TIMEOUT_MS + 1000U)) != pdPASS) {
            memset(r, 0, sizeof(*r));               /* CnnTask did not answer */
            r->t_done = stopwatch_now();
            return false;
        }
        if (r->id == cnn_req_id) return r->ok;
    }
}

/* -------------------------------------------------------------------------- */
/*  The CNN input                                                             */
/* -------------------------------------------------------------------------- */

u8 cnn_img[CNN_INPUT_BYTES];                        /* 128 x 128 x RGB888 */
u8 sw_img[CNN_INPUT_BYTES];
static u16 acc_r[CNN_W], acc_g[CNN_W], acc_b[CNN_W];   /* weighted sums, <= 6375 */

/***** cnn_downscale_reset() - clears the software downscaler's accumulators *****/
void cnn_downscale_reset(void)
{
    memset(acc_r, 0, sizeof(acc_r));
    memset(acc_g, 0, sizeof(acc_g));
    memset(acc_b, 0, sizeof(acc_b));
}

/**
 * @brief downscale_column()
 *
 * 320 to 128 uses two output bins per five source samples. The center
 * sample contributes once to each bin, and other samples count twice.
 */
static void downscale_column(u32 column, u32 phase, u8 *out, u32 r, u32 g, u32 b)
{
    const u32 weight = phase == 2U ? 1U : 2U;
    u32 sum_r = (phase == 0U ? 0U : acc_r[column]) + weight * r;
    u32 sum_g = (phase == 0U ? 0U : acc_g[column]) + weight * g;
    u32 sum_b = (phase == 0U ? 0U : acc_b[column]) + weight * b;
    if (out) {
        out[column * 3U]      = (u8)((sum_r + 12U) / 25U);
        out[column * 3U + 1U] = (u8)((sum_g + 12U) / 25U);
        out[column * 3U + 2U] = (u8)((sum_b + 12U) / 25U);
    }
    acc_r[column] = (u16)(phase == 2U ? r : sum_r);
    acc_g[column] = (u16)(phase == 2U ? g : sum_g);
    acc_b[column] = (u16)(phase == 2U ? b : sum_b);
}

/***** downscale_row() - downscales one source row in software (RGB565 or RGB888) *****/
void downscale_row(u32 row, u32 depth, const u16 *row565, const u8 *row888, bool fast)
{
    const u32 phase = row % AREA_GROUP;
    const u32 output_row = 2U * (row / AREA_GROUP) + (phase == 4U);
    u8 *out = (phase == 2U || phase == 4U) ? &cnn_img[output_row * CNN_W * 3U] : NULL;

    for (u32 x = 0; x < IMG_W; x += AREA_GROUP) {
        u32 rgb[3][AREA_GROUP];
        for (u32 k = 0; k < AREA_GROUP; k++) {
            if (depth == 24U) {
                const u8 *p = &row888[3U * (x + k)];
                rgb[0][k] = p[0]; rgb[1][k] = p[1]; rgb[2][k] = p[2];
            } else {
                u32 p = row565[x + k];
                u32 r = p >> 11, g = (p >> 5) & 63U, b = p & 31U;
                rgb[0][k] = fast ? exp5[r] : (r << 3) | (r >> 2);
                rgb[1][k] = fast ? exp6[g] : (g << 2) | (g >> 4);
                rgb[2][k] = fast ? exp5[b] : (b << 3) | (b >> 2);
            }
        }
        u32 column = 2U * (x / AREA_GROUP);
        for (u32 half = 0; half < 2U; half++) {
            u32 first = half == 0U ? 0U : 3U;
            u32 sums[3];
            for (u32 c = 0; c < 3U; c++)
                sums[c] = 2U * (rgb[c][first] + rgb[c][first + 1U]) + rgb[c][2];
            downscale_column(column + half, phase, out, sums[0], sums[1], sums[2]);
        }
    }
}

/***** cnn_load_row() - writes one finished row to the CNN input RAM *****/
void cnn_load_row(u32 by)
{
    const u32 words = CNN_W * 3U / 4U;
    const u8 *src = &cnn_img[by * CNN_W * 3U];
    u32 off = CNN_IMAGE + by * CNN_W * 3U;

    for (u32 i = 0; i < words; i++, src += 4, off += 4U) {
        MBWB_CNN_Write(off, MBWB_CNN_Pack(src));
    }
}

/***** cnn_read_input() - reads the CNN input RAM back, as the accelerator saw it *****/
void cnn_read_input(u8 *dst)
{
    for (u32 i = 0; i < CNN_INPUT_BYTES / 4U; i++) {
        u32 w = MBWB_CNN_Read(CNN_IMAGE + i * 4U);
        dst[4U * i]      = (u8)w;
        dst[4U * i + 1U] = (u8)(w >> 8);
        dst[4U * i + 2U] = (u8)(w >> 16);
        dst[4U * i + 3U] = (u8)(w >> 24);
    }
}
