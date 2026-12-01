/**
 * @file    test_mbwb_esp_image_freertos.c
 * @brief   FreeRTOS: receive 320x320 RGB565 images from the ESP32 over the SPI
 *          link, stream them onto the ST7796S LCD, and classify them with the
 *          MobileNet CNN (Wishbone region 5).
 *
 * Works with the ESP32 bridge firmware (PlatformIO/ESP32_bridge): type
 *   /img all     send every embedded test image in turn
 *   /img <n>     send one image
 * in the ESP32 serial monitor.
 *
 * Also works with the Wi-Fi web uploader (PlatformIO/ESP32-image-uploader),
 * which can send RGB565 or RGB888.
 *
 * IMAGE protocol (must match PlatformIO/ESP32_bridge/src/main.c and
 * PlatformIO/ESP32-image-uploader/src/SpiLink.cpp):
 *   1. ESP32 mailbox 0x02IILLDD: II = image index, LL = expected class
 *      (0 bird, 1 cat, 2 dog, 3 horse, 0xFF unknown), DD = pixel depth:
 *      0 (legacy RGB565), 16 (RGB565) or 24 (RGB888).
 *   2. This app sets STATUS_IMAGE in the user status word when it is ready.
 *      STATUS_RGB888 (0x0008) is always set to advertise RGB888 support.
 *   3. The ESP32 WRITEs 204,800 RGB565 bytes (high byte first) or 307,200
 *      RGB888 bytes (R, G, B, no alpha), row-major.
 *   4. This app clears STATUS_IMAGE and replies
 *        "IMAGE <II> <bytes> bytes crc32=<hex>\r\n"
 *      then classifies the image and replies
 *        "CLASS <II> <class> <ms> ms PASS|FAIL|-\r\n"
 *      and keeps the result on screen for IMAGE_HOLD_MS before it looks at
 *      the next mailbox (the ESP32 waits for STATUS_IMAGE meanwhile).
 *
 * Streaming: the LCD window is set to the image area once, then each 640-byte
 * (RGB565) or 960-byte (RGB888)
 * row is read from the link and written to the LCD as it arrives, so no frame
 * buffer is needed.  Flow control is automatic: when the LCD FIFO is full its
 * bus ACK waits, this task stops reading, the link RX FIFO fills, and the
 * ESP32 waits for RX_FREE.
 *
 * CNN input: while the rows stream past, every 5x5 block of the 320x320
 * image is averaged into one pixel of a 64x64 RGB888 image (320 / 64 = 5).
 * Each finished 64-pixel row (every 5th image row) is written into the CNN
 * immediately, so the CNN is fully loaded when the last image row has been
 * drawn and START follows at once.  The CNN itself needs the whole image
 * before it can start.  (Box average; the model was trained on PIL-bilinear
 * resizes, so this is a choice to revisit.)
 *
 * While the CNN runs, the CPU draws "Classifying..." and prints the receive
 * report, so that work overlaps inference.
 *
 * Timing: counter 1 of AXI timer 0 runs free at 100 MHz as a stopwatch
 * (counter 0 of each timer belongs to the BSP, see SW_BASE).  The CNN's done
 * interrupt reads it in the ISR, so overlapped work cannot inflate the CNN
 * time.  Shown on the LCD and sent to the ESP32: "classified in" = from
 * STATUS_IMAGE (the ESP32 starts sending) to the CNN's done interrupt
 * = receive + start + CNN.  The console accounts for the rest: the receive
 * breakdown (including the row-by-row CNN load), what ran during the CNN,
 * how long the CPU was still busy after it finished, the result drawing, and
 * when the result was on screen.
 *
 * LCD (landscape 480 x 320):
 *     x   0.. 79   image number and expected class
 *     x  80..399   the 320 x 320 image; result bar over its bottom 64 rows
 *     x 400..479   PASS/FAIL, receive and CNN times, the four scores
 *
 * Sources: this file, MBWB_ESPSPI.c, MBWB_LCD.c, MBWB_LCD_font.c
 *          (MBWB_CNN.h is header-only)
 */
/* SPDX-License-Identifier: MIT */

#include <string.h>
#include "FreeRTOS.h"
#include "task.h"
#include "MBWB_CNN.h"
#include "MBWB_ESPSPI.h"
#include "MBWB_HW.h"
#include "MBWB_LCD.h"
#include "xil_cache.h"
#include "xil_io.h"
#include "xil_printf.h"
#include "xparameters.h"
#include "xstatus.h"

/* ---------------- configuration ---------------- */

#define IMAGE_HOLD_MS       3000U       /* how long each result stays up */
#define IMAGE_TIMEOUT_MS    2000U       /* give up if no data arrives for this long */
#define CNN_TIMEOUT_MS      3000U

