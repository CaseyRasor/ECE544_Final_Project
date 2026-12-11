/**
 * @file    app_util.c
 * @brief   Helpers every task uses: text, stopwatch, CRC-32, console output
 *          and caches.
 *
 * @author    Casey Rasor and Claude
 * @copyright Copyright (c) 2026 Casey Rasor
 * @license   MIT
 *
 * @date    10-Dec-2026
 * @version 1.0
 *
 * @detail
 * Text building without printf (Str), the stopwatch (AXI timer counter 1), the
 * slice-by-4 CRC-32, the console mutex wrapper Console_Printf(), and turning the
 * MicroBlaze caches on and off for every task (SW3).
 */
/* SPDX-License-Identifier: MIT */

#include <stdarg.h>
#include "app.h"
#include "xil_cache.h"
#include "xil_printf.h"

const char *const class_names[4] = { "bird", "cat", "dog", "horse" };

/* -------------------------------------------------------------------------- */
/*  Strings (avoid pulling in snprintf)                                       */
/* -------------------------------------------------------------------------- */

/***** s_reset() - empties a string *****/
void s_reset(Str *s)
{
    s->n = 0;
    s->buf[0] = '\0';
}

/***** s_str() - appends a string *****/
void s_str(Str *s, const char *t)
{
    while (*t && s->n < sizeof(s->buf) - 1) s->buf[s->n++] = *t++;
    s->buf[s->n] = '\0';
}

/***** s_uint() - appends an unsigned decimal number *****/
void s_uint(Str *s, u32 v)
{
    char tmp[11]; int i = 0;
    do { tmp[i++] = (char)('0' + v % 10U); v /= 10U; } while (v);
    while (i && s->n < sizeof(s->buf) - 1) s->buf[s->n++] = tmp[--i];
    s->buf[s->n] = '\0';
}

/***** s_int() - appends a signed decimal number *****/
void s_int(Str *s, s32 v)
{
    if (v < 0) { s_str(s, "-"); s_uint(s, (u32)(-v)); } else s_uint(s, (u32)v);
}

/***** s_hex8() - appends 8 hex digits *****/
void s_hex8(Str *s, u32 v)
{
    for (int i = 28; i >= 0; i -= 4) {
        char c[2] = { "0123456789abcdef"[(v >> i) & 0xFU], '\0' };
        s_str(s, c);
    }
}

/***** s_ms10() - appends milliseconds with one decimal, from tenths (5234 -> "523.4") *****/
void s_ms10(Str *s, u32 tenths)
{
    char d[2] = { (char)('0' + tenths % 10U), '\0' };
    s_uint(s, tenths / 10U); s_str(s, "."); s_str(s, d);
}

/* -------------------------------------------------------------------------- */
/*  Stopwatch                                                                 */
/* -------------------------------------------------------------------------- */

/***** stopwatch_init() - starts the stopwatch counter if it is not running *****/
void stopwatch_init(void)
{
    if ((Xil_In32(SW_BASE + TMR_TCSR1) & TCSR_ENT) != 0U) return;
    Xil_Out32(SW_BASE + TMR_TLR1, 0U);
    Xil_Out32(SW_BASE + TMR_TCSR1, TCSR_LOAD);              /* counter = 0 */
    Xil_Out32(SW_BASE + TMR_TCSR1, TCSR_ENT | TCSR_ARHT);   /* count up, free-running */
}

/***** to_ms10() - converts elapsed stopwatch counts to tenths of a millisecond (wrap-safe below 42 s) *****/
u32 to_ms10(u32 from, u32 to)
{
    return (to - from + (SW_HZ / 20000U)) / (SW_HZ / 10000U);
}

/* -------------------------------------------------------------------------- */
/*  CRC-32 (zlib), same as fpga_crc32() on the ESP32                          */
/* -------------------------------------------------------------------------- */

static u32 crc_tab[4][256];             /* slice-by-4 tables */
u8 exp5[32], exp6[64];                  /* 5/6-bit -> 8-bit */

