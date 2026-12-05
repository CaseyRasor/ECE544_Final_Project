/**
 * @file    test_mbwb_camera_freertos.c
 * @brief   test_mbwb_esp_image_swcnn_freertos.c plus a camera mode: SW15 picks
 *          Wi-Fi images from the ESP32 (everything as before) or the OV5640
 *          camera on Pmods JA/JB (wb_camera, Wishbone region 6), with live
 *          view on the LCD and one-button capture + classification.
 *
 * CAMERA MODE (what this copy adds):  SW15 up.
 *   Live view   the camera's 320x320 RGB565 frames go straight from wb_camera
 *               into the LCD's FIFO (no CPU per pixel), ~25 fps.
 *   BTNC        capture: the next whole frame goes to the LCD (where it stays
 *               frozen) and, at the same time, to the CNN downscaler, so the
 *               CNN classifies exactly the picture on the screen.  The CNN
 *               starts the moment the frame is in; the result is shown as for
 *               a Wi-Fi image ("Classified as ...", times, scores).  SW0 up
 *               uses the software CNN, as in Wi-Fi mode.
 *   BTNU        back to the live view (also after CAM_HOLD_MS, or on BTNC,
 *               which goes live and captures again at once).
 *   BTNL/BTNR   zoom out / in: the square of the sensor that is scaled to
 *               320x320 (1936 .. 640 sensor pixels, MBWB_CAM_ov5640SetZoom).
 *   BTND        camera measurements on the console (PCLK, frame and line
 *               times, frames sent to / cut / skipped by the LCD).
 *   SW2         LCD SPI clock: down 50 MHz with 116 us camera lines (~25 fps),
 *               up 25 MHz with 232 us lines (~12 fps, zoom up to level 3), in
 *               case the LCD module does not take 50 MHz.
 *   No camera   if the OV5640 does not answer, the peripheral's built-in
 *               moving colour bars stand in for it, so the whole path (live
 *               view, capture, downscaler, CNN) can be tried without one.
 *   While in camera mode the app refuses ESP32 images ("IMAGE error camera
 *   mode"); the ESP32 link's text still goes to the console.  The camera owns
 *   the link's downscaler (CTRL.DS_OWN) only while in camera mode.
 *   Sources: this file + MBWB_CAM.c + MBWB_CAM_OV5640.c + everything the
 *   software-CNN app uses.
 *
 * LCD in camera mode:
 *     y   0.. 79   "CAMERA LIVE" or "SHOT <n>", zoom level (or "test bars")
 *     y  80..399   live view / the captured frame, result bar over its bottom
 *     y 400..479   button help (live) or the result (as for Wi-Fi images)
 *
 * The rest is test_mbwb_esp_image_swcnn_freertos.c:
 *
 * SOFTWARE CNN:  SW0 picks the CNN.
 *   SW0 down  hardware CNN (the accelerator), as in test_mbwb_esp_image_freertos.c
 *   SW0 up    software CNN: the same int8 network in plain C on the MicroBlaze
 *             (sw_cnn.c, bit-exact with the hardware).  The receive is the same
 *             hardware path; the CPU then reads the 128x128 CNN input back from
 *             the CNN's image RAM (exactly what the accelerator classifies) and
 *             runs sw_cnn_run() on it.  The LCD, the 7-segment display and the
 *             CLASS reply show the software class and time (classified =
 *             receive + software CNN).  The hardware CNN still runs (0.8 ms) so
 *             the console can show both scores, whether they are identical, the
 *             speedup and where the software time goes, by layer type.
 *   At start-up the software CNN also runs the 5 built-in test images
 *   (cnn_test_images.h) and checks them against the hardware's scores.
 *   The other modes moved up one switch (SW1-SW9); SW6 (caches off) applies to
 *   the software CNN too (very slow).
 *   Sources: this file + sw_cnn.c + sw_cnn_model.c (+ the drivers as before).
 *
 * Original description:
 *   FreeRTOS: receive 320x320 RGB565 images from the ESP32 over the SPI
 *   link, stream them onto the ST7796S LCD, and classify them with the
 *   MobileNet CNN (Wishbone region 5).
 *
 * Works with the ESP32 bridge firmware (PlatformIO/ESP32_bridge): type
 *   /img all     send every embedded test image in turn
 *   /img <n>     send one image
 * in the ESP32 serial monitor.
 *
 * Also works with the Wi-Fi web uploader (PlatformIO/ESP32-image-uploader),
 * which can send RGB565, RGB888 or JPEG (compressed in the browser, decoded by
 * the link's hardware JPEG decoder, wb_esp_spi v2.2).
 *
 * IMAGE protocol (must match PlatformIO/ESP32_bridge/src/main.c and
 * PlatformIO/ESP32-image-uploader/src/SpiLink.cpp):
 *   1. ESP32 mailbox 0x02IILLDD: II = image index, LL = expected class
 *      (0 bird, 1 cat, 2 dog, 3 horse, 0xFF unknown), DD = format:
 *      0 (legacy RGB565), 16 (RGB565), 24 (RGB888) or 0x4A 'J' (JPEG).
 *   2. This app sets STATUS_IMAGE in the user status word when it is ready.
 *      STATUS_RGB888 (0x0008) is always set to advertise RGB888 support;
 *      STATUS_QUAD (0x0010) invites quad writes (SW7 down; wb_esp_spi v2.0);
 *      STATUS_JPEG (0x0020) advertises the hardware JPEG decoder (set when
 *      the bitstream has it, DSCTRL.JPEG_AVAIL).
 *   3. The ESP32 WRITEs 204,800 RGB565 bytes (high byte first) or 307,200
 *      RGB888 bytes (R, G, B, no alpha), row-major.
 *   4. This app clears STATUS_IMAGE and replies
 *        "IMAGE <II> <bytes> bytes crc32=<hex>\r\n"
 *      then classifies the image and replies
 *        "CLASS <II> <class> <ms> ms PASS|FAIL|-\r\n"
 *      and keeps the result on screen for IMAGE_HOLD_MS before it looks at
 *      the next mailbox (the ESP32 waits for STATUS_IMAGE meanwhile).
 *
 * JPEG images (DD = 0x4A): the stream is "JPEG" + the file length (u32, little
 * endian) + the baseline 4:2:0 320x320 .jpg file + 0..3 zero bytes to a
 * multiple of 4.  Two passes:
 *   pass 1  This app reads the 8-byte header and hands the file to the
 *           hardware: decoder -> downscaler -> CNN input, at link speed, with
 *           no CPU copy.  Receipt "IMAGE <II> <bytes> bytes crc32=<hex> show"
 *           (bytes and CRC of the whole stream); the CNN starts at once.
 *           Without the LCD the receipt has no " show" and pass 2 is skipped.
 *   pass 2  " show" asks the ESP32 for the same stream again.  This app sets
 *           STATUS_IMAGE once more, and this time the decoded pixels go to the
 *           CPU (pixel FIFO, read like raw RGB565) for the LCD, with the
 *           downscaler off so the CNN input is not touched while the CNN runs.
 *           Receipt "SHOW <II> <bytes> bytes crc32=<hex>".
 *   Then CLASS as above.  JPEG always uses the hardware CRC and downscaler
 *   (SW8, SW9 and SW3-5 do not apply); SW0 (hardware / software CNN), SW1
 *   (frame buffer / streaming), SW2, SW6 and SW7 do.
 *
 * Demo modes (slide switches, read at the start of each image; LEDs 0-9 show
 * them).  All switches down is the fastest version; each switch up turns one
 * speed-up off again, so its effect shows in the timing:
 *
 *   SW0  hardware CNN          up: software CNN on the MicroBlaze (see above)
 *   SW1  frame buffer          up: draw each row on the LCD as it arrives
 *   SW2  LCD SPI at 25 MHz     up: 12.5 MHz (the driver default)
 *   SW3  FIFO read as words    up: byte by byte, plus a separate pixel pass
 *                                  (RGB888: words = pixels converted by the
 *                                  hardware, ESP_RXPIX888; needs SW8/SW9 down)
 *   SW4  CRC 4 bytes per step  up: one byte per step
 *   SW5  RGB565 expansion LUT up: expand channels with shifts
 *   SW6  caches on             up: I- and D-cache off (very slow, DDR2 code)
 *   SW7  quad SPI              up: single-line SPI (the ESP32 decides from
 *                                  STATUS_QUAD; it needs the IO2/IO3 wires)
 *   SW8  hardware CRC-32       up: CRC in software (SW4 picks the version)
 *   SW9  hardware downscale    up: downscale in software (SW5 picks the
 *                                  version) and load the CNN row by row
 *
 * Hardware receive path (wb_esp_spi v2.0, SW8 and SW9 down): the peripheral
 * computes the CRC-32 of the payload and downscales it into the CNN input as
 * the bytes enter its RX FIFO, so the CPU only copies the pixels out (as
 * ready-made RGB565 pixel pairs, ESP_RXPIX32) into the frame buffer or onto
 * the LCD.  The CNN can start as soon as the last row has been read.
 *
 * Frame buffer: each 640-byte (RGB565) or 960-byte (RGB888) row is read from
 * the link, CRC'd, converted to RGB565 into a 200 KB frame buffer in DDR2 and
 * added to the CNN input.  The LCD is not touched while the image arrives, so
 * the receive runs close to the link speed and the CNN starts the moment the
 * last row is in; the image is drawn from the frame buffer while the CNN runs.
 *
 * Streaming (SW1 up): the LCD window is set to the image area once and each
 * row is written to the LCD as it arrives, so the receive is limited by the
 * LCD.  Flow control is automatic either way: when this task falls behind, the
 * link RX FIFO fills and the ESP32 waits for RX_FREE.
 *
 * CNN input: the 320x320 image is area-filtered to 128x128 RGB888
 * while the rows stream past.
 * Each finished 128-pixel row is written into the CNN
 * immediately, so the CNN is fully loaded when the last image row has been
 * drawn and START follows at once.  The CNN itself needs the whole image
 * before it can start. The RGB565 path matches the model training filter.
 *
 * While the CNN runs, the CPU draws the image (frame buffer) or
 * "Classifying..." (streaming) and prints the receive report, so that work
 * overlaps inference.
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
 * LCD (portrait 320 x 480; the screen is mounted upright):
 *     y   0.. 79   image number and expected class
 *     y  80..399   the 320 x 320 image; result bar over its bottom 64 rows
 *     y 400..479   PASS/FAIL, receive and CNN times, the four scores
 *
 * Seven-segment display: "rEAd4" once the app is ready for images (until
 * then it shows the hardware's reset text), then after each image the CNN
 * time on the left four digits and the receive time on the right four, in ms
 * (one decimal below 1000 ms).  "Err" marks a failed receive or CNN run.
 *
 * Sources: this file, MBWB_BIO.c, MBWB_CAM.c, MBWB_CAM_OV5640.c, MBWB_ESPSPI.c,
 *          MBWB_LCD.c, MBWB_LCD_font.c, MBWB_SSEG.c, sw_cnn.c, sw_cnn_model.c
 *          (MBWB_CNN.h is header-only)
 */