#define IMG_W               320U
#define IMG_H               320U
#define IMG_ROW_BYTES       (IMG_W * 3U)                    /* maximum: RGB888 */
#define CNN_W               64U
#define CNN_BLOCK           (IMG_W / CNN_W)                 /* 5 */
#define CNN_ID_VALUE        0x434E4E33U                     /* "CNN3" */

#define LCD_ROTATION        MBWB_LCD_ROTATION_LANDSCAPE_FLIPPED	/* as the other apps */
#define LCD_W               480
#define LCD_H               320
#define LCD_IMG_X           80
#define LCD_IMG_Y           0
#define LCD_SIDE_W          LCD_IMG_X                       /* 80 px panels */
#define LCD_RIGHT_X         (LCD_IMG_X + (s32)IMG_W)        /* 400 */
#define LCD_BAR_H           64                              /* two scale-2 lines */
#define LCD_BAR_Y           (LCD_IMG_Y + (s32)IMG_H - LCD_BAR_H)

#define LCD_BG              MBWB_LCD_BLACK
#define LCD_TEXT            MBWB_LCD_WHITE
#define LCD_DIM             MBWB_LCD_CYAN
#define LCD_BUSY            MBWB_LCD_YELLOW
#define LCD_GOOD            MBWB_LCD_GREEN
#define LCD_BAD             MBWB_LCD_RED

/* ESP32 link: must match PlatformIO/ESP32_bridge/src/main.c */
#define STATUS_READY        0x0001U
#define STATUS_IMAGE        0x0004U
#define STATUS_RGB888       0x0008U         /* capability, always advertised */
#define MBOX_CMD(w)         ((w) >> 24)
#define MBOX_IMAGE          0x02U

/*
 * Stopwatch: AXI timer 0, counter 1, counting up and wrapping (42.9 s at
 * 100 MHz).  The xiltimer BSP library owns counter 0 of both timers: timer 0
 * is its sleep/usleep timer and timer 1 drives the FreeRTOS tick
 * (bsp/include/xtimer_config.h), so neither of those may be reprogrammed.
 */
#define SW_BASE             XPAR_AXI_TIMER_0_BASEADDR
#define SW_HZ               XPAR_AXI_TIMER_0_CLOCK_FREQUENCY
#define TMR_TCSR1           0x10U
#define TMR_TLR1            0x14U
#define TMR_TCR1            0x18U
#define TCSR_ARHT           0x10U       /* auto reload */
#define TCSR_LOAD           0x20U
#define TCSR_ENT            0x80U       /* enable */

static const char *const class_names[4] = { "bird", "cat", "dog", "horse" };

/* ---------------- state ---------------- */

static bool lcd_ok, cnn_ok;
static TaskHandle_t image_task_handle;
static volatile u32 irq_causes;

static u32  crc_table[256];
static u8   row_bytes[IMG_ROW_BYTES];
static u16  row_px[IMG_W];
static u16  acc_r[CNN_W], acc_g[CNN_W], acc_b[CNN_W];   /* 5x5 sums, <= 6375 */
static u8   cnn_img[CNN_INPUT_BYTES];                    /* 64 x 64 x RGB888 */

/* ---------------- small string helpers (avoid pulling in snprintf) ---------------- */

typedef struct { char buf[64]; u32 n; } Str;

static void s_reset(Str *s) { s->n = 0; s->buf[0] = '\0'; }
static void s_str(Str *s, const char *t)
{
    while (*t && s->n < sizeof(s->buf) - 1) s->buf[s->n++] = *t++;
    s->buf[s->n] = '\0';
}
static void s_uint(Str *s, u32 v)
{
    char tmp[11]; int i = 0;
    do { tmp[i++] = (char)('0' + v % 10U); v /= 10U; } while (v);
    while (i && s->n < sizeof(s->buf) - 1) s->buf[s->n++] = tmp[--i];
    s->buf[s->n] = '\0';
}
static void s_int(Str *s, s32 v)
{
    if (v < 0) { s_str(s, "-"); s_uint(s, (u32)(-v)); } else s_uint(s, (u32)v);
}
static void s_hex8(Str *s, u32 v)
{
    for (int i = 28; i >= 0; i -= 4) {
        char c[2] = { "0123456789abcdef"[(v >> i) & 0xFU], '\0' };
        s_str(s, c);
    }
}
/* Milliseconds with one decimal, from tenths: 5234 -> "523.4" */
static void s_ms10(Str *s, u32 tenths)
{
    char d[2] = { (char)('0' + tenths % 10U), '\0' };
    s_uint(s, tenths / 10U); s_str(s, "."); s_str(s, d);
}

/* ---------------- stopwatch ---------------- */