/***** crc_init() - builds the CRC-32 tables and the RGB565 channel expansion tables *****/
void crc_init(void)
{
    for (u32 i = 0; i < 256U; i++) {
        u32 c = i;
        for (int k = 0; k < 8; k++) c = (c & 1U) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
        crc_tab[0][i] = c;
    }
    for (u32 i = 0; i < 256U; i++) {
        for (u32 t = 1; t < 4U; t++) {
            u32 c = crc_tab[t - 1U][i];
            crc_tab[t][i] = (c >> 8) ^ crc_tab[0][c & 0xFFU];
        }
    }
    for (u32 i = 0; i < 32U; i++) exp5[i] = (u8)((i << 3) | (i >> 2));
    for (u32 i = 0; i < 64U; i++) exp6[i] = (u8)((i << 2) | (i >> 4));
}

/*
 * Running CRC-32 without the final inversion (start at 0xFFFFFFFF, invert at
 * the end), four bytes per step.  Each word holds the bytes in arrival order
 * with the first one in bits [7:0] (MicroBlaze is little-endian).
 */
/***** crc_update_words() - updates a running CRC-32 four bytes at a time *****/
u32 crc_update_words(u32 crc, const u32 *w, u32 n)
{
    while (n--) {
        crc ^= *w++;
        crc = crc_tab[3][crc & 0xFFU] ^ crc_tab[2][(crc >> 8) & 0xFFU] ^
              crc_tab[1][(crc >> 16) & 0xFFU] ^ crc_tab[0][crc >> 24];
    }
    return crc;
}

/***** crc_update_bytes() - updates a running CRC-32 one byte at a time *****/
u32 crc_update_bytes(u32 crc, const u8 *p, u32 n)
{
    while (n--) crc = crc_tab[0][(crc ^ *p++) & 0xFFU] ^ (crc >> 8);
    return crc;
}

/* -------------------------------------------------------------------------- */
/*  Console output                                                            */
/* -------------------------------------------------------------------------- */

/**
 * @brief console_locking()
 *
 * Before the scheduler starts (the boot report) there is only one thread.
 */
static bool console_locking(void)
{
    return gConsoleMutex != NULL && xTaskGetSchedulerState() == taskSCHEDULER_RUNNING;
}

/***** Console_Lock() - takes the console mutex for a multi-line report *****/
void Console_Lock(void)
{
    if (console_locking()) (void)xSemaphoreTakeRecursive(gConsoleMutex, portMAX_DELAY);
}

/***** Console_Unlock() - gives the console mutex back *****/
void Console_Unlock(void)
{
    if (console_locking()) (void)xSemaphoreGiveRecursive(gConsoleMutex);
}

/***** Console_Printf() - prints one console message under the console mutex *****/
void Console_Printf(const char *fmt, ...)
{
    va_list ap;
    Console_Lock();
    va_start(ap, fmt);
    xil_vprintf(fmt, ap);
    va_end(ap);
    Console_Unlock();
}

/* -------------------------------------------------------------------------- */
/*  Caches                                                                    */
/* -------------------------------------------------------------------------- */
/*
 * Turn on the MicroBlaze caches when the hardware has them (program memory in
 * DDR2 at 0x8800_0000, 8 KB I- and D-cache).  Nothing in the FreeRTOS BSP
 * does this, and without it every fetch and load goes to DDR2 uncached (~50x
 * slower).  Peripherals are outside the cacheable range.
 *
 * SW3 turns the caches off for every task, not just the one that reads the
 * switch.  The MSR's cache-enable bits (ICE, DCE) belong to each task: the
 * FreeRTOS MicroBlaze port saves the MSR in every task's context and restores
 * it on each switch (portasm.S, portMSR_OFFSET).  So the change is made with
 * interrupts off (a tick between Xil_DCacheDisable's write-back and
 * invalidate would lose data), and the other tasks' saved MSRs get the same
 * bits.
 */
bool caches_on;