/* SPDX-License-Identifier: MIT */

#include <string.h>
#include "FreeRTOS.h"
#include "MBWB_BIO.h"
#include "task.h"
#include "MBWB_CAM.h"
#include "MBWB_CNN.h"
#include "sw_cnn.h"
#include "cnn_test_images.h"
#include "MBWB_ESPSPI.h"
#include "MBWB_HW.h"
#include "MBWB_LCD.h"
#include "MBWB_SSEG.h"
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
#define CNN_W               CNN_INPUT_WIDTH
#define AREA_GROUP          5U

/* Portrait: the landscape-flipped picture the other apps use, turned 90
 * degrees clockwise (each rotation step turns it 90 degrees clockwise).  If
 * the screen is upside down, use MBWB_LCD_ROTATION_PORTRAIT_FLIPPED. */
#define LCD_ROTATION        MBWB_LCD_ROTATION_PORTRAIT_FLIPPED	/* LCD on JC, mounted turned 180 (2026-12-04) */
/* LCD SPI clock = 100 MHz / (2 * (DIV + 1)): 1 = 25 MHz, 2 = 16.7 MHz, 3 = 12.5 MHz
 * (driver default).  A 320x320 image is 1.64 Mbit, so the LCD alone needs
 * 131 ms at 12.5 MHz but 66 ms at 25 MHz.  The ST7796S datasheet asks for
 * <= 15 MHz writes, but most modules run faster; if the picture shows
 * speckles or wrong colours, use 2 (or 3). */
#define LCD_CLKDIV          1U
#define LCD_CLKDIV_SLOW     3U          /* SW2 up: the driver default */

/* Demo switches (see the header comment): up = that speed-up off. */
#define SW_SOFT_CNN         0x0001U     /* SW0 up: classify with the software CNN */
#define SW_STREAM           0x0002U
#define SW_LCD_SLOW         0x0004U
#define SW_FIFO_BYTES       0x0008U
#define SW_CRC_BYTES        0x0010U
#define SW_DOWN_SLOW        0x0020U
#define SW_NO_CACHE         0x0040U
#define SW_SINGLE           0x0080U
#define SW_CRC_SW           0x0100U
#define SW_DOWN_SW          0x0200U
#define SW_MODES            0x03FFU
#define SW_CAMERA           0x8000U     /* SW15 up: camera mode */

/* Camera mode */
#define CAM_HOLD_MS         5000U       /* result on screen, then back to live */
#define CAM_CAPTURE_MS      300U        /* a capture waits <= 1 frame, then takes 1 */
#define CAM_ZOOM_DEFAULT    1U          /* 1536 sensor pixels square */
#define CAM_FLIP            true        /* image orientation (0x3820/0x3821) */
#define CAM_MIRROR          false
#define CAM_LCD_CLKDIV      0U          /* 50 MHz: 109 us per LCD line */
#define CAM_LCD_CLKDIV_SLOW 1U          /* SW2 up: 25 MHz */
#define CAM_LINE_US         116U        /* camera line period for the 50 MHz LCD */
#define CAM_LINE_US_SLOW    232U        /* ... for 25 MHz */
/* Built-in test bars: PCLK 12.5 MHz, 640 data + hblank PCLKs per line */
#define CAM_TP_PCLKDIV      3U
#define CAM_TP_HBLANK       760U        /* 112 us lines */
#define CAM_TP_HBLANK_SLOW  2260U       /* 232 us lines */
#define CAM_TP_VBLANK       20U

/* Pushbuttons (MBWB_BIO_getButtons: {BTNC, BTNU, BTND, BTNL, BTNR}) */
#define BTN_R               0x01U
#define BTN_L               0x02U
#define BTN_D               0x04U
#define BTN_U               0x08U
#define BTN_C               0x10U
#define BTN_LOCKOUT_MS      200U        /* ignore bounces after a press */
#define LCD_W               320
#define LCD_H               480
#define LCD_IMG_X           0
#define LCD_IMG_Y           80
#define LCD_PANEL_H         LCD_IMG_Y                       /* 80 px bands */
#define LCD_BOTTOM_Y        (LCD_IMG_Y + (s32)IMG_H)        /* 400 */
#define LCD_STATE_W         120                             /* bottom band: */
#define LCD_TIMES_X         LCD_STATE_W                     /*  state | times | scores */
#define LCD_TIMES_W         100
#define LCD_SCORES_X        (LCD_TIMES_X + LCD_TIMES_W)     /* 220 */
#define LCD_SCORES_W        (LCD_W - LCD_SCORES_X)          /* 100 */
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
#define STATUS_QUAD         0x0010U         /* ESP32 may send quad writes (v2.0) */
#define STATUS_JPEG         0x0020U         /* capability: hardware JPEG decoder (v2.2) */
#define MBOX_FMT_JPEG       0x4AU           /* mailbox DD for a JPEG stream ('J') */
#define JPEG_MAGIC          0x4745504AU     /* "JPEG" as read by ESP_RXDATA32 */
#define JPEG_MAX_BYTES      (IMG_W * IMG_H * 3U)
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
#define CNN_HZ              150000000U  /* CNN clock (clk_wiz_0 clk_out4, wb_cnn_cdc) */
#define TMR_TCSR1           0x10U
#define TMR_TLR1            0x14U
#define TMR_TCR1            0x18U
#define TCSR_ARHT           0x10U       /* auto reload */
#define TCSR_LOAD           0x20U
#define TCSR_ENT            0x80U       /* enable */

static const char *const class_names[4] = { "bird", "cat", "dog", "horse" };

/* ---------------- state ---------------- */

static bool lcd_ok, cnn_ok, jpeg_ok;
/* A camera shot is being classified: LCD labels say SHOT/capture, nothing is
 * sent to the ESP32, and cnn_result() does not hold the result itself. */
static bool cam_shot;
/* Capability bits in every user status word: RGB888, plus JPEG if the
 * bitstream has the decoder (the ESP32 checks them before each image). */
static u16  caps = STATUS_RGB888;
static TaskHandle_t image_task_handle;
static volatile u32 irq_causes;

static u32  crc_tab[4][256];                             /* slice-by-4 tables */
static u32  row_words[IMG_ROW_BYTES / 4U];               /* one row off the wire */
#define     row_bytes ((u8 *)row_words)                  /* same row as bytes */
static u16  row_px[IMG_W] __attribute__((aligned(4)));  /* streaming: one LCD row */
static u16  frame[IMG_W * IMG_H];                        /* RGB565 image, 200 KB, DDR2 */

/* Demo modes, read from the switches at the start of each image. */
typedef struct {
    u16  sw;
    bool buffered, lcd_fast, fifo_words, crc4, down_fast, caches;
    bool quad, hw_crc, hw_down, soft_cnn;
} Mode;
static Mode mode = { 0U, true, true, true, true, true, true, true, true, true, false };
static bool caches_on;                                   /* set by caches_enable() */
static void caches_enable(void);
static void caches_disable(void);
static u8   exp5[32], exp6[64];                          /* 5/6-bit -> 8-bit */
static u16  acc_r[CNN_W], acc_g[CNN_W], acc_b[CNN_W];   /* weighted sums, <= 6375 */
static u8   cnn_img[CNN_INPUT_BYTES];                    /* 128 x 128 x RGB888 */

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

/* CRC-32 tables (slice-by-4) and the RGB565 channel expansion tables. */
static void crc_init(void)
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

/* Running CRC-32 without the final inversion (start at 0xFFFFFFFF, invert at
 * the end), four bytes per step.  Each word holds the bytes in arrival order
 * with the first one in bits [7:0] (MicroBlaze is little-endian). */
static u32 crc_update_words(u32 crc, const u32 *w, u32 n)
{
    while (n--) {
        crc ^= *w++;
        crc = crc_tab[3][crc & 0xFFU] ^ crc_tab[2][(crc >> 8) & 0xFFU] ^
              crc_tab[1][(crc >> 16) & 0xFFU] ^ crc_tab[0][crc >> 24];
    }
    return crc;
}

/* The same CRC one byte per step (SW4 up: the original version). */
static u32 crc_update_bytes(u32 crc, const u8 *p, u32 n)
{
    while (n--) crc = crc_tab[0][(crc ^ *p++) & 0xFFU] ^ (crc >> 8);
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
    lcd_box(0, 200, LCD_W, 40, "Waiting for images", LCD_BUSY, 2U);
    lcd_box(0, 240, LCD_W, 24, "type /img all in the ESP32 monitor", LCD_DIM, 1U);
    lcd_box(0, 420, LCD_W, 24, "SW15 up: camera mode", LCD_DIM, 1U);
}

/* Top band: image number (left half) and expected class (right half). */
static void lcd_top(u32 index, u32 label)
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