/* Start counter 1 if it is not running (e.g. after a timer-driver reset). */
static void stopwatch_init(void)
{
    if ((Xil_In32(SW_BASE + TMR_TCSR1) & TCSR_ENT) != 0U) return;
    Xil_Out32(SW_BASE + TMR_TLR1, 0U);
    Xil_Out32(SW_BASE + TMR_TCSR1, TCSR_LOAD);              /* counter = 0 */
    Xil_Out32(SW_BASE + TMR_TCSR1, TCSR_ENT | TCSR_ARHT);   /* count up, free-running */
}

static inline u32 stopwatch_now(void) { return Xil_In32(SW_BASE + TMR_TCR1); }

/* Elapsed counts -> tenths of a millisecond (wrap-safe for < 42 s). */
static u32 to_ms10(u32 from, u32 to)
{
    return (to - from + (SW_HZ / 20000U)) / (SW_HZ / 10000U);
}

/* ---------------- CRC-32 (zlib), same as fpga_crc32() on the ESP32 ---------------- */

static void crc_init(void)
{
    for (u32 i = 0; i < 256U; i++) {
        u32 c = i;
        for (int k = 0; k < 8; k++) c = (c & 1U) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
        crc_table[i] = c;
    }
}

/* Running CRC without the final inversion: start at 0xFFFFFFFF, invert at the end. */
static u32 crc_update(u32 crc, const u8 *p, u32 n)
{
    while (n--) crc = crc_table[(crc ^ *p++) & 0xFFU] ^ (crc >> 8);
    return crc;
}

/* ---------------- LCD drawing ---------------- */

/* Text centered in a box; the box is cleared first. */
static void lcd_box(s32 x, s32 y, s32 w, s32 h, const char *text, u16 fg, u32 scale)
{
    s32 tw = (s32)(MBWB_LCD_FONT_WIDTH * scale) * (s32)strlen(text);
    s32 th = (s32)(MBWB_LCD_FONT_HEIGHT * scale);
    MBWB_LCD_fillRect(x, y, w, h, LCD_BG);
    MBWB_LCD_drawString(x + (w - tw) / 2, y + (h - th) / 2, text, fg, LCD_BG, scale);
}

static void lcd_waiting(void)
{
    if (!lcd_ok) return;
    MBWB_LCD_fillScreen(LCD_BG);
    lcd_box(0, 120, LCD_W, 40, "Waiting for images", LCD_BUSY, 2U);
    lcd_box(0, 160, LCD_W, 24, "type /img all in the ESP32 monitor", LCD_DIM, 1U);
}

/* Left panel: image number and expected class. */
static void lcd_left(u32 index, u32 label)
{
    Str s;
    if (!lcd_ok) return;
    MBWB_LCD_fillRect(0, 0, LCD_SIDE_W, LCD_H, LCD_BG);
    lcd_box(0, 40, LCD_SIDE_W, 20, "IMAGE", LCD_DIM, 1U);
    s_reset(&s); s_uint(&s, index);
    lcd_box(0, 64, LCD_SIDE_W, 64, s.buf, LCD_TEXT, 4U);
    if (label < 4U) {
        lcd_box(0, 180, LCD_SIDE_W, 20, "expected", LCD_DIM, 1U);
        lcd_box(0, 204, LCD_SIDE_W, 36, class_names[label], LCD_TEXT, 2U);
    }
}

/* Right panel heading only ("receiving", "FAILED", ...). */
static void lcd_right_state(const char *state, u16 color)
{
    if (!lcd_ok) return;
    MBWB_LCD_fillRect(LCD_RIGHT_X, 0, LCD_SIDE_W, LCD_H, LCD_BG);
    lcd_box(LCD_RIGHT_X, 24, LCD_SIDE_W, 36, state, color, 2U);
}

/* Result bar over the bottom of the image: one or two scale-2 lines. */
static void lcd_bar(const char *line1, u16 c1, const char *line2)
{
    if (!lcd_ok) return;
    if (line2 == NULL) {
        lcd_box(LCD_IMG_X, LCD_BAR_Y, (s32)IMG_W, LCD_BAR_H, line1, c1, 2U);
        return;
    }
    lcd_box(LCD_IMG_X, LCD_BAR_Y, (s32)IMG_W, LCD_BAR_H / 2, line1, c1, 2U);
    lcd_box(LCD_IMG_X, LCD_BAR_Y + LCD_BAR_H / 2, (s32)IMG_W, LCD_BAR_H / 2, line2, LCD_TEXT, 2U);
}