#if (defined(XPAR_MICROBLAZE_USE_ICACHE) && (XPAR_MICROBLAZE_USE_ICACHE != 0)) || \
    (defined(XPAR_MICROBLAZE_USE_DCACHE) && (XPAR_MICROBLAZE_USE_DCACHE != 0))
#include "mb_interface.h"
#define PORT_MSR_OFFSET     128U        /* portasm.S, 32-bit MicroBlaze */
#define MSR_ICE             0x20U
#define MSR_DCE             0x80U
#define CACHE_TASKS_MAX     12U         /* 8 application tasks + idle + timer */
static TaskStatus_t cache_tasks[CACHE_TASKS_MAX];
static UBaseType_t  cache_task_n;

/**
 * @brief cache_tasks_collect()
 *
 * Before interrupts go off (uxTaskGetSystemState suspends the scheduler).
 */
static void cache_tasks_collect(void)
{
    cache_task_n = (xTaskGetSchedulerState() == taskSCHEDULER_RUNNING)
                   ? uxTaskGetSystemState(cache_tasks, CACHE_TASKS_MAX, NULL) : 0U;
}

/**
 * @brief cache_tasks_set()
 *
 * Interrupts off: every other task's saved MSR gets these cache bits.
 */
static void cache_tasks_set(bool on)
{
    const TaskHandle_t me = xTaskGetCurrentTaskHandle();
    for (UBaseType_t i = 0; i < cache_task_n; i++) {
        if (cache_tasks[i].xHandle == me) continue;
        volatile u32 *msr = (volatile u32 *)(*(u8 *volatile *)cache_tasks[i].xHandle + PORT_MSR_OFFSET);
        *msr = on ? (*msr | MSR_ICE | MSR_DCE) : (*msr & ~(MSR_ICE | MSR_DCE));
    }
}
#define CACHE_IRQ_OFF()     cache_tasks_collect(); \
                            const u32 msr_ie = (u32)mfmsr() & 2U; microblaze_disable_interrupts()
#define CACHE_IRQ_RESTORE() do { if (msr_ie) microblaze_enable_interrupts(); } while (0)
#define CACHE_TASKS(on)     cache_tasks_set(on)
#else
#define CACHE_IRQ_OFF()     do { } while (0)
#define CACHE_IRQ_RESTORE() do { } while (0)
#define CACHE_TASKS(on)     do { } while (0)
#endif

/***** caches_enable() - turns both MicroBlaze caches on, for every task *****/
void caches_enable(void)
{
    CACHE_IRQ_OFF();
#if defined(XPAR_MICROBLAZE_USE_ICACHE) && (XPAR_MICROBLAZE_USE_ICACHE != 0)
    Xil_ICacheInvalidate();
    Xil_ICacheEnable();
#endif
#if defined(XPAR_MICROBLAZE_USE_DCACHE) && (XPAR_MICROBLAZE_USE_DCACHE != 0)
    Xil_DCacheInvalidate();
    Xil_DCacheEnable();
#endif
    CACHE_TASKS(true);
    CACHE_IRQ_RESTORE();
    caches_on = true;
}

/***** caches_disable() - turns both caches off (the D-cache is flushed first) *****/
void caches_disable(void)
{
    CACHE_IRQ_OFF();
#if defined(XPAR_MICROBLAZE_USE_DCACHE) && (XPAR_MICROBLAZE_USE_DCACHE != 0)
    Xil_DCacheDisable();
#endif
#if defined(XPAR_MICROBLAZE_USE_ICACHE) && (XPAR_MICROBLAZE_USE_ICACHE != 0)
    Xil_ICacheDisable();
#endif
    CACHE_TASKS(false);                 /* written to memory: the cache is off now */
    CACHE_IRQ_RESTORE();
    caches_on = false;
}

/***** caches_apply() - turns the caches on or off when SW3 has changed *****/
void caches_apply(bool on)
{
    if (on && !caches_on) caches_enable();
    else if (!on && caches_on) caches_disable();
}