/* Bottom band, state part only ("rx...", "FAILED", ...); clears the band. */
static void lcd_bottom_state(const char *state, u16 color)
{
    if (!lcd_ok) return;
    MBWB_LCD_fillRect(0, LCD_BOTTOM_Y, LCD_W, LCD_PANEL_H, LCD_BG);
    lcd_box(0, LCD_BOTTOM_Y, LCD_STATE_W, LCD_PANEL_H, state, color, 2U);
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

/* "24.6 ms" below 100 ms, else "140 ms" (the times column is narrow). */
static void lcd_ms(Str *s, u32 ms10)
{
    if (ms10 < 1000U) s_ms10(s, ms10);
    else s_uint(s, (ms10 + 5U) / 10U);
    s_str(s, " ms");
}

/* Bottom band after classification. */
static void lcd_bottom_result(const char *verdict, u16 color, u32 rx_ms10, u32 cnn_ms10,
                             const s32 *scores)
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

/* ---------------- seven-segment display ---------------- */

#define SS_BLANK            MBWB_SSEG_CC_SPACE

/* "rEAd4" on the left five digits: there is no 'y' character code. */
static void sseg_ready(void)
{
    (void)MBWB_SSEG_setAllDigits(MBWB_SSEG_HI, MBWB_SSEG_CC_LCR, MBWB_SSEG_CC_E,
                                 MBWB_SSEG_CC_A, MBWB_SSEG_CC_D, MBWB_SSEG_DP_NONE);
    (void)MBWB_SSEG_setAllDigits(MBWB_SSEG_LO, MBWB_SSEG_CC_4, SS_BLANK,
                                 SS_BLANK, SS_BLANK, MBWB_SSEG_DP_NONE);
}

/* One bank (4 digits): " Err". */
static void sseg_err(MBWB_SSEG_banks_t bank)
{
    (void)MBWB_SSEG_setAllDigits(bank, SS_BLANK, MBWB_SSEG_CC_E, MBWB_SSEG_CC_LCR,
                                 MBWB_SSEG_CC_LCR, MBWB_SSEG_DP_NONE);
}

static void sseg_blank(MBWB_SSEG_banks_t bank)
{
    (void)MBWB_SSEG_setAllDigits(bank, SS_BLANK, SS_BLANK, SS_BLANK, SS_BLANK,
                                 MBWB_SSEG_DP_NONE);
}

/* One bank: a time in 0.1 ms units, right-aligned.  Below 1000 ms it shows
 * one decimal ("14.2", "312.5"); from 1000 ms whole ms, capped at 9999. */
static void sseg_ms10(MBWB_SSEG_banks_t bank, u32 ms10)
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
    (void)MBWB_SSEG_setAllDigits(bank, d[3], d[2], d[1], d[0], dp);
}

/* ---------------- receive timing breakdown (stopwatch counts) ---------------- */

/*
 * Where the receive time goes, per image:
 *   wait  polls of the link that found its RX FIFO empty (waiting for the ESP32)
 *   fifo  polls that copied bytes out of the RX FIFO (Wishbone reads)
 *   crc   CRC-32 of each row
 *   swap  byte pairs -> RGB565 pixels
 *   lcd   pixel writes to the LCD FIFO (stalls when the LCD's SPI can't keep up)
 *   down  area-filter sums for the CNN input
 *   load  writing each completed 128-pixel CNN row into the CNN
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

/* read_exact() for whole 32-bit words (RGB565 rows: 160 words), no unpacking.
 * kind: RD_WORDS  raw words (ESP_RXDATA32, 4 bytes each)
 *       RD_PIX565 RGB565 pixel pairs, bytes swapped in hardware (ESP_RXPIX32)
 *       RD_PIX888 RGB888 pixel pairs converted to RGB565 in hardware
 *                 (ESP_RXPIX888, 6 bytes each) */
enum { RD_WORDS, RD_PIX565, RD_PIX888 };
static bool read_words_exact(u32 *buf, u32 nwords, int kind, u32 *got_total)
{
    u32 got = 0;
    TickType_t last = xTaskGetTickCount();

    while (got < nwords) {
        u32 t0 = stopwatch_now();
        u32 n = (kind == RD_PIX888) ? MBWB_ESPSPI_readPixels888(&buf[got], nwords - got)
              : (kind == RD_PIX565) ? MBWB_ESPSPI_readPixels(&buf[got], nwords - got)
                                    : MBWB_ESPSPI_readWords(&buf[got], nwords - got);
        if (n != 0U) {
            got += n;
            *got_total += ((kind == RD_PIX888) ? 6U : 4U) * n;
            last = xTaskGetTickCount();
            rx_t.fifo += stopwatch_now() - t0;
            continue;
        }
        if ((xTaskGetTickCount() - last) > pdMS_TO_TICKS(IMAGE_TIMEOUT_MS)) return false;
        taskYIELD();
        rx_t.wait += stopwatch_now() - t0;
    }
    return true;
}