/* Right panel after classification. */
static void lcd_right_result(const char *verdict, u16 color, u32 rx_ms10, u32 cnn_ms10,
                             const s32 *scores)
{
    Str s;
    if (!lcd_ok) return;
    lcd_right_state(verdict, color);
    lcd_box(LCD_RIGHT_X, 90, LCD_SIDE_W, 16, "receive", LCD_DIM, 1U);
    s_reset(&s); s_uint(&s, (rx_ms10 + 5U) / 10U); s_str(&s, " ms");
    lcd_box(LCD_RIGHT_X, 106, LCD_SIDE_W, 16, s.buf, LCD_TEXT, 1U);
    lcd_box(LCD_RIGHT_X, 130, LCD_SIDE_W, 16, "CNN", LCD_DIM, 1U);
    s_reset(&s); s_uint(&s, (cnn_ms10 + 5U) / 10U); s_str(&s, " ms");
    lcd_box(LCD_RIGHT_X, 146, LCD_SIDE_W, 16, s.buf, LCD_TEXT, 1U);
    lcd_box(LCD_RIGHT_X, 186, LCD_SIDE_W, 16, "scores", LCD_DIM, 1U);
    for (u32 i = 0; i < 4U; i++) {
        s_reset(&s); s_str(&s, class_names[i]); s_str(&s, " "); s_int(&s, scores[i]);
        lcd_box(LCD_RIGHT_X, 204 + 18 * (s32)i, LCD_SIDE_W, 18, s.buf, LCD_TEXT, 1U);
    }
}

/* ---------------- receive timing breakdown (stopwatch counts) ---------------- */

/*
 * Where the receive time goes, per image:
 *   wait  polls of the link that found its RX FIFO empty (waiting for the ESP32)
 *   fifo  polls that copied bytes out of the RX FIFO (Wishbone reads)
 *   crc   CRC-32 of each row
 *   swap  byte pairs -> RGB565 pixels
 *   lcd   pixel writes to the LCD FIFO (stalls when the LCD's SPI can't keep up)
 *   down  5x5 block sums for the CNN input
 *   load  writing each finished 64-pixel CNN row into the CNN (every 5th row)
 */
typedef struct { u32 wait, fifo, crc, swap, lcd, down, load; } RxTiming;
static RxTiming rx_t;

/* ---------------- link helpers ---------------- */

/* Read exactly len bytes; false if nothing arrives for IMAGE_TIMEOUT_MS. */
static bool read_exact(u8 *buf, u32 len, u32 *got_total)
{
    u32 got = 0;
    TickType_t last = xTaskGetTickCount();

    while (got < len) {
        u32 t0 = stopwatch_now();
        u32 n = MBWB_ESPSPI_read(&buf[got], len - got);
        if (n != 0U) {
            got += n;
            *got_total += n;
            last = xTaskGetTickCount();
            rx_t.fifo += stopwatch_now() - t0;
            continue;
        }
        if ((xTaskGetTickCount() - last) > pdMS_TO_TICKS(IMAGE_TIMEOUT_MS)) return false;
        taskYIELD();        /* keep polling; the data is normally microseconds away */
        rx_t.wait += stopwatch_now() - t0;
    }
    return true;
}

/* "[img n] receive 642.1 ms = wait .. + fifo .. + crc .. + swap .. + lcd .. + down .. + other .." */
static void print_rx_timing(u32 index, u32 total)
{
    const u32 parts[7] = { rx_t.wait, rx_t.fifo, rx_t.crc, rx_t.swap, rx_t.lcd, rx_t.down, rx_t.load };
    static const char *const names[7] = { "SPI wait", "FIFO read", "CRC", "swap", "LCD", "downscale",
                                          "CNN load" };
    u32 sum = 0;
    Str s;

    s_reset(&s); s_ms10(&s, to_ms10(0U, total));
    xil_printf("[img %lu] receive %s ms =", (unsigned long)index, s.buf);
    for (u32 i = 0; i < 7U; i++) {
        sum += parts[i];
        s_reset(&s); s_ms10(&s, to_ms10(0U, parts[i]));
        xil_printf("%s %s %s", (i == 0U) ? "" : " +", names[i], s.buf);
    }
    s_reset(&s); s_ms10(&s, to_ms10(0U, (total > sum) ? total - sum : 0U));
    xil_printf(" + other %s ms\r\n", s.buf);
}

static void reply(const char *text)
{
    MBWB_ESPSPI_writeString(text);
}

/* ---------------- CNN ---------------- */

/* Stopwatch reading taken in the ISR: the moment the CNN reports done. */
static volatile u32 t_irq;

/* Level-sensitive IRQ: clear the cause in the CNN before returning. */
static void cnn_isr(void *unused)
{
    BaseType_t wake = pdFALSE;
    (void)unused;
    t_irq = stopwatch_now();
    irq_causes = MBWB_CNN_Read(CNN_IRQ_STATUS);
    MBWB_CNN_Write(CNN_IRQ_STATUS, irq_causes);
    vTaskNotifyGiveFromISR(image_task_handle, &wake);
    portYIELD_FROM_ISR(wake);
}

static bool cnn_init(void)
{
    u32 id = MBWB_CNN_Read(CNN_ID);
    xil_printf("CNN         ID 0x%08x %s\r\n", (unsigned)id, (id == CNN_ID_VALUE) ? "ok" : "MISSING");
    if (id != CNN_ID_VALUE) return false;

    MBWB_CNN_Write(CNN_IRQ_ENABLE, 0U);
    MBWB_CNN_Write(CNN_IRQ_STATUS, 3U);
    if (xPortInstallInterruptHandler(MBWB_CNN_INTERRUPT_ID, cnn_isr, NULL) != pdPASS) {
        xil_printf("CNN         cannot install the interrupt handler\r\n");
        return false;
    }
    vPortEnableInterrupt(MBWB_CNN_INTERRUPT_ID);
    return true;
}

/*
 * Add one image row to the 5x5 block sums; emit a CNN row every 5th image row.
 * RGB888 rows are summed from the raw received bytes (full precision); only the
 * LCD copy in row_px is quantized.  RGB565 rows expand 5/6-bit channels to 8 bits.
 */
static void downscale_row(u32 row, u32 depth)
{
    u32 bx = 0, sub = 0;

    for (u32 x = 0; x < IMG_W; x++) {
        if (depth == 24U) {
            acc_r[bx] += row_bytes[3U * x];
            acc_g[bx] += row_bytes[3U * x + 1U];
            acc_b[bx] += row_bytes[3U * x + 2U];
        } else {
            u32 p  = row_px[x];
            u32 r5 = p >> 11, g6 = (p >> 5) & 0x3FU, b5 = p & 0x1FU;
            acc_r[bx] += (u16)((r5 << 3) | (r5 >> 2));
            acc_g[bx] += (u16)((g6 << 2) | (g6 >> 4));
            acc_b[bx] += (u16)((b5 << 3) | (b5 >> 2));
        }
        if (++sub == CNN_BLOCK) { sub = 0; bx++; }
    }

    if ((row % CNN_BLOCK) == CNN_BLOCK - 1U) {
        u8 *out = &cnn_img[(row / CNN_BLOCK) * CNN_W * 3U];
        const u32 n = CNN_BLOCK * CNN_BLOCK, half = n / 2U;
        for (bx = 0; bx < CNN_W; bx++) {
            *out++ = (u8)((acc_r[bx] + half) / n);
            *out++ = (u8)((acc_g[bx] + half) / n);
            *out++ = (u8)((acc_b[bx] + half) / n);
            acc_r[bx] = acc_g[bx] = acc_b[bx] = 0U;
        }
    }
}

/*
 * Write CNN input row `by` (64 pixels x RGB = 48 words) into the CNN's image
 * RAM.  wb_cnn only accepts START after 12,288 bytes were written as full
 * words in ascending order from offset 0, which is exactly what rows 0..63 in
 * order give.  (An ABORT before the first row resets that count, see
 * receive_image.)
 */
static void cnn_load_row(u32 by)
{
    const u32 words = CNN_W * 3U / 4U;                       /* 48 */
    const u8 *src = &cnn_img[by * CNN_W * 3U];
    u32 off = CNN_IMAGE + by * CNN_W * 3U;

    for (u32 i = 0; i < words; i++, src += 4, off += 4U) {
        MBWB_CNN_Write(off, MBWB_CNN_Pack(src));
    }
}

/* ---------------- one image ---------------- */