/* "[img n] receive 642.1 ms = wait .. + fifo .. + crc .. + swap .. + lcd .. + down .. + other .." */
static void print_rx_timing(u32 index, u32 total)
{
    const u32 parts[7] = { rx_t.wait, rx_t.fifo, rx_t.crc, rx_t.swap, rx_t.lcd, rx_t.down, rx_t.load };
    /* "pixels" = building RGB565 pixels; "LCD" = writing them to the LCD
     * (streaming; with whole-word FIFO reads both happen in one pass and
     * count as LCD). */
    static const char *const names[7] = { "SPI wait", "FIFO read", "CRC", "pixels", "LCD",
                                          "downscale", "CNN load" };
    u32 sum = 0;
    Str s;

    s_reset(&s); s_ms10(&s, to_ms10(0U, total));
    xil_printf("[img %lu] receive %s ms =", (unsigned long)index, s.buf);
    for (u32 i = 0; i < 7U; i++) {
        if (parts[i] == 0U) continue;   /* e.g. no separate swap on the RGB565 path */
        sum += parts[i];
        s_reset(&s); s_ms10(&s, to_ms10(0U, parts[i]));
        xil_printf("%s %s %s", (sum == parts[i]) ? "" : " +", names[i], s.buf);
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

/* 320 to 128 uses two output bins per five source samples. The center
 * sample contributes once to each bin, and other samples count twice. */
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

static void downscale_row(u32 row, u32 depth, const u16 *row565, bool fast)
{
    const u32 phase = row % AREA_GROUP;
    const u32 output_row = 2U * (row / AREA_GROUP) + (phase == 4U);
    u8 *out = (phase == 2U || phase == 4U) ? &cnn_img[output_row * CNN_W * 3U] : NULL;

    for (u32 x = 0; x < IMG_W; x += AREA_GROUP) {
        u32 rgb[3][AREA_GROUP];
        for (u32 k = 0; k < AREA_GROUP; k++) {
            if (depth == 24U) {
                const u8 *p = &row_bytes[3U * (x + k)];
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

/* Write one completed row to the CNN input RAM in ascending word order. */
static void cnn_load_row(u32 by)
{
    const u32 words = CNN_W * 3U / 4U;
    const u8 *src = &cnn_img[by * CNN_W * 3U];
    u32 off = CNN_IMAGE + by * CNN_W * 3U;

    for (u32 i = 0; i < words; i++, src += 4, off += 4U) {
        MBWB_CNN_Write(off, MBWB_CNN_Pack(src));
    }
}

/* ---------------- one image ---------------- */

/* Where image row `row` goes in RGB565: the frame buffer, or the one-row
 * buffer that is written to the LCD straight away (streaming). */
static inline u16 *img_row(u32 row)
{
    return mode.buffered ? &frame[row * IMG_W] : row_px;
}

/* Frame buffer mode: draw the first `rows` rows of the frame buffer. */
static void lcd_draw_frame(u32 rows)
{
    if (!lcd_ok || rows == 0U) return;
    MBWB_LCD_setWindow((u32)LCD_IMG_X, (u32)LCD_IMG_Y,
                       (u32)LCD_IMG_X + IMG_W - 1U, (u32)LCD_IMG_Y + rows - 1U);
    MBWB_LCD_writePixels(frame, rows * IMG_W);
}

/* Read the demo switches, show them on LEDs 0-9 and apply them. */
static void read_mode(u32 index)
{
    u16 sw = MBWB_BIO_getSwitches() & SW_MODES;

    mode.sw         = sw;
    mode.buffered   = (sw & SW_STREAM) == 0U;
    mode.lcd_fast   = (sw & SW_LCD_SLOW) == 0U;
    mode.fifo_words = (sw & SW_FIFO_BYTES) == 0U;
    mode.crc4       = (sw & SW_CRC_BYTES) == 0U;
    mode.down_fast  = (sw & SW_DOWN_SLOW) == 0U;
    mode.caches     = (sw & SW_NO_CACHE) == 0U;
    mode.quad       = (sw & SW_SINGLE) == 0U;
    mode.hw_crc     = (sw & SW_CRC_SW) == 0U;
    mode.hw_down    = (sw & SW_DOWN_SW) == 0U;
    mode.soft_cnn   = (sw & SW_SOFT_CNN) != 0U;
    MBWB_BIO_setLEDs(sw);

    if (lcd_ok) MBWB_LCD_setClockDivider(mode.lcd_fast ? LCD_CLKDIV : LCD_CLKDIV_SLOW);
    if (mode.caches && !caches_on) caches_enable();
    else if (!mode.caches && caches_on) caches_disable();

    xil_printf("[img %lu] modes (SW9..0 = %c%c%c%c%c%c%c%c%c%c): %s CNN, %s, SPI %s, LCD %s MHz, "
               "FIFO %s, CRC %s, downscale %s, caches %s\r\n", (unsigned long)index,
               (sw & 0x200U) ? '1' : '0',
               (sw & 0x100U) ? '1' : '0', (sw & 0x80U) ? '1' : '0', (sw & 0x40U) ? '1' : '0',
               (sw & 0x20U) ? '1' : '0', (sw & 0x10U) ? '1' : '0', (sw & 0x08U) ? '1' : '0',
               (sw & 0x04U) ? '1' : '0', (sw & 0x02U) ? '1' : '0', (sw & 0x01U) ? '1' : '0',
               mode.soft_cnn ? "software" : "hardware",
               mode.buffered ? "frame buffer" : "streaming",
               mode.quad ? "quad offered" : "single-line",
               mode.lcd_fast ? "25" : "12.5",
               mode.fifo_words ? "words" : "bytes",
               mode.hw_crc ? "hardware" : mode.crc4 ? "software 4 bytes/step" : "software 1 byte/step",
               mode.hw_down ? "hardware" : mode.down_fast ? "software fast" : "software per pixel",
               mode.caches ? "on" : "off");
}

/* ---------------- software CNN (sw_cnn.c): the same network on the MicroBlaze ---------------- */

static u8  sw_img[CNN_INPUT_BYTES];     /* the CNN input, read back from the CNN */
static u32 sw_ticks[SWCNN_TICKS];

static uint32_t sw_clock(void) { return stopwatch_now(); }

/* Software CNN on rgb; *counts = stopwatch counts for the whole network. */
static u32 sw_cnn_timed(const u8 *rgb, int8_t scores[4], u32 *counts)
{
    u32 cls = sw_cnn_run(rgb, scores, sw_clock, sw_ticks);
    *counts = sw_ticks[SWCNN_TICKS - 1U] - sw_ticks[0];
    return cls;
}

/* Console: where the last software run spent its time, by layer type. */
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
    xil_printf("          software layers: input LUT %s, first conv %s, depthwise %s, "
               "pointwise %s, pool + FC %s ms\r\n", a.buf, b.buf, c.buf, d.buf, e.buf);
}

/* The CNN input RAM, as the accelerator saw it (byte 0 in bits 7:0). */
static void cnn_read_input(u8 *dst)
{
    for (u32 i = 0; i < CNN_INPUT_BYTES / 4U; i++) {
        u32 w = MBWB_CNN_Read(CNN_IMAGE + i * 4U);
        dst[4U * i]      = (u8)w;
        dst[4U * i + 1U] = (u8)(w >> 8);
        dst[4U * i + 2U] = (u8)(w >> 16);
        dst[4U * i + 3U] = (u8)(w >> 24);
    }
}

/* Start-up check: the built-in test images against the hardware's scores. */
static void sw_cnn_selftest(void)
{
    u32 bad = 0, total = 0;
    xil_printf("SW CNN      %u layers, %u weight bytes; checking %u test images "
               "(about a second each)...\r\n", (unsigned)SWCNN_LAYERS,
               (unsigned)SWCNN_WEIGHT_BYTES, (unsigned)CNN_TEST_IMAGE_COUNT);
    for (u32 f = 0; f < CNN_TEST_IMAGE_COUNT; f++) {
        int8_t sc[4];
        u32 counts;
        u32 cls = sw_cnn_timed(cnn_test_images[f], sc, &counts);
        bool same = true;
        for (u32 i = 0; i < 4U; i++) same = same && (sc[i] == cnn_test_scores[f][i]);
        bad += same ? 0U : 1U;
        total += counts;
        Str a;
        s_reset(&a); s_ms10(&a, to_ms10(0U, counts));
        xil_printf("            test %lu: %s, scores %d %d %d %d %s, %s ms\r\n", (unsigned long)f,
                   class_names[cls & 3U], sc[0], sc[1], sc[2], sc[3],
                   same ? "(= hardware)" : "(DIFFERENT from hardware)", a.buf);
    }
    Str a;
    s_reset(&a); s_ms10(&a, to_ms10(0U, total / CNN_TEST_IMAGE_COUNT));
    xil_printf("SW CNN      %s, %s ms per image average\r\n",
               bad ? "MISMATCH with the hardware scores" : "bit-exact with the hardware", a.buf);
    sw_cnn_profile();
}

/*
 * Wait for the CNN started at t_cnn, then show and send its result and hold
 * it on screen.  t_start..t_rx was the receive; t_ov0..t_ov1 the work done
 * while the CNN ran (`overlap` names it), t_ov1..t_ov2 the console report.
 */
static void cnn_result(u32 index, u32 label, u32 t_start, u32 t_rx, u32 t_cnn,
                       u32 t_ov0, u32 t_ov1, u32 t_ov2, const char *overlap)
{
    Str s;
    /* camera shots: "[shot n]", "capture" instead of "receive" */
    const char *tag = cam_shot ? "shot" : "img";
    const char *rx_name = cam_shot ? "capture" : "receive";

    /* ---- CNN result: the stopwatch stopped in the ISR (t_irq) ---- */
    bool done = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(CNN_TIMEOUT_MS)) != 0U;
    u32 t_wake = stopwatch_now();
    MBWB_CNN_Write(CNN_IRQ_ENABLE, 0U);

    if (!done || (irq_causes & 2U) != 0U) {
        xil_printf("[%s %lu] CNN %s (status 0x%08x, error 0x%08x)\r\n", tag, (unsigned long)index,
                   done ? "error" : "timed out", (unsigned)MBWB_CNN_Read(CNN_STATUS),
                   (unsigned)MBWB_CNN_Read(CNN_ERROR));
        if (!cam_shot) reply("CLASS error\r\n");
        lcd_bar("CNN error", LCD_BAD, NULL);
        lcd_bottom_state("FAILED", LCD_BAD);
        sseg_err(MBWB_SSEG_HI);
        sseg_ms10(MBWB_SSEG_LO, to_ms10(t_start, t_rx));
        if (!cam_shot) vTaskDelay(pdMS_TO_TICKS(IMAGE_HOLD_MS));
        return;
    }
    u32 t_done = t_irq;

    const u32 hw_cls = MBWB_CNN_Read(CNN_CLASS) & 3U;
    u32 cycles = MBWB_CNN_Read(CNN_CYCLES);
    s32 hw_scores[4];
    for (u32 i = 0; i < 4U; i++) hw_scores[i] = (s32)MBWB_CNN_Read(CNN_LOGITS + i * 4U);
    const u32 hw10 = to_ms10(t_cnn, t_done);

    /* classified = receive + start + CNN (all from the same stopwatch) */
    u32 cls     = hw_cls;
    s32 scores[4] = { hw_scores[0], hw_scores[1], hw_scores[2], hw_scores[3] };
    u32 total10 = to_ms10(t_start, t_done);
    u32 rx10    = to_ms10(t_start, t_rx);
    u32 cnn10   = hw10;

    /*
     * SW0 up: the software CNN classifies the same input (read back from the
     * CNN's image RAM: exactly what the accelerator saw).  Its class, scores
     * and time are what the LCD, the 7-segment display and the ESP32 get;
     * classified = receive + software CNN.  The hardware result above (0.8 ms,
     * already done) is only the console's check that the two are identical.
     */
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

    /* "Classified as cat" / "in 523.4 ms" */
    Str l1, l2;
    s_reset(&l1); s_str(&l1, "Classified as "); s_str(&l1, class_names[cls]);
    s_reset(&l2); s_str(&l2, "in "); s_ms10(&l2, total10); s_str(&l2, " ms");
    if (mode.soft_cnn) s_str(&l2, " (SW)");
    lcd_bar(l1.buf, color, l2.buf);
    lcd_bottom_result(verdict, color, rx10, cnn10, scores);
    sseg_ms10(MBWB_SSEG_HI, cnn10);         /* left: CNN */
    sseg_ms10(MBWB_SSEG_LO, rx10);          /* right: receive */
    u32 t_shown = stopwatch_now();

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
    s_reset(&a); s_ms10(&a, total10);
    s_reset(&b); s_ms10(&b, rx10);
    s_reset(&c); s_ms10(&c, to_ms10(t_rx, t_cnn));
    s_reset(&d); s_ms10(&d, cnn10);
    if (mode.soft_cnn)
        xil_printf("[%s %lu] %s (expected %s) %s: classified in %s ms = %s %s + software CNN %s ms\r\n",
                   tag, (unsigned long)index, class_names[cls], (label < 4U) ? class_names[label] : "?",
                   verdict, a.buf, rx_name, b.buf, d.buf);
    else
        xil_printf("[%s %lu] %s (expected %s) %s: classified in %s ms = %s %s + start %s + CNN %s ms\r\n",
                   tag, (unsigned long)index, class_names[cls], (label < 4U) ? class_names[label] : "?",
                   verdict, a.buf, rx_name, b.buf, c.buf, d.buf);
    s_reset(&a); s_ms10(&a, to_ms10(t_ov0, t_ov1));
    s_reset(&b); s_ms10(&b, to_ms10(t_ov1, t_ov2));
    s_reset(&c); s_ms10(&c, to_ms10(t_done, t_wake));
    xil_printf("          during the CNN: %s %s + console %s ms (CPU still busy %s ms after it finished)\r\n",
               overlap, a.buf, b.buf, c.buf);
    s_reset(&a); s_ms10(&a, to_ms10(t_start, t_shown));
    s_reset(&b); s_ms10(&b, to_ms10(t_wake, t_shown));
    xil_printf("          result on screen at %s ms (classified + CPU busy + result drawing %s ms)\r\n",
               a.buf, b.buf);
    s_reset(&a); s_ms10(&a, (cycles + CNN_HZ / 20000U) / (CNN_HZ / 10000U));
    xil_printf("          hardware scores %ld %ld %ld %ld, CNN cycles %lu (%s ms at 150 MHz)\r\n",
               (long)hw_scores[0], (long)hw_scores[1], (long)hw_scores[2], (long)hw_scores[3],
               (unsigned long)cycles, a.buf);
    if (mode.soft_cnn) {
        const u32 hw_counts = t_done - t_cnn;
        const u32 speedup = hw_counts ? (sw_counts + hw_counts / 2U) / hw_counts : 0U;
        s_reset(&b); s_ms10(&b, hw10);
        xil_printf("          software scores %ld %ld %ld %ld - %s the hardware's; software %s ms, "
                   "hardware %s ms (hardware %lu x faster)\r\n",
                   (long)scores[0], (long)scores[1], (long)scores[2], (long)scores[3],
                   same ? "identical to" : "DIFFERENT from", d.buf, b.buf, (unsigned long)speedup);
        sw_cnn_profile();
    }

    /* Hold: the ESP32 waits for STATUS_IMAGE, which is only set for the next image.
     * (Camera shots: the camera loop holds the result and watches the buttons.) */
    if (!cam_shot) vTaskDelay(pdMS_TO_TICKS(IMAGE_HOLD_MS));
}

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
    read_mode(index);

    /* Side panels first: once the window is set, only pixels may follow. */
    lcd_top(index, label);
    lcd_bottom_state("rx...", LCD_BUSY);
    if (lcd_ok && !mode.buffered) {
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
    /* Hardware CRC and downscaler (SW8/SW9 down) restart before the first
     * byte; the downscaler writes the CNN input itself (after the ABORT). */
    const bool hw_down = mode.hw_down && cnn_ok;
    MBWB_ESPSPI_crcRestart();
    MBWB_ESPSPI_downscaleStart(hw_down, depth == 24U);

    /* Stopwatch starts as the FPGA tells the ESP32 to send the image. */
    stopwatch_init();
    const u32 xfers0 = MBWB_ESPSPI_getTransferCount();
    u32 t_start = stopwatch_now();
    MBWB_ESPSPI_setUserStatus(STATUS_READY | STATUS_IMAGE | caps |
                              (mode.quad ? STATUS_QUAD : 0U));

    for (row = 0; row < IMG_H; row++) {
        /* SW3: whole 32-bit words from the FIFO, or bytes.  With the
         * hardware CRC (and, for RGB888, the hardware downscale) the raw
         * bytes are not needed, so the words come as ready-made RGB565 pixel
         * pairs straight into the row: RGB565 swapped, RGB888 converted, by
         * the link hardware (no pass over the pixels). */
        const bool words  = mode.fifo_words && depth != 24U;
        const bool pix888 = mode.fifo_words && depth == 24U && mode.hw_crc && hw_down;
        const bool pixels = (words && mode.hw_crc) || pix888;
        u16 *const row565 = img_row(row);
        if (pixels ? !read_words_exact((u32 *)row565, IMG_W / 2U,
                                       pix888 ? RD_PIX888 : RD_PIX565, &got)
            : words ? !read_words_exact(row_words, row_length / 4U, RD_WORDS, &got)
                    : !read_exact(row_bytes, row_length, &got)) {
            ok = false;
            break;
        }
        u32 ta = stopwatch_now();
        /* CRC over the raw wire bytes (row_words and row_bytes are the same row) */
        if (!mode.hw_crc)
            crc = mode.crc4 ? crc_update_words(crc, row_words, row_length / 4U)
                            : crc_update_bytes(crc, row_bytes, row_length);
        u32 tb = stopwatch_now();
        const bool draw = lcd_ok && !mode.buffered;
        u32 tc, td;
        if (pixels) {
            /* already in place; streaming: write the pairs to the LCD */
            if (draw) {
                const u32 *w = (const u32 *)row565;
                for (u32 i = 0; i < IMG_W / 2U; i++) {
                    MBWB_L_writeReg(MBWB_LCD_BASEADDR, MBWB_LCD_DATA16_REG, w[i] & 0xFFFFU);
                    MBWB_L_writeReg(MBWB_LCD_BASEADDR, MBWB_LCD_DATA16_REG, w[i] >> 16);
                }
            }
            tc = td = stopwatch_now();
            if (draw) rx_t.lcd += tc - tb;
        } else if (words) {
            /* One pass: build each pixel from the word (wire order is high
             * byte first) and, when streaming, write it straight to the LCD. */
            u16 *px = row565;
            if (draw) {
                for (u32 i = 0; i < row_length / 4U; i++) {
                    u32 w  = row_words[i];
                    u32 p0 = ((w & 0xFFU) << 8) | ((w >> 8) & 0xFFU);
                    u32 p1 = ((w >> 8) & 0xFF00U) | (w >> 24);
                    MBWB_L_writeReg(MBWB_LCD_BASEADDR, MBWB_LCD_DATA16_REG, p0);
                    MBWB_L_writeReg(MBWB_LCD_BASEADDR, MBWB_LCD_DATA16_REG, p1);
                    *px++ = (u16)p0;
                    *px++ = (u16)p1;
                }
            } else {
                for (u32 i = 0; i < row_length / 4U; i++) {
                    u32 w = row_words[i];
                    *px++ = (u16)(((w & 0xFFU) << 8) | ((w >> 8) & 0xFFU));
                    *px++ = (u16)(((w >> 8) & 0xFF00U) | (w >> 24));
                }
            }
            tc = td = stopwatch_now();
            if (draw) rx_t.lcd  += tc - tb;
            else      rx_t.swap += tc - tb;
        } else {
            if (depth == 24U) {
                /* LCD copy only: RGB888 -> RGB565.  CRC and CNN use the raw bytes. */
                for (u32 x = 0; x < IMG_W; x++) {
                    const u8 *rgb = &row_bytes[3U * x];
                    row565[x] = (u16)(((u32)(rgb[0] >> 3) << 11) |
                                      ((u32)(rgb[1] >> 2) << 5) | (rgb[2] >> 3));
                }
            } else {
                for (u32 x = 0; x < IMG_W; x++) {
                    row565[x] = (u16)((row_bytes[2U * x] << 8) | row_bytes[2U * x + 1U]);
                }
            }
            tc = stopwatch_now();
            if (draw) MBWB_LCD_writePixels(row565, IMG_W);
            td = stopwatch_now();
            rx_t.swap += tc - tb;
            rx_t.lcd  += td - tc;
        }
        /* SW9 up: software downscale.  Source row phases 2 and 4 complete a CNN
         * row: send it to the CNN now, while the rest is still arriving. */
        if (!hw_down) downscale_row(row, depth, row565, mode.down_fast);
        u32 te = stopwatch_now();
        u32 phase = row % AREA_GROUP;
        if (!hw_down && cnn_ok && (phase == 2U || phase == 4U))
            cnn_load_row(2U * (row / AREA_GROUP) + (phase == 4U));
        u32 tf = stopwatch_now();
        rx_t.crc  += tb - ta;
        rx_t.down += te - td;
        rx_t.load += tf - te;
    }

    u32 t_rx = stopwatch_now();
    const u32 xfers = (MBWB_ESPSPI_getTransferCount() - xfers0) & 0xFFFFU;
    MBWB_ESPSPI_setUserStatus(STATUS_READY | caps);

    if (!ok) {
        /* Partial rows were not CRC'd; report what arrived and drop any stragglers. */
        vTaskDelay(pdMS_TO_TICKS(100));
        MBWB_ESPSPI_flushRx();
    }
    crc = mode.hw_crc ? MBWB_ESPSPI_getCrc() : ~crc;

    /* The hardware downscaler must have written the whole CNN input (the
     * CNN would refuse START otherwise).  Then stop it until the next image. */
    u32 ds_words = hw_down ? MBWB_ESPSPI_getDownscaleCount() : 0U;
    MBWB_ESPSPI_downscaleStart(false, false);
    if (ok && hw_down && ds_words != CNN_INPUT_BYTES / 4U) {
        xil_printf("[img %lu] downscaler wrote %lu of %lu CNN input words\r\n", (unsigned long)index,
                   (unsigned long)ds_words, (unsigned long)(CNN_INPUT_BYTES / 4U));
        ok = false;
    }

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

    /* ---- while the CNN runs: draw the image (buffered) or a status bar ---- */
    u32 t_ov0 = stopwatch_now();
    if (mode.buffered) {
        lcd_draw_frame(row);                /* the rows that arrived */
    } else if (classify) {
        lcd_bar("Classifying...", LCD_BUSY, NULL);
        lcd_bottom_state("CNN...", LCD_BUSY);
    }
    u32 t_ov1 = stopwatch_now();
    s_reset(&s); s_ms10(&s, to_ms10(t_start, t_rx));
    xil_printf("[img %lu] %lu bytes in %s ms, crc32=%08x%s%s\r\n", (unsigned long)index,
               (unsigned long)got, s.buf, (unsigned)crc,
               ok ? "" : " - INCOMPLETE",
               (errors & MBWB_ESPSPI_ERR_OVERRUN) ? " (RX overrun)" : "");
    print_rx_timing(index, t_rx - t_start);
    /* How the ESP32 paced the image: SPI transactions (writes and status
     * polls), and the link rate seen by the FPGA. */
    {
        u32 ms10 = to_ms10(t_start, t_rx);
        u32 kbps = ms10 ? (got * 80U) / ms10 : 0U;          /* bytes per 0.1 ms * 8 = kbit/s */
        xil_printf("[img %lu] link: %lu SPI transactions (%lu bytes each on average), %lu kbit/s\r\n",
                   (unsigned long)index, (unsigned long)xfers,
                   (unsigned long)(xfers ? got / xfers : 0U), (unsigned long)kbps);
    }
    u32 t_ov2 = stopwatch_now();

    if (!classify) {
        lcd_bottom_state(ok ? "no CNN" : "FAILED", ok ? LCD_BUSY : LCD_BAD);
        sseg_blank(MBWB_SSEG_HI);
        if (ok) sseg_ms10(MBWB_SSEG_LO, to_ms10(t_start, t_rx));
        else    sseg_err(MBWB_SSEG_LO);
        vTaskDelay(pdMS_TO_TICKS(IMAGE_HOLD_MS));
        return;
    }

    cnn_result(index, label, t_start, t_rx, t_cnn, t_ov0, t_ov1, t_ov2,
               mode.buffered ? "LCD image" : "LCD status");
}

/* ---------------- JPEG images (wb_esp_spi v2.2 hardware decoder) ---------------- */

/* Read the stream header ("JPEG" + u32 length) from the RX FIFO; 0 if bad. */
static u32 jpeg_header(u32 *got)
{
    u32 hdr[2];
    if (!read_words_exact(hdr, 2U, RD_WORDS, got)) return 0U;
    if (hdr[0] != JPEG_MAGIC || hdr[1] < 4U || hdr[1] > JPEG_MAX_BYTES) {
        xil_printf("        bad JPEG header %08x %08x\r\n", (unsigned)hdr[0], (unsigned)hdr[1]);
        return 0U;
    }
    return hdr[1];
}

/*
 * Wait until the hardware has taken all `len` file bytes and sent every
 * decoded row on (and, with `need_ds`, the downscaler has written the whole
 * CNN input).  false on a decoder error or if nothing moves for
 * IMAGE_TIMEOUT_MS.
 */
static bool jpeg_wait(u32 len, bool need_ds)
{
    TickType_t last = xTaskGetTickCount();
    u32 last_cnt = 0U, last_ds = 0U;

    for (;;) {
        const u32 ctrl = MBWB_ESPSPI_getDownscaleControl();
        const u32 cnt  = MBWB_ESPSPI_jpegCount();
        const u32 ds   = need_ds ? MBWB_ESPSPI_getDownscaleCount() : 0U;
        if ((ctrl & MBWB_ESPSPI_DSCTRL_JERROR_MASK) != 0U) {
            xil_printf("        JPEG decoder error (bad or unsupported JPEG)\r\n");
            return false;
        }
        if (cnt == len && (ctrl & MBWB_ESPSPI_DSCTRL_JDONE_MASK) != 0U &&
            (!need_ds || ds == CNN_INPUT_BYTES / 4U))
            return true;
        if (cnt != last_cnt || ds != last_ds) {
            last_cnt = cnt; last_ds = ds;
            last = xTaskGetTickCount();
        } else if ((xTaskGetTickCount() - last) > pdMS_TO_TICKS(IMAGE_TIMEOUT_MS)) {
            xil_printf("        JPEG stalled: %lu of %lu bytes, DSCTRL 0x%03x, %lu CNN words\r\n",
                       (unsigned long)cnt, (unsigned long)len, (unsigned)ctrl, (unsigned long)ds);
            return false;
        }
        taskYIELD();
    }
}

/* End of a JPEG pass: leave JPEG mode, read the 0..3 padding bytes from the
 * RX FIFO (they follow the file), clear STATUS_IMAGE.  Returns the CRC of
 * the stream; *got counts the bytes. */
static u32 jpeg_finish(u32 len, bool ok, u32 *got)
{
    u8 pad[4];
    const u32 npad = (4U - (len & 3U)) & 3U;

    MBWB_ESPSPI_jpegStop();
    if (ok && npad != 0U && !read_exact(pad, npad, got)) ok = false;
    MBWB_ESPSPI_setUserStatus(STATUS_READY | caps);
    if (!ok) {
        vTaskDelay(pdMS_TO_TICKS(100));        /* let stragglers arrive, then drop them */
        MBWB_ESPSPI_flushRx();
    }
    return MBWB_ESPSPI_getCrc();
}

/* "<tag> <i> <bytes> bytes crc32=<hex>[ show]" for the ESP32 */
static void jpeg_receipt(const char *tag, u32 index, u32 got, u32 crc, bool show)
{
    Str s;
    s_reset(&s);
    s_str(&s, tag); s_str(&s, " "); s_uint(&s, index);
    s_str(&s, " "); s_uint(&s, got);
    s_str(&s, " bytes crc32="); s_hex8(&s, crc);
    if (show) s_str(&s, " show");
    s_str(&s, "\r\n");
    reply(s.buf);
}

/*
 * Pass 2: the ESP32 resends the stream; the decoded pixels come to the CPU
 * (pixel FIFO, ESP_RXPIX32 as for raw RGB565) into the frame buffer, or
 * straight to the LCD when streaming (SW1 up).  The downscaler stays off: the
 * CNN may still be reading its input.  Returns true if the whole image came.
 */
static bool jpeg_display_pass(u32 index, u32 len)
{
    u32 got = 0U;
    bool ok;
    const bool draw = lcd_ok && !mode.buffered;

    MBWB_ESPSPI_crcRestart();
    if (draw) {
        MBWB_LCD_setWindow((u32)LCD_IMG_X, (u32)LCD_IMG_Y,
                           (u32)LCD_IMG_X + IMG_W - 1U, (u32)LCD_IMG_Y + IMG_H - 1U);
    }
    MBWB_ESPSPI_setUserStatus(STATUS_READY | STATUS_IMAGE | caps | (mode.quad ? STATUS_QUAD : 0U));
    u32 len2 = jpeg_header(&got);
    ok = len2 == len;
    if (!ok && len2 != 0U)
        xil_printf("[img %lu] display pass: length %lu, expected %lu\r\n", (unsigned long)index,
                   (unsigned long)len2, (unsigned long)len);
    if (ok) {
        MBWB_ESPSPI_jpegStart(len, false, true);
        for (u32 row = 0; row < IMG_H && ok; row++) {
            u32 n = 0U;
            u16 *const row565 = img_row(row);
            ok = read_words_exact((u32 *)row565, IMG_W / 2U, RD_PIX565, &n);
            if (ok && draw) {
                const u32 *w = (const u32 *)row565;
                for (u32 i = 0; i < IMG_W / 2U; i++) {
                    MBWB_L_writeReg(MBWB_LCD_BASEADDR, MBWB_LCD_DATA16_REG, w[i] & 0xFFFFU);
                    MBWB_L_writeReg(MBWB_LCD_BASEADDR, MBWB_LCD_DATA16_REG, w[i] >> 16);
                }
            }
        }
        ok = ok && jpeg_wait(len, false);
        got += MBWB_ESPSPI_jpegCount();
    }
    u32 crc = jpeg_finish(len, ok, &got);
    jpeg_receipt("SHOW", index, ok ? got : 0U, ok ? crc : 0U, false);
    if (ok && mode.buffered) lcd_draw_frame(IMG_H);
    return ok;
}

static void receive_jpeg(u32 index, u32 label)
{
    u32 got = 0U;
    bool ok;
    Str s;

    xil_printf("[img %lu] receiving JPEG (expected %s)...\r\n", (unsigned long)index,
               (label < 4U) ? class_names[label] : "?");
    read_mode(index);
    lcd_top(index, label);
    lcd_bottom_state("rx JPEG", LCD_BUSY);

    if (cnn_ok) MBWB_CNN_Write(CNN_COMMAND, 2U);    /* ABORT: clear a partial load */
    MBWB_ESPSPI_jpegStop();                         /* RX FIFO to the CPU for the header */
    MBWB_ESPSPI_crcRestart();

    /* ---- pass 1: header by the CPU, then decoder -> downscaler -> CNN ---- */
    stopwatch_init();
    const u32 xfers0 = MBWB_ESPSPI_getTransferCount();
    const u32 t_start = stopwatch_now();
    MBWB_ESPSPI_setUserStatus(STATUS_READY | STATUS_IMAGE | caps | (mode.quad ? STATUS_QUAD : 0U));
    const u32 len = jpeg_header(&got);
    const u32 t_hdr = stopwatch_now();
    ok = len != 0U;
    if (ok) {
        MBWB_ESPSPI_jpegStart(len, cnn_ok, false);
        ok = jpeg_wait(len, cnn_ok);
        got += MBWB_ESPSPI_jpegCount();
    }
    const u32 size = MBWB_ESPSPI_jpegSize();
    if (ok && size != ((IMG_H << 16) | IMG_W)) {
        xil_printf("[img %lu] JPEG is %lux%lu, expected %lux%lu\r\n", (unsigned long)index,
                   (unsigned long)(size & 0xFFFFU), (unsigned long)(size >> 16),
                   (unsigned long)IMG_W, (unsigned long)IMG_H);
        ok = false;
    }
    const u32 crc = jpeg_finish(len, ok, &got);
    const u32 t_rx = stopwatch_now();
    const u32 xfers = (MBWB_ESPSPI_getTransferCount() - xfers0) & 0xFFFFU;

    u32 errors = MBWB_ESPSPI_getErrors();
    if (errors != 0U) {
        ok = false;
        MBWB_ESPSPI_clearErrors(errors);
    }

    /* Receipt; a failed decode reports 0 bytes so the ESP32 cannot take a
     * correct CRC for success.  " show": send the stream again for the LCD. */
    const bool show = ok && lcd_ok;
    jpeg_receipt("IMAGE", index, ok ? got : 0U, ok ? crc : 0U, show);

    /* ---- START the CNN at once: the downscaler has loaded its input ---- */
    const bool classify = ok && cnn_ok;
    u32 t_cnn = t_rx;
    if (classify) {
        MBWB_CNN_Write(CNN_IRQ_STATUS, 3U);
        (void)ulTaskNotifyTake(pdTRUE, 0);
        irq_causes = 0U;
        MBWB_CNN_Write(CNN_IRQ_ENABLE, 3U);
        t_cnn = stopwatch_now();
        MBWB_CNN_Write(CNN_COMMAND, 1U);                    /* START */
    }

    /* ---- while the CNN runs: pass 2 for the display ---- */
    const u32 t_ov0 = stopwatch_now();
    bool shown = false;
    if (show) {
        if (!mode.buffered) lcd_bottom_state(classify ? "CNN..." : "rx JPEG", LCD_BUSY);
        shown = jpeg_display_pass(index, len);
    }
    const u32 t_ov1 = stopwatch_now();

    /* Console: pass 1 = everything up to the CNN input being ready. */
    {
        Str a, b, c;
        const u32 ms10 = to_ms10(t_start, t_rx);
        s_reset(&a); s_ms10(&a, ms10);
        s_reset(&b); s_ms10(&b, to_ms10(t_start, t_hdr));
        s_reset(&c); s_ms10(&c, to_ms10(t_ov0, t_ov1));
        xil_printf("[img %lu] JPEG %lu bytes (stream %lu), crc32=%08x%s%s\r\n", (unsigned long)index,
                   (unsigned long)len, (unsigned long)got, (unsigned)crc,
                   ok ? "" : " - FAILED", (errors & MBWB_ESPSPI_ERR_OVERRUN) ? " (RX overrun)" : "");
        xil_printf("[img %lu] receive %s ms = header %s ms + hardware decode/downscale (link-paced); "
                   "%lu SPI transactions, %lu kbit/s\r\n", (unsigned long)index, a.buf, b.buf,
                   (unsigned long)xfers, (unsigned long)(ms10 ? (got * 80U) / ms10 : 0U));
        if (show)
            xil_printf("[img %lu] display pass (ESP32 resend + pixels to the %s) %s ms%s\r\n",
                       (unsigned long)index, mode.buffered ? "frame buffer and LCD" : "LCD",
                       c.buf, shown ? "" : " - FAILED");
    }
    const u32 t_ov2 = stopwatch_now();

    if (!classify) {
        lcd_bottom_state(ok ? "no CNN" : "FAILED", ok ? LCD_BUSY : LCD_BAD);
        if (!ok) lcd_bar("JPEG failed", LCD_BAD, NULL);
        sseg_blank(MBWB_SSEG_HI);
        if (ok) sseg_ms10(MBWB_SSEG_LO, to_ms10(t_start, t_rx));
        else    sseg_err(MBWB_SSEG_LO);
        vTaskDelay(pdMS_TO_TICKS(IMAGE_HOLD_MS));
        return;
    }
    (void)s;
    cnn_result(index, label, t_start, t_rx, t_cnn, t_ov0, t_ov1, t_ov2, "display pass");
}

/* ---------------- camera mode (SW15 up) ---------------- */

typedef enum { CAM_OFF, CAM_LIVE, CAM_RESULT } CamState;

static CamState   cam_state = CAM_OFF;
static bool       cam_periph_ok;        /* wb_camera is in the bitstream */
static bool       cam_sensor_ok;        /* the OV5640 answered and is set up */
static bool       cam_tp;               /* test bars instead of the sensor */
static bool       cam_lcd_slow;         /* SW2 up when the live view started */
static bool       cam_refused;          /* SW15 up but no camera peripheral: said so once */
static u32        cam_zoom = CAM_ZOOM_DEFAULT;
static u32        cam_shots;
static TickType_t cam_t_result;         /* when the last result went up */
static TickType_t cam_t_info;           /* console report due (0 = none) */
static u8         btn_prev;
static TickType_t btn_t_last;

/* Buttons that went down since the last call (one per BTN_LOCKOUT_MS). */
static u8 buttons_pressed(void)
{
    u8 b = MBWB_BIO_getButtons() & 0x1FU;
    u8 p = b & (u8)~btn_prev;
    btn_prev = b;
    if (p == 0U) return 0U;
    if ((xTaskGetTickCount() - btn_t_last) < pdMS_TO_TICKS(BTN_LOCKOUT_MS)) return 0U;
    btn_t_last = xTaskGetTickCount();
    return p;
}

static u32 cam_line_us(void)   { return cam_lcd_slow ? CAM_LINE_US_SLOW : CAM_LINE_US; }
static u32 cam_max_zoom(void)  { return MBWB_CAM_ov5640MaxZoom(cam_line_us()); }

/* Console: what the peripheral measures (bring-up: is the camera's timing right?) */
static void cam_print_info(void)
{
    MBWB_CAM_Info i;
    Str a, b, c, d;
    MBWB_CAM_getInfo(&i);
    s_reset(&a); s_ms10(&a, i.frame_clocks / 10000U);                     /* ms */
    s_reset(&b); s_ms10(&b, i.frame_clocks ? 1000000000U / i.frame_clocks : 0U); /* fps */
    s_reset(&c); s_ms10(&c, i.line_clocks / 10U);                         /* us */
    s_reset(&d); s_ms10(&d, i.href_clocks / 10U);                         /* us */
    xil_printf("[camera] %s, zoom %lu (%lu sensor px), LCD %s MHz\r\n",
               cam_tp ? "test bars (no camera)" : "OV5640", (unsigned long)cam_zoom,
               (unsigned long)MBWB_CAM_ov5640ZoomSide(cam_zoom), cam_lcd_slow ? "25" : "50");
    xil_printf("         PCLK %lu kHz, frame %s ms (%s fps), line %s us (HREF %s us), last frame %lux%lu\r\n",
               (unsigned long)i.pclk_khz, a.buf, b.buf, c.buf, d.buf,
               (unsigned long)i.last_w, (unsigned long)i.last_h);
    xil_printf("         frames %lu, to the LCD %lu, cut short %lu, skipped %lu, status 0x%06lx, CTRL 0x%03lx\r\n",
               (unsigned long)i.frames, (unsigned long)i.lcd_frames, (unsigned long)i.lcd_cut,
               (unsigned long)i.lcd_skipped, (unsigned long)i.status, (unsigned long)MBWB_CAM_getCtrl());
    if (i.pclk_khz == 0U)
        xil_printf("         no PCLK: check the JA/JB wiring and the camera's power\r\n");
    else if (i.last_w != MBWB_CAM_IMG_W || i.last_h != MBWB_CAM_IMG_H)
        xil_printf("         frames are not 320x320: HREF/VSYNC polarity or the camera setup\r\n");
    else if (i.lcd_cut != 0U)
        xil_printf("         frames cut short: camera lines come faster than the LCD takes them\r\n");
}

/* Top band: "CAMERA LIVE" / "SHOT n" on the left, the zoom on the right. */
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

static void cam_help(void)
{
    if (!lcd_ok) return;
    MBWB_LCD_fillRect(0, LCD_BOTTOM_Y, LCD_W, LCD_PANEL_H, LCD_BG);
    lcd_box(0, LCD_BOTTOM_Y + 2,  LCD_W, 18, "BTNC  capture + classify", LCD_TEXT, 1U);
    lcd_box(0, LCD_BOTTOM_Y + 20, LCD_W, 18, cam_tp ? "(no zoom with the test bars)"
                                                    : "BTNL / BTNR  zoom out / in", LCD_TEXT, 1U);
    lcd_box(0, LCD_BOTTOM_Y + 38, LCD_W, 18, "BTND  camera info on the console", LCD_DIM, 1U);
    lcd_box(0, LCD_BOTTOM_Y + 56, LCD_W, 18, "SW15 down: Wi-Fi images", LCD_DIM, 1U);
}

/* LCD clock and camera line timing for SW2 (the live view must be off). */
static void cam_apply_speed(void)
{
    cam_lcd_slow = (MBWB_BIO_getSwitches() & SW_LCD_SLOW) != 0U;
    if (lcd_ok) MBWB_LCD_setClockDivider(cam_lcd_slow ? CAM_LCD_CLKDIV_SLOW : CAM_LCD_CLKDIV);
    if (cam_tp) {
        MBWB_CAM_testPattern(true, CAM_TP_PCLKDIV, cam_lcd_slow ? CAM_TP_HBLANK_SLOW : CAM_TP_HBLANK,
                             CAM_TP_VBLANK);
    } else {
        if (cam_zoom > cam_max_zoom()) cam_zoom = cam_max_zoom();
        (void)MBWB_CAM_ov5640SetLineTime(cam_line_us());
        (void)MBWB_CAM_ov5640SetZoom(cam_zoom);
    }
}

/* Panels, then hand the image area of the LCD to the camera. */
static void cam_go_live(void)
{
    MBWB_CAM_liveStop();
    if (((MBWB_BIO_getSwitches() & SW_LCD_SLOW) != 0U) != cam_lcd_slow) cam_apply_speed();
    cam_top("CAMERA", "LIVE");
    cam_help();
    if (lcd_ok) {
        MBWB_CAM_liveStart((u32)LCD_IMG_X, (u32)LCD_IMG_Y);
    }
    MBWB_BIO_setLEDs((u16)((MBWB_BIO_getSwitches() & SW_MODES) | SW_CAMERA));
    cam_state = CAM_LIVE;
}

/* SW15 up: power up / set up the camera (or the test bars) and go live. */
static void cam_enter(void)
{
    xil_printf("\r\n=== camera mode (SW15 up) ===\r\n");
    if (!cam_periph_ok) {
        xil_printf("Camera      no camera peripheral (region 6) in this bitstream\r\n");
        if (lcd_ok) lcd_box(0, 304, LCD_W, 24, "No camera peripheral in this bitstream", LCD_BAD, 1U);
        cam_refused = true;
        return;
    }
    if (lcd_ok) {
        MBWB_LCD_fillScreen(LCD_BG);
        lcd_box(0, 200, LCD_W, 40, "Camera...", LCD_BUSY, 2U);
    }
    MBWB_ESPSPI_downscaleStart(false, false);
    MBWB_CAM_setDownscalerOwner(true);
    cam_lcd_slow = (MBWB_BIO_getSwitches() & SW_LCD_SLOW) != 0U;

    if (cam_sensor_ok) {
        (void)MBWB_CAM_ov5640Stream(true);
    } else {
        MBWB_CAM_Ov5640Config cfg;
        u16 id = 0U;
        MBWB_CAM_ov5640Defaults(&cfg);
        cfg.line_us = cam_line_us();
        if (cam_zoom > MBWB_CAM_ov5640MaxZoom(cfg.line_us)) cam_zoom = MBWB_CAM_ov5640MaxZoom(cfg.line_us);
        cfg.zoom   = cam_zoom;
        cfg.flip   = CAM_FLIP;
        cfg.mirror = CAM_MIRROR;
        MBWB_CAM_testPattern(false, CAM_TP_PCLKDIV, CAM_TP_HBLANK, CAM_TP_VBLANK);
        MBWB_CAM_ov5640PowerUp();
        if (MBWB_CAM_ov5640ReadId(&id) != XST_SUCCESS) {
            xil_printf("Camera      no OV5640 on the SCCB bus (chip ID 0x%04x): using the test bars\r\n",
                       (unsigned)id);
        } else {
            u32 t0 = stopwatch_now();
            int st = MBWB_CAM_ov5640Init(&cfg);
            Str a;
            s_reset(&a); s_ms10(&a, to_ms10(t0, stopwatch_now()));
            xil_printf("Camera      OV5640 (chip ID 0x%04x) set up in %s ms%s\r\n", (unsigned)id, a.buf,
                       (st == XST_SUCCESS) ? "" : " - some register writes were not acknowledged");
            if (MBWB_CAM_detectPolarity() == XST_SUCCESS) {
                xil_printf("Camera      320x320 frames arriving (HREF %s, VSYNC %s edge)\r\n",
                           (MBWB_CAM_getCtrl() & MBWB_CAM_CTRL_HREF_POL_MASK) ? "active low" : "active high",
                           (MBWB_CAM_getCtrl() & MBWB_CAM_CTRL_VSYNC_POL_MASK) ? "falling" : "rising");
                cam_sensor_ok = true;
            } else {
                xil_printf("Camera      no 320x320 frames from the OV5640: using the test bars\r\n");
                cam_print_info();
                (void)MBWB_CAM_ov5640Stream(false);
            }
        }
    }
    cam_tp = !cam_sensor_ok;
    cam_apply_speed();
    sseg_blank(MBWB_SSEG_HI);
    sseg_blank(MBWB_SSEG_LO);
    cam_go_live();
    cam_t_info = xTaskGetTickCount() + pdMS_TO_TICKS(1000U);
    xil_printf("Camera      live: BTNC capture, BTNL/BTNR zoom, BTND info, SW15 down for Wi-Fi images\r\n");
}

/* SW15 down: give the LCD and the downscaler back to the Wi-Fi image path. */
static void cam_leave(void)
{
    MBWB_CAM_captureCancel();
    MBWB_CAM_liveStop();
    MBWB_ESPSPI_downscaleStart(false, false);
    MBWB_CAM_setDownscalerOwner(false);
    if (cam_sensor_ok) (void)MBWB_CAM_ov5640Stream(false);      /* software standby */
    MBWB_CAM_testPattern(false, CAM_TP_PCLKDIV, CAM_TP_HBLANK, CAM_TP_VBLANK);
    if (lcd_ok) MBWB_LCD_setClockDivider(mode.lcd_fast ? LCD_CLKDIV : LCD_CLKDIV_SLOW);
    cam_state = CAM_OFF;
    MBWB_BIO_setLEDs(MBWB_BIO_getSwitches() & SW_MODES);
    lcd_waiting();
    sseg_ready();
    xil_printf("=== Wi-Fi image mode (SW15 down) ===\r\n");
}

static void cam_zoom_step(int dir)
{
    if (cam_tp) {
        xil_printf("[camera] test bars: no zoom\r\n");
        return;
    }
    u32 z = cam_zoom;
    if (dir < 0 && z > 0U) z--;
    if (dir > 0 && z < cam_max_zoom()) z++;
    if (z == cam_zoom) return;
    cam_zoom = z;
    MBWB_CAM_liveStop();
    (void)MBWB_CAM_ov5640SetZoom(cam_zoom);
    xil_printf("[camera] zoom %lu: %lu sensor pixels square\r\n", (unsigned long)cam_zoom,
               (unsigned long)MBWB_CAM_ov5640ZoomSide(cam_zoom));
    cam_go_live();
}

/*
 * BTNC: capture the next whole frame to the LCD (frozen there) and the CNN
 * downscaler, start the CNN the moment the frame is in, show the result.
 */
static void cam_capture(void)
{
    const u32 index = ++cam_shots;
    const u16 sw = MBWB_BIO_getSwitches();
    u32 status = 0U, ds_words = 0U;
    Str s;

    cam_shot = true;
    mode.sw       = sw & SW_MODES;
    mode.soft_cnn = (sw & SW_SOFT_CNN) != 0U;
    mode.caches   = (sw & SW_NO_CACHE) == 0U;
    if (mode.caches && !caches_on) caches_enable();
    else if (!mode.caches && caches_on) caches_disable();
    MBWB_BIO_setLEDs((u16)(mode.sw | SW_CAMERA));
    xil_printf("[shot %lu] capture (%s CNN, zoom %lu%s)...\r\n", (unsigned long)index,
               mode.soft_cnn ? "software" : "hardware", (unsigned long)cam_zoom, cam_tp ? ", test bars" : "");

    /* The CNN input comes from the downscaler, fed by the camera (DS_OWN). */
    if (cnn_ok) MBWB_CNN_Write(CNN_COMMAND, 2U);            /* ABORT: clear a partial load */
    MBWB_ESPSPI_downscaleStart(cnn_ok, false);             /* restart at row 0, RGB565 */

    stopwatch_init();
    const u32 t_start = stopwatch_now();
    MBWB_CAM_capture(MBWB_CAM_CAPTURE_LCD_MASK | (cnn_ok ? MBWB_CAM_CAPTURE_DS_MASK : 0U));
    bool ok = MBWB_CAM_waitCapture(CAM_CAPTURE_MS, &status) == XST_SUCCESS;
    const u32 t_rx = stopwatch_now();
    if (cnn_ok) {
        /* The downscaler's last words leave its pipeline a few clocks after the
         * camera's last pixel (which ends the capture): give it a moment. */
        for (int i = 0; i < 100; i++) {
            ds_words = MBWB_ESPSPI_getDownscaleCount();
            if (!ok || ds_words >= CNN_INPUT_BYTES / 4U) break;
        }
        if (ok && ds_words != CNN_INPUT_BYTES / 4U) ok = false;
    }
    MBWB_ESPSPI_downscaleStart(false, false);

    /* ---- START the CNN at once ---- */
    const bool classify = ok && cnn_ok;
    u32 t_cnn = t_rx;
    if (classify) {
        MBWB_CNN_Write(CNN_IRQ_STATUS, 3U);
        (void)ulTaskNotifyTake(pdTRUE, 0);
        irq_causes = 0U;
        MBWB_CNN_Write(CNN_IRQ_ENABLE, 3U);
        t_cnn = stopwatch_now();
        MBWB_CNN_Write(CNN_COMMAND, 1U);                    /* START */
    }

    /* ---- while the CNN runs: the LCD finishes the frozen frame, then the panels ---- */
    const u32 t_ov0 = stopwatch_now();
    MBWB_CAM_captureCancel();
    MBWB_CAM_liveStop();            /* live is already off after an LCD capture; waits for the LCD */
    s_reset(&s); s_uint(&s, index);
    cam_top("SHOT", s.buf);
    lcd_bottom_state(classify ? "CNN..." : "FAILED", classify ? LCD_BUSY : LCD_BAD);
    const u32 t_ov1 = stopwatch_now();
    s_reset(&s); s_ms10(&s, to_ms10(t_start, t_rx));
    xil_printf("[shot %lu] frame captured in %s ms (waits for the next frame start)%s\r\n",
               (unsigned long)index, s.buf, ok ? "" : " - FAILED");
    if (!ok) {
        xil_printf("[shot %lu] status 0x%06lx%s%s%s%s, %lu CNN input words\r\n", (unsigned long)index,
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
        cnn_result(index, 0xFFU, t_start, t_rx, t_cnn, t_ov0, t_ov1, t_ov2, "LCD panels");
    }
    cam_shot = false;
    cam_t_result = xTaskGetTickCount();
    cam_state = CAM_RESULT;
}

/* One step of camera mode: buttons, result hold, console report. */
static void cam_step(void)
{
    const u8 p = buttons_pressed();

    if (cam_t_info != 0U && (s32)(xTaskGetTickCount() - cam_t_info) >= 0) {
        cam_t_info = 0U;
        cam_print_info();
    }
    if (cam_state == CAM_LIVE) {
        if (p & BTN_C)      cam_capture();
        else if (p & BTN_L) cam_zoom_step(-1);
        else if (p & BTN_R) cam_zoom_step(+1);
        else if (p & BTN_D) cam_print_info();
        else if (((MBWB_BIO_getSwitches() & SW_LCD_SLOW) != 0U) != cam_lcd_slow) {
            MBWB_CAM_liveStop();
            cam_apply_speed();
            xil_printf("[camera] LCD %s MHz, %lu us camera lines\r\n", cam_lcd_slow ? "25" : "50",
                       (unsigned long)cam_line_us());
            cam_go_live();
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

/* ---------------- main task ---------------- */

static void image_task(void *unused)
{
    u32 mailbox;
    u8  text[64];

    (void)unused;
    image_task_handle = xTaskGetCurrentTaskHandle();
    xil_printf("\r\n=== ESP32 Wi-Fi images + OV5640 camera -> LCD + CNN (hardware or software) ===\r\n");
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
    (void)MBWB_BIO_initialize(MBWB_BIO_BASEADDR);

    lcd_ok = (MBWB_LCD_initialize(MBWB_LCD_BASEADDR) == XST_SUCCESS);
    xil_printf("LCD         %s\r\n", lcd_ok ? "ok" : "not found - console only");
    if (lcd_ok) {
        MBWB_LCD_setRotation(LCD_ROTATION);
        MBWB_LCD_setClockDivider(LCD_CLKDIV);
    }
    lcd_waiting();

    cnn_ok = cnn_init();
    if (!cnn_ok && lcd_ok) lcd_box(0, 280, LCD_W, 24, "CNN not found - display only", LCD_BAD, 1U);

    if (MBWB_ESPSPI_initialize(MBWB_ESPSPI_BASEADDR) != XST_SUCCESS) {
        xil_printf("ESP32 link  not found - check the bitstream\r\n");
        if (lcd_ok) lcd_box(0, 304, LCD_W, 24, "ESP32 link not found", LCD_BAD, 1U);
        vTaskSuspend(NULL);
    }
    MBWB_ESPSPI_flushRx();
    MBWB_ESPSPI_flushTx();
    MBWB_ESPSPI_clearErrors(MBWB_ESPSPI_ERR_ALL);
    MBWB_ESPSPI_setAttentionAuto(true);         /* polled mode: no link interrupt */
    stopwatch_init();
    jpeg_ok = MBWB_ESPSPI_jpegAvailable();
    MBWB_ESPSPI_jpegStop();
    if (jpeg_ok) caps |= STATUS_JPEG;
    xil_printf("JPEG        %s\r\n", jpeg_ok ? "hardware decoder present" : "no decoder in this bitstream");
    if (lcd_ok) lcd_box(0, 256, LCD_W, 24, "Software CNN self-test...", LCD_BUSY, 1U);
    sw_cnn_selftest();
    if (lcd_ok) MBWB_LCD_fillRect(0, 256, LCD_W, 24, LCD_BG);
    MBWB_ESPSPI_setUserStatus(STATUS_READY | caps);
    (void)MBWB_SSEG_initialize(MBWB_SSEG_BASEADDR);
    sseg_ready();

    /* Camera peripheral: camera held in reset, XCLK off until camera mode. */
    cam_periph_ok = MBWB_CAM_initialize(MBWB_CAM_BASEADDR) == XST_SUCCESS;
    xil_printf("Camera      %s\r\n", cam_periph_ok ? "peripheral ok (SW15 up: camera mode)"
                                                   : "no camera peripheral in this bitstream");
    reply("FPGA image app ready\r\n");
    xil_printf("ESP32 link  ready - type /img all in the ESP32 serial monitor\r\n");

    for (;;) {
        /* SW15: camera mode or Wi-Fi images (checked between images) */
        const bool cam_wanted = (MBWB_BIO_getSwitches() & SW_CAMERA) != 0U;
        if (cam_wanted && cam_state == CAM_OFF && !cam_refused) cam_enter();
        else if (!cam_wanted && cam_state != CAM_OFF) cam_leave();
        if (!cam_wanted) cam_refused = false;
        if (cam_state != CAM_OFF) cam_step();

        if (MBWB_ESPSPI_getMailbox(&mailbox)) {
            if (MBOX_CMD(mailbox) == MBOX_IMAGE && cam_state != CAM_OFF) {
                xil_printf("[mailbox] 0x%08x image refused: camera mode (SW15 up)\r\n", (unsigned)mailbox);
                reply("IMAGE error camera mode\r\n");
                continue;
            }
            if (MBOX_CMD(mailbox) == MBOX_IMAGE) {
                /* Low mailbox byte = pixel depth.  The original sender leaves
                 * it 0 (RGB565); unsupported values start no receive. */
                u32 depth = mailbox & 0xFFU;
                if (depth == MBOX_FMT_JPEG) {
                    if (!jpeg_ok) {
                        xil_printf("[mailbox] 0x%08x JPEG, but no decoder in this bitstream\r\n",
                                   (unsigned)mailbox);
                        reply("IMAGE error no JPEG decoder\r\n");
                        continue;
                    }
                    receive_jpeg((mailbox >> 16) & 0xFFU, (mailbox >> 8) & 0xFFU);
                    continue;
                }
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
    caches_on = true;
}

/* SW6 up: both caches off (the D-cache is flushed first). */
static void caches_disable(void)
{
#if defined(XPAR_MICROBLAZE_USE_DCACHE) && (XPAR_MICROBLAZE_USE_DCACHE != 0)
    Xil_DCacheDisable();
#endif
#if defined(XPAR_MICROBLAZE_USE_ICACHE) && (XPAR_MICROBLAZE_USE_ICACHE != 0)
    Xil_ICacheDisable();
#endif
    caches_on = false;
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