static void receive_image(u32 index, u32 label, u32 depth)
{
    /* Bytes per row on the wire: 640 (RGB565) or 960 (RGB888), no padding. */
    const u32 row_length = IMG_W * (depth == 24U ? 3U : 2U);
    u32 crc = 0xFFFFFFFFU;
    u32 got = 0;
    u32 row;
    bool ok = true;
    Str s;

    xil_printf("[img %lu] receiving (expected %s)...\r\n", (unsigned long)index,
               (label < 4U) ? class_names[label] : "?");

    /* Side panels first: once the window is set, only pixels may follow. */
    lcd_left(index, label);
    lcd_right_state("rx...", LCD_BUSY);
    if (lcd_ok) {
        MBWB_LCD_setWindow((u32)LCD_IMG_X, (u32)LCD_IMG_Y,
                           (u32)LCD_IMG_X + IMG_W - 1U, (u32)LCD_IMG_Y + IMG_H - 1U);
    }
    memset(acc_r, 0, sizeof(acc_r));
    memset(acc_g, 0, sizeof(acc_g));
    memset(acc_b, 0, sizeof(acc_b));
    memset(&rx_t, 0, sizeof(rx_t));
    /* ABORT (harmless when idle) clears the CNN's loaded-bytes count, so a
     * previous partial load cannot block this image's START. */
    if (cnn_ok) MBWB_CNN_Write(CNN_COMMAND, 2U);

    /* Stopwatch starts as the FPGA tells the ESP32 to send the image. */
    stopwatch_init();
    u32 t_start = stopwatch_now();
    MBWB_ESPSPI_setUserStatus(STATUS_READY | STATUS_IMAGE | STATUS_RGB888);

    for (row = 0; row < IMG_H; row++) {
        if (!read_exact(row_bytes, row_length, &got)) {
            ok = false;
            break;
        }
        u32 ta = stopwatch_now();
        crc = crc_update(crc, row_bytes, row_length);   /* CRC over the raw wire bytes */
        u32 tb = stopwatch_now();
        if (depth == 24U) {
            /* LCD copy only: RGB888 -> RGB565.  CRC and CNN use the raw bytes. */
            for (u32 x = 0; x < IMG_W; x++) {
                const u8 *rgb = &row_bytes[3U * x];
                row_px[x] = (u16)(((u32)(rgb[0] >> 3) << 11) |
                                  ((u32)(rgb[1] >> 2) << 5) | (rgb[2] >> 3));
            }
        } else {
            for (u32 x = 0; x < IMG_W; x++) {
                row_px[x] = (u16)((row_bytes[2U * x] << 8) | row_bytes[2U * x + 1U]);
            }
        }
        u32 tc = stopwatch_now();
        if (lcd_ok) MBWB_LCD_writePixels(row_px, IMG_W);
        u32 td = stopwatch_now();
        downscale_row(row, depth);
        u32 te = stopwatch_now();
        /* Every 5th image row completes a CNN row: send it to the CNN now,
         * while the rest of the image is still arriving and being drawn. */
        if (cnn_ok && (row % CNN_BLOCK) == CNN_BLOCK - 1U) cnn_load_row(row / CNN_BLOCK);
        u32 tf = stopwatch_now();
        rx_t.crc  += tb - ta;
        rx_t.swap += tc - tb;
        rx_t.lcd  += td - tc;
        rx_t.down += te - td;
        rx_t.load += tf - te;
    }

    u32 t_rx = stopwatch_now();
    MBWB_ESPSPI_setUserStatus(STATUS_READY | STATUS_RGB888);

    if (!ok) {
        /* Partial rows were not CRC'd; report what arrived and drop any stragglers. */
        vTaskDelay(pdMS_TO_TICKS(100));
        MBWB_ESPSPI_flushRx();
    }
    crc = ~crc;

    u32 errors = MBWB_ESPSPI_getErrors();
    if (errors != 0U) {
        ok = false;
        MBWB_ESPSPI_clearErrors(errors);
    }

    /* "IMAGE <i> <bytes> bytes crc32=<hex>" for the ESP32 */
    s_reset(&s);
    s_str(&s, "IMAGE "); s_uint(&s, index);
    s_str(&s, " ");      s_uint(&s, got);
    s_str(&s, " bytes crc32="); s_hex8(&s, crc);
    s_str(&s, "\r\n");
    reply(s.buf);

    /* ---- START the CNN at once: its input was loaded row by row above ---- */
    bool classify = ok && cnn_ok;
    u32 t_cnn = t_rx;
    if (classify) {
        MBWB_CNN_Write(CNN_IRQ_STATUS, 3U);
        (void)ulTaskNotifyTake(pdTRUE, 0);
        irq_causes = 0U;
        MBWB_CNN_Write(CNN_IRQ_ENABLE, 3U);
        t_cnn = stopwatch_now();
        MBWB_CNN_Write(CNN_COMMAND, 1U);                    /* START */
    }

    /* ---- while the CNN runs: status drawing and console output ---- */
    u32 t_ov0 = stopwatch_now();
    if (classify) {
        lcd_bar("Classifying...", LCD_BUSY, NULL);
        lcd_right_state("CNN...", LCD_BUSY);
    }
    u32 t_ov1 = stopwatch_now();
    s_reset(&s); s_ms10(&s, to_ms10(t_start, t_rx));
    xil_printf("[img %lu] %lu bytes in %s ms, crc32=%08x%s%s\r\n", (unsigned long)index,
               (unsigned long)got, s.buf, (unsigned)crc,
               ok ? "" : " - INCOMPLETE",
               (errors & MBWB_ESPSPI_ERR_OVERRUN) ? " (RX overrun)" : "");
    print_rx_timing(index, t_rx - t_start);
    u32 t_ov2 = stopwatch_now();

    if (!classify) {
        lcd_right_state(ok ? "no CNN" : "FAILED", ok ? LCD_BUSY : LCD_BAD);
        vTaskDelay(pdMS_TO_TICKS(IMAGE_HOLD_MS));
        return;
    }

    /* ---- CNN result: the stopwatch stopped in the ISR (t_irq) ---- */
    bool done = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(CNN_TIMEOUT_MS)) != 0U;
    u32 t_wake = stopwatch_now();
    MBWB_CNN_Write(CNN_IRQ_ENABLE, 0U);

    if (!done || (irq_causes & 2U) != 0U) {
        xil_printf("[img %lu] CNN %s (status 0x%08x, error 0x%08x)\r\n", (unsigned long)index,
                   done ? "error" : "timed out", (unsigned)MBWB_CNN_Read(CNN_STATUS),
                   (unsigned)MBWB_CNN_Read(CNN_ERROR));
        reply("CLASS error\r\n");
        lcd_bar("CNN error", LCD_BAD, NULL);
        lcd_right_state("FAILED", LCD_BAD);
        vTaskDelay(pdMS_TO_TICKS(IMAGE_HOLD_MS));
        return;
    }
    u32 t_done = t_irq;

    u32 cls    = MBWB_CNN_Read(CNN_CLASS) & 3U;
    u32 cycles = MBWB_CNN_Read(CNN_CYCLES);
    s32 scores[4];
    for (u32 i = 0; i < 4U; i++) scores[i] = (s32)MBWB_CNN_Read(CNN_LOGITS + i * 4U);

    /* classified = receive + start + CNN (all from the same stopwatch) */
    u32 total10 = to_ms10(t_start, t_done);
    u32 rx10    = to_ms10(t_start, t_rx);
    u32 cnn10   = to_ms10(t_cnn, t_done);
    const char *verdict = (label >= 4U) ? "-" : (cls == label) ? "PASS" : "FAIL";
    u16 color = (label >= 4U) ? LCD_TEXT : (cls == label) ? LCD_GOOD : LCD_BAD;

    /* "Classified as cat" / "in 523.4 ms" */
    Str l1, l2;
    s_reset(&l1); s_str(&l1, "Classified as "); s_str(&l1, class_names[cls]);
    s_reset(&l2); s_str(&l2, "in "); s_ms10(&l2, total10); s_str(&l2, " ms");
    lcd_bar(l1.buf, color, l2.buf);
    lcd_right_result(verdict, color, rx10, cnn10, scores);
    u32 t_shown = stopwatch_now();

    /* "CLASS <i> <class> <ms> ms <verdict>" for the ESP32 */
    s_reset(&s);
    s_str(&s, "CLASS "); s_uint(&s, index); s_str(&s, " ");
    s_str(&s, class_names[cls]); s_str(&s, " ");
    s_ms10(&s, total10); s_str(&s, " ms "); s_str(&s, verdict); s_str(&s, "\r\n");
    reply(s.buf);

    /*
     * Console timeline (every interval from the same stopwatch):
     *   classified = receive + start + CNN                 (t_start .. t_done)
     *   overlapped with the CNN: LCD status + console      (t_ov0 .. t_ov2)
     *   on screen  = classified + CPU still busy + result  (t_start .. t_shown)
     */
    Str a, b, c, d;
    s_reset(&a); s_ms10(&a, total10);
    s_reset(&b); s_ms10(&b, rx10);
    s_reset(&c); s_ms10(&c, to_ms10(t_rx, t_cnn));
    s_reset(&d); s_ms10(&d, cnn10);
    xil_printf("[img %lu] %s (expected %s) %s: classified in %s ms = receive %s + start %s + CNN %s ms\r\n",
               (unsigned long)index, class_names[cls], (label < 4U) ? class_names[label] : "?",
               verdict, a.buf, b.buf, c.buf, d.buf);
    s_reset(&a); s_ms10(&a, to_ms10(t_ov0, t_ov1));
    s_reset(&b); s_ms10(&b, to_ms10(t_ov1, t_ov2));
    s_reset(&c); s_ms10(&c, to_ms10(t_done, t_wake));
    xil_printf("          during the CNN: LCD status %s + console %s ms (CPU still busy %s ms after it finished)\r\n",
               a.buf, b.buf, c.buf);
    s_reset(&a); s_ms10(&a, to_ms10(t_start, t_shown));
    s_reset(&b); s_ms10(&b, to_ms10(t_wake, t_shown));
    xil_printf("          result on screen at %s ms (classified + CPU busy + result drawing %s ms)\r\n",
               a.buf, b.buf);
    s_reset(&a); s_ms10(&a, to_ms10(0U, cycles));
    xil_printf("          scores %ld %ld %ld %ld, CNN cycles %lu (%s ms)\r\n",
               (long)scores[0], (long)scores[1], (long)scores[2], (long)scores[3],
               (unsigned long)cycles, a.buf);

    /* Hold: the ESP32 waits for STATUS_IMAGE, which is only set for the next image. */
    vTaskDelay(pdMS_TO_TICKS(IMAGE_HOLD_MS));
}

/* ---------------- main task ---------------- */

static void image_task(void *unused)
{
    u32 mailbox;
    u8  text[64];

    (void)unused;
    image_task_handle = xTaskGetCurrentTaskHandle();
    xil_printf("\r\n=== ESP32 -> LCD + CNN image test ===\r\n");
#if defined(__OPTIMIZE__)
    xil_printf("Build       optimized (-O1 or higher)");
#else
    xil_printf("Build       -O0 (no optimization)");
#endif
#if defined(XPAR_MICROBLAZE_USE_DCACHE) && (XPAR_MICROBLAZE_USE_DCACHE != 0)
    xil_printf(", caches on\r\n");
#else
    xil_printf(", no caches\r\n");
#endif

    crc_init();

    lcd_ok = (MBWB_LCD_initialize(MBWB_LCD_BASEADDR) == XST_SUCCESS);
    xil_printf("LCD         %s\r\n", lcd_ok ? "ok" : "not found - console only");
    if (lcd_ok) MBWB_LCD_setRotation(LCD_ROTATION);
    lcd_waiting();

    cnn_ok = cnn_init();
    if (!cnn_ok && lcd_ok) lcd_box(0, 200, LCD_W, 24, "CNN not found - display only", LCD_BAD, 1U);

    if (MBWB_ESPSPI_initialize(MBWB_ESPSPI_BASEADDR) != XST_SUCCESS) {
        xil_printf("ESP32 link  not found - check the bitstream\r\n");
        if (lcd_ok) lcd_box(0, 224, LCD_W, 24, "ESP32 link not found", LCD_BAD, 1U);
        vTaskSuspend(NULL);
    }
    MBWB_ESPSPI_flushRx();
    MBWB_ESPSPI_flushTx();
    MBWB_ESPSPI_clearErrors(MBWB_ESPSPI_ERR_ALL);
    MBWB_ESPSPI_setAttentionAuto(true);         /* polled mode: no link interrupt */
    stopwatch_init();
    MBWB_ESPSPI_setUserStatus(STATUS_READY | STATUS_RGB888);
    reply("FPGA image app ready\r\n");
    xil_printf("ESP32 link  ready - type /img all in the ESP32 serial monitor\r\n");

    for (;;) {
        if (MBWB_ESPSPI_getMailbox(&mailbox)) {
            if (MBOX_CMD(mailbox) == MBOX_IMAGE) {
                /* Low mailbox byte = pixel depth.  The original sender leaves
                 * it 0 (RGB565); unsupported values start no receive. */
                u32 depth = mailbox & 0xFFU;
                if (depth == 0U) depth = 16U;
                if (depth != 16U && depth != 24U) {
                    xil_printf("[mailbox] 0x%08x unsupported depth\r\n", (unsigned)mailbox);
                    reply("IMAGE error unsupported depth\r\n");
                    continue;
                }
                receive_image((mailbox >> 16) & 0xFFU, (mailbox >> 8) & 0xFFU, depth);
                continue;
            }
            xil_printf("[mailbox] 0x%08x ignored\r\n", (unsigned)mailbox);
        }

        /* Text lines typed on the ESP32 just go to the console. */
        u32 n = MBWB_ESPSPI_read(text, sizeof(text));
        for (u32 i = 0; i < n; i++) {
            if (text[i] == '\n') xil_printf("\r\n");
            else if (text[i] != '\r') xil_printf("%c", text[i]);
        }

        u32 errors = MBWB_ESPSPI_getErrors();
        if (errors != 0U) {
            xil_printf("[link error] 0x%x\r\n", (unsigned)errors);
            MBWB_ESPSPI_clearErrors(errors);
        }

        if (n == 0U) vTaskDelay(1);
    }
}

/*
 * Turn on the MicroBlaze caches when the hardware has them (the DDR2 build:
 * program memory in DDR2 at 0x8800_0000, 8 KB I- and D-cache).  Nothing in the
 * FreeRTOS BSP does this, and without it every fetch and load goes to DDR2
 * uncached (~50x slower).  Peripherals are outside the cacheable range, so
 * register accesses are unaffected.  On the BRAM-only build this is a no-op.
 */
static void caches_enable(void)
{
#if defined(XPAR_MICROBLAZE_USE_ICACHE) && (XPAR_MICROBLAZE_USE_ICACHE != 0)
    Xil_ICacheInvalidate();
    Xil_ICacheEnable();
#endif
#if defined(XPAR_MICROBLAZE_USE_DCACHE) && (XPAR_MICROBLAZE_USE_DCACHE != 0)
    Xil_DCacheInvalidate();
    Xil_DCacheEnable();
#endif
}

int main(void)
{
    caches_enable();

    /* CNN interrupt off until the handler is installed. */
    MBWB_CNN_Write(CNN_IRQ_ENABLE, 0U);
    MBWB_CNN_Write(CNN_IRQ_STATUS, 3U);
    if (xTaskCreate(image_task, "image", 1024, NULL, tskIDLE_PRIORITY + 2, NULL) != pdPASS) return 1;
    vTaskStartScheduler();
    return 2;
}
