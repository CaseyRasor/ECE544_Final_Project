/**
 * @file    final_application.c
 * @brief   The final application: everything in one program.
 *            SW15 down  Wi-Fi: photos and live browser video from the ESP32
 *                       web uploader (local page or the cloud relay), shown on
 *                       the LCD and classified by the CNN
 *            SW15 up    the OV5640 camera on Pmods JA/JB (wb_camera): live view
 *                       with continuous classification, BTNC capture, zoom
 *          It is test_mbwb_camera_freertos.c (camera_app) plus the browser
 *          video path of test_mbwb_esp_image_freertos.c (ddr2_test).
 *
 * @date    06-Dec-2026
 *
 * BROWSER VIDEO (SW15 down; mailbox label LL = 0xFF):
 *   JPEG frames (DD = 0x4A) go through the link's hardware JPEG decoder,
 *   raw RGB565 frames (DD = 0x80) carry a CRC-32 trailer checked by the link's
 *   hardware CRC.  Either way the hardware downscaler loads the CNN input as
 *   the frame arrives, the hardware CNN classifies it (0.8 ms), and the frame
 *   goes to the display task through a two-buffer queue, so the next frame is
 *   received while this one is drawn.  The app answers TIMING, CLASS and IMAGE
 *   before the LCD is done; USER[15:8] counts frames finished on the LCD.
 *   Video always uses the hardware JPEG decoder and CNN (SW0 and SW2 apply to
 *   photos and camera shots only); SW13 sets its LCD clock.  User status bits:
 *   STATUS_VIDEO, STATUS_PIPELINE and STATUS_JPEG_VIDEO advertise video in
 *   Wi-Fi mode only, so in camera mode the ESP32 refuses video at once.
 *
 * DEMO SWITCHES (2026-12-06; up = the slow version, or the option on):
 *   SW0   software CNN on the MicroBlaze instead of the hardware CNN
 *         (Wi-Fi images; in camera mode the BTNC shot)
 *   SW1   single-line SPI from the ESP32 instead of quad (Wi-Fi mode)
 *   SW2   software JPEG decoder (sw_jpeg.c) instead of the link's hardware
 *         decoder, for JPEG uploads (the browser's "JPEG compression" box);
 *         the CNN input is then downscaled in software too
 *   SW3   MicroBlaze caches off (both modes: very slow)
 *   SW4   camera mode: "what the CNN sees" - the 128x128 CNN input and the
 *         four scores as bars instead of the camera picture (cv_render())
 *   SW5   camera mode: website stream as raw frames that the ESP32 compresses,
 *         instead of JPEGs from the FPGA's hardware encoder (wb_camera v1.1;
 *         with an older bitstream the stream is always raw)
 *   SW13  LCD SPI clock 25 MHz instead of 50 (both modes; in camera mode
 *         ~13 fps instead of ~25: 232 us camera lines)
 *   SW14  camera mode: no camera stream to the website (RGB LEDs off)
 *   SW15  camera mode instead of Wi-Fi images and browser video
 *   Every other speed-up is always on: frame buffer, FIFO read as words,
 *   hardware CRC-32 and downscale in the SPI link, hardware camera -> LCD
 *   live view.  JPEG vs raw upload is the browser's "JPEG compression" box.
 *   LEDs 0-5, 13 and 14 show the switches, LED15 camera mode.
 *   7-segment display in camera mode: left the live view's fps, right the
 *   number of website viewers ("0FF" with SW14 up; "--" if the ESP32
 *   firmware does not send the count).
 *   Board test (scripts/board_test): console commands that set the
 *   switches, press buttons and report the state, see test_command().
 *
 * CAMERA MODE (what this copy adds):  SW15 up.
 *   Live view   the camera's 320x320 RGB565 frames go straight from wb_camera
 *               into the LCD's FIFO (no CPU per pixel), ~25 fps (50 MHz SPI).
 *   Live CNN    while live, the hardware CNN classifies the frames
 *               continuously (each frame also goes to the downscaler; the CNN
 *               takes 0.8 ms) and the bottom band shows the class, or "No
 *               animal detected" when all four scores are below
 *               CAM_NO_ANIMAL_SCORE.  See cls_band().
 *   BTNC        freeze: the next whole frame goes to the LCD (where it stays
 *               frozen) and, at the same time, to the CNN downscaler, so the
 *               CNN classifies exactly the picture on the screen.  The CNN
 *               starts the moment the frame is in; the result is shown as for
 *               a Wi-Fi image ("Classified as ...", times, scores).  SW0 up
 *               uses the software CNN, as in Wi-Fi mode.
 *   BTNU        back to the live view (also after CAM_HOLD_MS, or on BTNC,
 *               which goes live and captures again at once).
 *   BTNL/BTNR   zoom out / in: the square of the sensor that is scaled to
 *               320x320 (1920 .. 320 sensor pixels, 320 = 1:1, MBWB_CAM_ov5640SetZoom).
 *   BTND        camera measurements on the console (PCLK, frame and line
 *               times, frames sent to / cut / skipped by the LCD).
 *   fps         on the left 7-segment digits; BTND prints the breakdown.
 *   SW13        LCD clock: down 50 MHz with 116 us camera lines (~25 fps),
 *               up 25 MHz with 232 us lines (~13 fps); every zoom level
 *               works with both.  wb_lcd v1.4 has no faster rate (above
 *               50 MHz the panel went white).
 *   SW4         what the CNN sees, see cv_render().
 *   SW14        website stream off; down: anyone may watch, RGB LEDs green
 *               (red while watched), viewer count on the right digits.
 *   (The CPU live path, cam_preview + video_display, is still in the code
 *   but no switch selects it: CAM_CPU_VIEW.)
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
 *   SW3 (caches off) applies to the software CNN too (very slow).
 *   Sources: this file + sw_cnn.c + sw_cnn_model.c + sw_jpeg.c (+ the drivers).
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
 * JPEG images (DD = 0x4A): the stream is "JPEG", followed by its 32-bit
 * little-endian length and the JPEG bytes. The hardware decoder supplies
 * the display image and CNN input in one transfer.
 */
/* SPDX-License-Identifier: MIT */

#include <string.h>
#include "FreeRTOS.h"
#include "MBWB_BIO.h"
#include "task.h"
#include "video_display.h"
#include "MBWB_CAM.h"
#include "MBWB_CNN.h"
#include "sw_cnn.h"
#include "sw_jpeg.h"
#include "MBWB_ESPSPI.h"
#include "MBWB_HW.h"
#include "MBWB_LCD.h"
#include "MBWB_SSEG.h"
#include "sleep.h"
#include "xil_cache.h"
#include "xil_io.h"
#include "xil_printf.h"
#include "xparameters.h"
#include "xstatus.h"

/*
 * Map of this file (in order):
 *   configuration and constants ........ timing, LCD layout, switch bits,
 *                                        ESP32 link status / mailbox codes
 *   global state ....................... frame buffers, demo mode, CRC tables
 *   small helpers ...................... string building, stopwatch, CRC-32
 *   LCD and 7-segment drawing .......... result bands, timing digits
 *   link helpers ....................... exact-length reads from the SPI link
 *   camera stream to the ESP32 ......... raw / JPEG frames for website viewers
 *   image receive paths ................ RGB565 / RGB888 / JPEG, hardware or
 *                                        software decode and downscale
 *   CNN ................................ hardware run + optional software CNN
 *   browser video ...................... pipelined receive / classify / draw
 *   camera mode ........................ live view, live CNN, capture, zoom
 *   board-test console ................. "@sw", "@btn", "@state" commands
 *   tasks and main() ................... FreeRTOS setup, interrupt wiring
 */

/* ---------------- configuration ---------------- */

#define IMAGE_HOLD_MS       3000U       /* how long each result stays up */
#define IMAGE_TIMEOUT_MS    2000U       /* give up if no data arrives for this long */
#define CNN_TIMEOUT_MS      3000U       /* give up on the hardware CNN after this */

#define IMG_W               320U        /* every uploaded / camera image is 320x320 */
#define IMG_H               320U
#define IMG_ROW_BYTES       (IMG_W * 3U)                    /* maximum: RGB888 */
#define CNN_W               CNN_INPUT_WIDTH                 /* 128 */
#define AREA_GROUP          5U          /* 320 -> 128: each CNN pixel averages 2.5 x 2.5 image pixels;
                                         * the software downscaler works in groups of 5 */

/* Portrait: the landscape-flipped picture the other apps use, turned 90
 * degrees clockwise (each rotation step turns it 90 degrees clockwise).  If
 * the screen is upside down, use MBWB_LCD_ROTATION_PORTRAIT_FLIPPED. */
#define LCD_ROTATION        MBWB_LCD_ROTATION_PORTRAIT_FLIPPED	/* LCD on JC, mounted turned 180 (2026-12-04) */
/* LCD SPI clock = 100 MHz / (2 * (DIV + 1)): 1 = 25 MHz, 2 = 16.7 MHz, 3 = 12.5 MHz
 * (driver default).  A 320x320 image is 1.64 Mbit, so the LCD alone needs
 * 131 ms at 12.5 MHz but 66 ms at 25 MHz.  The ST7796S datasheet asks for
 * <= 15 MHz writes, but most modules run faster; if the picture shows
 * speckles or wrong colours, use 2 (or 3). */
#define LCD_CLKDIV          0U          /* 50 MHz (wb_lcd v1.4's fastest) */
#define LCD_CLKDIV_SLOW     1U          /* SW13 up: 25 MHz */

/* Demo switches (see the header comment): up = that speed-up off. */
#define SW_SOFT_CNN         0x0001U     /* SW0 up: classify with the software CNN */
#define SW_SINGLE           0x0002U     /* SW1 up: single-line SPI from the ESP32, not quad */
#define SW_SOFT_JPEG        0x0004U     /* SW2 up: JPEG decoded in software, not hardware */
#define SW_NO_CACHE         0x0008U     /* SW3 up: caches off */
#define SW_CNN_VIEW         0x0010U     /* SW4 up: camera mode shows what the CNN sees */
#define SW_RAW_STREAM       0x0020U     /* SW5 up: raw website stream (the ESP32 encodes) */
#define SW_LCD_SLOW         0x2000U     /* SW13 up: LCD at 25 MHz, not 50 */
#define SW_NO_STREAM        0x4000U     /* SW14 up: no camera stream to the website */
#define SW_MODES            0x603FU     /* the switches the LEDs show */
#define SW_CAMERA           0x8000U     /* SW15 up: camera mode */
#define CAM_CPU_VIEW        false       /* live view through the CPU (no switch any more) */

/* Camera mode */
#define CAM_HOLD_MS         5000U       /* result on screen, then back to live */
#define CAM_CAPTURE_MS      300U        /* a capture waits <= 1 frame, then takes 1 */
/* Live classification: the network has no "nothing" class, so "No animal
 * detected" means even the best of the four int8 scores is below this.
 * (The scores are often all negative for a real animal too, e.g. best -19:
 * watch them on the LCD / BTND with an empty scene and tune.) */
#define CAM_NO_ANIMAL_SCORE (-30)
#define CAM_CLS_DRAW_MS     500U        /* redraw changed scores at most this often */
#define CAM_ZOOM_DEFAULT    1U          /* 1536 sensor pixels square */
#define CAM_FLIP            true        /* image orientation (0x3820/0x3821) */
#define CAM_MIRROR          false
/* LCD SPI clock and camera line period: 50 MHz SCLK (32.8 ms per frame,
 * the fastest wb_lcd v1.4 has; 66.7 MHz and up turned the panel white) and
 * 116 us camera lines: ~25 fps. */
#define CAM_LCD_CLKDIV      MBWB_LCD_CLKDIV_50MHZ
#define CAM_LINE_US         116U
#define CAM_LCD_CLKDIV_SLOW 1U          /* SW13 up: 25 MHz (65.6 ms per frame) */
#define CAM_LINE_US_SLOW    232U        /* ... with 232 us camera lines */
/* Built-in test bars: PCLK 12.5 MHz, 640 data + hblank PCLKs per line */
#define CAM_TP_PCLKDIV      3U
#define CAM_TP_HBLANK       760U        /* 112 us lines: 27 fps */
#define CAM_TP_HBLANK_SLOW  2260U       /* 232 us lines: 13 fps (SW13 up) */
#define CAM_TP_VBLANK       8U

/* Pushbuttons (MBWB_BIO_getButtons: {BTNC, BTNU, BTND, BTNL, BTNR}) */
#define BTN_R               0x01U
#define BTN_L               0x02U
#define BTN_D               0x04U
#define BTN_U               0x08U
#define BTN_C               0x10U
#define BTN_LOCKOUT_MS      200U        /* ignore bounces after a press */

/* Board test hooks (see test_command()): switches and buttons from the
 * console instead of the board. */
static bool test_sw_on;                 /* "@sw XXXX" given: switches read test_sw */
static u16  test_sw;
static u8   test_btn;                   /* "@btn": pressed for one read */
static u16  switches(void) { return test_sw_on ? test_sw : MBWB_BIO_getSwitches(); }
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
#define MBOX_TXTEST         0x03U           /* 0x03NNNNNN: send N test bytes to the ESP32 */
#define MBOX_STREAM         0x04U           /* 0x04......: website viewers: camera frames for 2 s */
#define MBOX_STREAM_COUNT   0x00800000U     /* 0x0480NNNN: ... and there are NNNN viewers (0: stop) */
#define MBOX_STREAM_QUALITY(w) (((w) >> 16) & 0x7FU)  /* 0x048QNNNN: Q = JPEG quality 1-100 (0: keep) */
#define STATUS_JPEG_VIDEO   0x0002U         /* JPEG frames may carry the video label */
#define STATUS_VIDEO        0x0040U         /* RGB565 with the live-video label */
#define STATUS_PIPELINE     0x0080U         /* video CRC trailer and LCD counter */
#define VIDEO_LABEL         0xFFU
#define VIDEO_DEPTH         0x80U           /* RGB565 with CRC trailer */
#define VIDEO_CRC_RESIDUE   0x2144DF1CU     /* CRC-32 of data + its little-endian CRC */
/* Status word between images: Wi-Fi mode advertises video, camera mode not. */
#define STATUS_IDLE         (STATUS_READY | caps | STATUS_VIDEO | STATUS_PIPELINE)
#define STATUS_CAMERA       (STATUS_READY | caps)
#define CAM_JOB             0xFFU           /* DisplayFrame.cls of a camera preview frame */
/* Camera mode with SW14 down: frames may be streamed to the website.  Bit 8
 * is the LCD counter's while STATUS_PIPELINE is set, so only without it. */
#define STATUS_CAM_STREAM   0x0100U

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
/* RGB565 frames in DDR2: one on the LCD, one being received, two waiting
 * their turn (browser video is paced, see video_pace()) */
#define DISPLAY_FRAMES      4U
#define DISPLAY_WAITING     2U
static u16 frames[DISPLAY_FRAMES][IMG_W * IMG_H] __attribute__((aligned(4)));
static u16 *frame = frames[0];      /* the frame being received (photos: frames[0]) */
static VideoDisplay video_display;
static bool video_layout;           /* the LCD shows the video panels */
static u8   displayed_count;        /* video frames finished on the LCD (USER[15:8]) */
static u16  link_status;            /* user status word without the counter */

/* Demo modes, read from the switches at the start of each image. */
typedef struct {
    u16  sw;
    bool buffered, lcd_fast, fifo_words, crc4, down_fast, caches;
    bool quad, hw_crc, hw_down, soft_cnn, soft_jpeg;
} Mode;
static Mode mode = { 0U, true, true, true, true, true, true, true, true, true, false, false };
static bool caches_on;                                   /* set by caches_enable() */
static void caches_enable(void);
static bool scheduler_running;          /* image_task() started: a cache change patches the other tasks */
static void caches_disable(void);
static void test_console_step(void);
/* A result stays on screen IMAGE_HOLD_MS; the board-test console is still
 * read meanwhile (its UART FIFO holds only 16 characters). */
static void image_hold(void)
{
    for (u32 t = 0; t < IMAGE_HOLD_MS; t += 10U) {
        vTaskDelay(pdMS_TO_TICKS(10U));
        test_console_step();
    }
}
static u8   exp5[32], exp6[64];                          /* 5/6-bit -> 8-bit */
static u16  acc_r[CNN_W], acc_g[CNN_W], acc_b[CNN_W];   /* weighted sums, <= 6375 */
static u8   cnn_img[CNN_INPUT_BYTES];                    /* 128 x 128 x RGB888 */

/* ---------------- small string helpers (avoid pulling in snprintf) ---------------- */

/*
 * A fixed 64-byte string builder.  Each s_*() appends to the buffer and keeps
 * it NUL-terminated; text that does not fit is silently cut off.  Used to
 * format LCD labels and ESP32 replies without the code size and stack of
 * the C library's printf family.
 */
typedef struct { char buf[64]; u32 n; } Str;

static void s_reset(Str *s) { s->n = 0; s->buf[0] = '\0'; }
static void s_str(Str *s, const char *t)
{
    while (*t && s->n < sizeof(s->buf) - 1) s->buf[s->n++] = *t++;
    s->buf[s->n] = '\0';
}
/* Unsigned decimal: digits are produced in reverse, then copied in order. */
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
/* Eight lowercase hex digits, most significant first (for CRC values). */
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

/* Current stopwatch count (100 MHz ticks). */
static inline u32 stopwatch_now(void) { return Xil_In32(SW_BASE + TMR_TCR1); }

/* Elapsed counts -> tenths of a millisecond (wrap-safe for < 42 s). */
/* (Rounded: half a tenth is added before dividing by counts per tenth.) */
static u32 to_ms10(u32 from, u32 to)
{
    return (to - from + (SW_HZ / 20000U)) / (SW_HZ / 10000U);
}

/* ---------------- CRC-32 (zlib), same as fpga_crc32() on the ESP32 ---------------- */

/* CRC-32 tables (slice-by-4) and the RGB565 channel expansion tables. */
/*
 * crc_tab[0] is the classic byte-at-a-time table for the reflected zlib
 * polynomial 0xEDB88320.  crc_tab[t] is the effect of a byte followed by t
 * zero bytes, which lets crc_update_words() fold four bytes per step.
 * exp5 / exp6 widen 5- and 6-bit RGB565 channels to 8 bits by repeating
 * the top bits into the bottom (so 31 -> 255 and 0 -> 0 exactly).
 */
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
/* Text centred in a box.  Text too wide for the box is drawn smaller (down
 * to scale 1) and then cut to the characters that fit, so it never runs
 * off the box (or the screen). */
static void lcd_box(s32 x, s32 y, s32 w, s32 h, const char *text, u16 fg, u32 scale)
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

/* Idle screen shown in Wi-Fi mode while no image is being processed. */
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
/* Three columns: verdict | receive (or capture) and CNN times | the four
 * class scores. */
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

/* One bank: all four digits off. */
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
/* got_total accumulates the bytes received (for the IMAGE reply even after
 * a timeout).  Time spent copying and time spent waiting are charged to
 * rx_t.fifo and rx_t.wait for the console's timing breakdown. */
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

/* ---------------- camera stream to the ESP32 (website viewers) ----------------
 *
 * While the ESP32 sends MBOX_STREAM (every ~0.5 s, while someone watches the
 * website), camera mode copies frames into two DDR buffers alongside the
 * live classification (cls_step -> stream_capture) and sends them, one at a
 * time, through the TX FIFO:  "CAMFRAME <seq> 204800 <class>\r\n" and then
 * the 320x320 RGB565 pixels, high byte first, row by row.  stream_pump()
 * moves what fits into the FIFO and never waits; reply() first finishes a
 * frame in progress, so no text lands inside one.
 *
 * With the hardware JPEG encoder (SW5 down, wb_camera v1.1) the camera's
 * frames are encoded continuously instead, and jpeg_drain() collects each
 * one in a stream buffer behind the header: "CAMJPEG <seq> <bytes> <class>
 * <quality>\r\n" and the JPEG file.  The CNN keeps classifying through
 * cls_step's own captures.
 */
#define STREAM_BYTES        (IMG_W * IMG_H * 2U)        /* one raw RGB565 frame */
#define STREAM_KEEP_MS      2000U       /* keep streaming this long after the last MBOX_STREAM */
#define STREAM_QUALITY      70U         /* hardware JPEG quality until the ESP32 sends one */
static u32  stream_buf[2][IMG_W * IMG_H / 2U] __attribute__((aligned(4)));
static bool stream_full[2];             /* captured, not sent yet */
static u32  stream_seq_of[2];
static int  stream_cls_of[2];
static u32  stream_len_of[2];           /* bytes to send */
static u32  stream_off_of[2];           /* ... from this byte of the buffer */
static bool stream_jpeg_of[2];          /* a JPEG file (else raw RGB565) */
static u32  stream_q_of[2];             /* ... and its JPEG quality */
/* JPEG quality for the stream: the website's slider, through the ESP32's
 * keep-alive (MBOX_STREAM_QUALITY).  A change reloads the encoder's tables. */
static u32  stream_quality = STREAM_QUALITY;
static u32  stream_seq;
static int  stx_buf = -1;               /* the buffer being sent, or -1 */
static char stx_head[128];

/* What the LCD shows around the picture (defined below): a JPEG frame's
 * header carries it so the website can draw the same bands. */
static s32  cls_scores[4];
static int  cls_verdict;
static u32  cls_cnn10, cls_rate10;
static u32  cam_zoom;
static bool cam_tp, cv_on, cam_cpu_view;
static u32  cam_max_zoom(void);
static u32  stx_head_len, stx_head_sent, stx_sent, stx_last;
static u32  stream_sent, stream_aborts, stream_cap_bad;

/*
 * If no frame is being sent, pick the oldest full stream buffer (lowest
 * sequence number), build its text header in stx_head and make it current.
 * The header is sent first, then the frame bytes, by stream_pump_once().
 */
static void stream_start_next(void)
{
    int b = -1;
    for (int i = 0; i < 2; i++)
        if (stream_full[i] && (b < 0 || stream_seq_of[i] < stream_seq_of[b])) b = i;
    if (b < 0) return;
    Str h;
    s_reset(&h);
    s_str(&h, stream_jpeg_of[b] ? "CAMJPEG " : "CAMFRAME "); s_uint(&h, stream_seq_of[b]);
    s_str(&h, " "); s_uint(&h, stream_len_of[b]);
    s_str(&h, " "); s_str(&h, stream_cls_of[b] >= 0 ? class_names[stream_cls_of[b]] : "none");
    Str e;                                  /* Str holds 63 characters: two of them */
    s_reset(&e);
    if (stream_jpeg_of[b]) {
        /* ... <quality> then the LCD's bands: verdict (-2 classifying, -1 no
         * animal, 0..3), the four scores, zoom step and steps, CNN time and
         * results/s (x10), flags (1 CNN, 2 test bars, 4 CNN view, 8 CPU path) */
        s_str(&h, " "); s_uint(&h, stream_q_of[b]);
        s_str(&e, " "); s_int(&e, cls_verdict);
        for (u32 i = 0; i < 4U; i++) { s_str(&e, " "); s_int(&e, cls_scores[i]); }
        s_str(&e, " "); s_uint(&e, cam_zoom + 1U);
        s_str(&e, " "); s_uint(&e, cam_max_zoom() + 1U);
        s_str(&e, " "); s_uint(&e, cls_cnn10);
        s_str(&e, " "); s_uint(&e, cls_rate10);
        s_str(&e, " "); s_uint(&e, (cnn_ok ? 1U : 0U) | (cam_tp ? 2U : 0U) | (cv_on ? 4U : 0U) |
                                   (cam_cpu_view ? 8U : 0U));
    }
    s_str(&e, "\r\n");
    u32 n = 0U;
    for (u32 i = 0; h.buf[i] != 0 && n < sizeof(stx_head); i++) stx_head[n++] = h.buf[i];
    for (u32 i = 0; e.buf[i] != 0 && n < sizeof(stx_head); i++) stx_head[n++] = e.buf[i];
    stx_head_len = n;
    stx_head_sent = stx_sent = 0U;
    stx_last = stopwatch_now();
    stx_buf = b;
}

/* Move what fits of the current frame into the TX FIFO (never waits).  If
 * the ESP32 has read nothing for 2 s, the frame is dropped (and the FIFO
 * emptied) so replies are not held up. */
static void jpeg_drain(void);

/* One pass: collect finished encoder output, start a frame if none is in
 * flight, then push header bytes and frame bytes as space allows.  Returns
 * true if anything moved (the caller loops while it does). */
static bool stream_pump_once(void)
{
    jpeg_drain();
    if (stx_buf < 0) stream_start_next();
    if (stx_buf < 0) return false;
    u32 k = 0U;
    if (stx_head_sent < stx_head_len) {
        k = MBWB_ESPSPI_tryWrite((const u8 *)stx_head + stx_head_sent, stx_head_len - stx_head_sent);
        stx_head_sent += k;
    }
    if (stx_head_sent == stx_head_len) {
        const u32 m = MBWB_ESPSPI_tryWrite((const u8 *)stream_buf[stx_buf] + stream_off_of[stx_buf] + stx_sent,
                                           stream_len_of[stx_buf] - stx_sent);
        stx_sent += m;
        k += m;
    }
    if (stx_sent == stream_len_of[stx_buf]) {
        stream_full[stx_buf] = false;
        stx_buf = -1;
        stream_sent++;
        return true;
    }
    if (k != 0U) stx_last = stopwatch_now();
    else if (stopwatch_now() - stx_last > 2U * SW_HZ) {
        MBWB_ESPSPI_flushTx();
        stream_full[stx_buf] = false;
        stx_buf = -1;
        stream_aborts++;
    }
    return k != 0U;
}

/* The TX FIFO holds 1 KB, which the ESP32 reads in ~0.5 ms (2 MB/s).  Filled
 * once per main-loop pass (~5 ms), the stream got ~200 KB/s: 13 fps with
 * 15 KB frames.  So keep refilling while the ESP32 keeps reading, for up to
 * STREAM_PUMP_MS, and stop once it has read nothing for STREAM_IDLE_US. */
#define STREAM_PUMP_MS      4U
#define STREAM_IDLE_US      1000U

/* Called once per camera-loop pass: keep the TX FIFO topped up for at most
 * STREAM_PUMP_MS, returning early once the ESP32 stops reading. */
static void stream_pump(void)
{
    const u32 t0 = stopwatch_now();
    u32 moved_at = t0;
    for (;;) {
        const bool moved = stream_pump_once();
        if (stx_buf < 0) return;            /* nothing (more) to send */
        const u32 now = stopwatch_now();
        if (moved) moved_at = now;
        else if (now - moved_at > (SW_HZ / 1000000U) * STREAM_IDLE_US) return;
        if (now - t0 > (SW_HZ / 1000U) * STREAM_PUMP_MS) return;
    }
}

/* Send the rest of a frame in progress (before any other TX data). */
static void stream_finish(void)
{
    while (stx_buf >= 0) stream_pump();
}

/* ---- hardware JPEG encoder -> stream buffers ----
 * The encoder's scan words go straight into a free stream buffer at byte
 * JPG_OFF + the header (JPG_OFF makes that 4-byte aligned); the header from
 * MBWB_CAM_jpegSetup() goes in front and FF D9 behind once the frame's length
 * comes (JPG_LEN).  With no free buffer when a frame begins, or a frame the
 * encoder flags bad (zoom change, its FIFO overflowed because this loop was
 * away for > ~10 ms), the frame's words are read and dropped. */
#define JPG_OFF         3U
#define JPG_DATA_OFF    (JPG_OFF + MBWB_CAM_JPEG_HEADER_BYTES)
#define JPG_MAX_WORDS   ((STREAM_BYTES - JPG_DATA_OFF - 2U) / 4U)
static bool jpg_hw;                     /* this bitstream has the encoder */
static bool jpg_on;                     /* it encodes the camera for the stream */
static u8   jpg_header[MBWB_CAM_JPEG_HEADER_BYTES];
static u32  jpg_quality;                /* quality of jpg_header and the encoder's tables */
static int  jpg_buf = -1;               /* buffer of the frame being read (-1: dropping it) */
static u32  jpg_words;                  /* words of that frame read */
static u32  jpg_len;                    /* its JPG_LEN once known, else 0 */
static u32  jpg_frames, jpg_drops, jpg_bad, jpg_resyncs;
static void jpeg_stop(void);

/* The stream uses the hardware encoder if the bitstream has it and SW5 is down. */
static bool stream_hw_jpeg(void) { return jpg_hw && (switches() & SW_RAW_STREAM) == 0U; }
static int  stream_free_buffer(void);

/*
 * Move encoder output into stream buffers (never blocks).  Each pass reads
 * the words waiting; once the frame's length (JPG_LEN) is known, it reads
 * exactly the rest of that frame, then completes the file (header in front,
 * EOI behind) and marks the buffer full for stream_pump_once().  Bounded to
 * 64 passes so the camera loop is never held up for long.
 */
static void jpeg_drain(void)
{
    if (!jpg_on) return;
    /* A frame finished while the 4-entry length queue was full (this loop
     * away for > ~4 frames): its length is lost and every later frame would
     * be split in the wrong place.  Restart the encoder (jpeg_control()
     * starts it again on its next call) so the frames line up again. */
    if ((MBWB_CAM_jpegStatus() & MBWB_CAM_JPG_STATUS_LOVF_MASK) != 0U) {
        jpeg_stop();
        jpg_resyncs++;
        return;
    }
    u32 scratch[64];
    for (int pass = 0; pass < 64; pass++) {
        /* words counted before JPG_LEN is checked all belong to the current frame */
        u32 level = MBWB_CAM_jpegLevel();
        if (jpg_len == 0U && (MBWB_CAM_jpegStatus() & MBWB_CAM_JPG_STATUS_LEN_MASK) != 0U) {
            jpg_len = MBWB_CAM_jpegPopLen();
            level = MBWB_CAM_jpegLevel();
        }
        u32 want = level;
        if (jpg_len != 0U) {
            const u32 total = ((jpg_len & MBWB_CAM_JPG_LEN_BYTES_MASK) + 3U) / 4U;
            want = total - jpg_words;
            if (want > level) want = level;
        }
        if (want != 0U) {
            if (jpg_words == 0U) jpg_buf = stream_free_buffer();   /* a new frame */
            if (jpg_buf >= 0 && jpg_words + want <= JPG_MAX_WORDS) {
                u32 *dst = (u32 *)((u8 *)stream_buf[jpg_buf] + JPG_DATA_OFF) + jpg_words;
                jpg_words += MBWB_CAM_jpegRead(dst, want);
            } else {
                jpg_buf = -1;                                       /* no buffer, or too big */
                if (want > 64U) want = 64U;
                jpg_words += MBWB_CAM_jpegRead(scratch, want);
            }
        }
        if (jpg_len != 0U && jpg_words == ((jpg_len & MBWB_CAM_JPG_LEN_BYTES_MASK) + 3U) / 4U) {
            const u32 bytes = jpg_len & MBWB_CAM_JPG_LEN_BYTES_MASK;
            if ((jpg_len & MBWB_CAM_JPG_LEN_BAD_MASK) != 0U || bytes == 0U) {
                /* After an output FIFO overflow the length still counts the
                 * words the encoder dropped (jpeg_enc.sv), so this frame's
                 * last words were really the next frame's first ones: restart
                 * the encoder (jpeg_control() starts it again) to line up. */
                jpg_bad++;
                jpeg_stop();
                jpg_resyncs++;
                return;
            } else if (jpg_buf < 0) {
                jpg_drops++;
            } else {
                u8 *f = (u8 *)stream_buf[jpg_buf];
                for (u32 i = 0; i < MBWB_CAM_JPEG_HEADER_BYTES; i++) f[JPG_OFF + i] = jpg_header[i];
                f[JPG_DATA_OFF + bytes]      = 0xFFU;               /* EOI */
                f[JPG_DATA_OFF + bytes + 1U] = 0xD9U;
                stream_off_of[jpg_buf]  = JPG_OFF;
                stream_len_of[jpg_buf]  = MBWB_CAM_JPEG_HEADER_BYTES + bytes + 2U;
                stream_jpeg_of[jpg_buf] = true;
                stream_q_of[jpg_buf]    = jpg_quality;
                stream_cls_of[jpg_buf]  = cls_verdict;
                stream_seq_of[jpg_buf]  = ++stream_seq;
                stream_full[jpg_buf]    = true;
                jpg_frames++;
            }
            jpg_buf = -1;
            jpg_words = 0U;
            jpg_len = 0U;
            continue;
        }
        if (want == 0U) break;
    }
}

/* Encoder on while the stream is watched in hardware-JPEG mode. */
static void jpeg_stop(void)
{
    if (!jpg_on) return;
    MBWB_CAM_jpegStop();
    MBWB_CAM_jpegReset();
    jpg_on = false;
    jpg_buf = -1;                       /* a part-read frame: its buffer stays free */
    jpg_words = jpg_len = 0U;
}

/* Send a text reply to the ESP32.  Any camera frame being sent is finished
 * first, so the text can never land in the middle of a frame's bytes. */
static void reply(const char *text)
{
    stream_finish();
    MBWB_ESPSPI_writeString(text);
}

/*
 * FPGA -> ESP32 throughput test (mailbox 0x03NNNNNN): N bytes of a fixed
 * pattern (byte i = (i * 7) ^ (i >> 9)) from DDR through the 1 KB TX FIFO as
 * fast as the ESP32 reads them, then "TXTEST <sent> <ms*10>".  Gives up when
 * the ESP32 stops reading for 2 s.
 */
#define TX_TEST_MAX (320U * 320U * 3U)
static u8 tx_test_buf[TX_TEST_MAX] __attribute__((aligned(4)));

static void tx_test(u32 n)
{
    static bool filled;
    if (!filled) {
        for (u32 i = 0; i < TX_TEST_MAX; i++) tx_test_buf[i] = (u8)((i * 7U) ^ (i >> 9));
        filled = true;
    }
    if (n > TX_TEST_MAX) n = TX_TEST_MAX;
    stream_finish();
    (void)MBWB_ESPSPI_waitTxEmpty(200000U);     /* text queued before stays in front */
    u32 sent = 0U;
    const u32 t0 = stopwatch_now();
    u32 last = t0;
    while (sent < n) {
        const u32 k = MBWB_ESPSPI_tryWrite(tx_test_buf + sent, n - sent);
        sent += k;
        if (k != 0U) last = stopwatch_now();
        else if (stopwatch_now() - last > 2U * SW_HZ) break;
    }
    const u32 ms10 = to_ms10(t0, last);
    Str r;
    s_reset(&r);
    s_str(&r, "TXTEST "); s_uint(&r, sent); s_str(&r, " "); s_uint(&r, ms10); s_str(&r, "\r\n");
    reply(r.buf);
    s_reset(&r); s_ms10(&r, ms10);
    xil_printf("[txtest] %lu of %lu bytes to the ESP32 in %s ms (%lu KB/s)\r\n", (unsigned long)sent,
               (unsigned long)n, r.buf, (unsigned long)(ms10 ? (sent * 10U) / ms10 : 0U));
}

/* Reply "<tag> <index> <first> <second>\r\n" (e.g. the TIMING line). */
static void reply_timing(const char *tag, u32 index, u32 first, u32 second)
{
    Str r;
    s_reset(&r);
    s_str(&r, tag); s_str(&r, " "); s_uint(&r, index);
    s_str(&r, " "); s_uint(&r, first);
    s_str(&r, " "); s_uint(&r, second); s_str(&r, "\r\n");
    reply(r.buf);
}

/* The user status word: status in the low byte, the LCD counter above. */
/* (The ESP32 reads this word in every SPI transaction header.  A critical
 * section keeps link_status and the hardware register in step, because the
 * display task updates the counter part.) */
static void set_link_status(u16 status)
{
    taskENTER_CRITICAL();
    link_status = status;
    MBWB_ESPSPI_setUserStatus((status & STATUS_PIPELINE) ? (u16)(status | ((u16)displayed_count << 8)) : status);
    taskEXIT_CRITICAL();
}

/* ---------------- CNN ---------------- */

/* Stopwatch reading taken in the ISR: the moment the CNN reports done. */
static volatile u32 t_irq;

/* Level-sensitive IRQ: clear the cause in the CNN before returning. */
/* Records the finish time and the causes (bit 0 done, bit 1 error), then
 * wakes the image task, which is blocked in ulTaskNotifyTake(). */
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

/* Check the CNN's ID register, mask and clear its interrupts, and hook
 * cnn_isr() to its INTC input.  False if the bitstream has no CNN. */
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
/*
 * Software version of the area filter (used when the hardware downscaler is
 * not, e.g. the software JPEG path).  Each output pixel covers 2.5 x 2.5
 * source pixels.  Weights 2,2,1 horizontally (done by the caller) and 2,2,1
 * vertically (here) give a total weight of 5 x 5 = 25, hence "/ 25" with
 * rounding (+12).  `phase` is the source row within its group of five:
 *   rows 0, 1 accumulate into bin A;  row 2 completes bin A (weight 1) and
 *   starts bin B;  rows 3, 4 accumulate into bin B and row 4 completes it.
 * Only on completing rows is `out` non-NULL.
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

/* Feed one 320-pixel source row (RGB565, or RGB888 in row_bytes when depth
 * is 24) into the software downscaler.  Rows 2 and 4 of each group of five
 * produce a finished 128-pixel row in cnn_img.  `fast` uses the expansion
 * lookup tables instead of computing them. */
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
        /* Five source columns -> two output columns: pixels 0,1 (x2) + 2 (x1),
         * and 3,4 (x2) + 2 (x1). */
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

/* A photo: let queued video finish (it owns the LCD and both frame buffers),
 * then receive into frames[0]. */
static void photo_begin(void)
{
    video_display_wait(&video_display);
    frame = frames[0];
    video_layout = false;
}

/* Read the demo switches, show them on LEDs 0-9 and apply them. */
static void read_mode(u32 index)
{
    u16 sw = switches() & SW_MODES;

    mode.sw         = sw;
    mode.buffered   = true;             /* the fast settings, no switch any more */
    mode.fifo_words = true;
    mode.crc4       = true;
    mode.down_fast  = true;
    mode.hw_crc     = true;
    mode.hw_down    = true;
    mode.lcd_fast   = (sw & SW_LCD_SLOW) == 0U;
    mode.caches     = (sw & SW_NO_CACHE) == 0U;
    mode.quad       = (sw & SW_SINGLE) == 0U;
    mode.soft_cnn   = (sw & SW_SOFT_CNN) != 0U;
    mode.soft_jpeg  = (sw & SW_SOFT_JPEG) != 0U;
    MBWB_BIO_setLEDs(sw);

    if (lcd_ok) MBWB_LCD_setClockDivider(mode.lcd_fast ? LCD_CLKDIV : LCD_CLKDIV_SLOW);
    if (mode.caches && !caches_on) caches_enable();
    else if (!mode.caches && caches_on) caches_disable();

    xil_printf("[img %lu] modes: %s CNN (SW0), SPI %s (SW1), %s JPEG (SW2), caches %s (SW3), "
               "LCD %s MHz (SW13)\r\n",
               (unsigned long)index,
               mode.soft_cnn ? "software" : "hardware",
               mode.quad ? "quad offered" : "single-line",
               mode.soft_jpeg ? "software" : "hardware",
               mode.caches ? "on" : "off",
               mode.lcd_fast ? "50" : "25");
}

/* ---------------- software CNN (sw_cnn.c): the same network on the MicroBlaze ---------------- */

static u8  sw_img[CNN_INPUT_BYTES];     /* the CNN input, read back from the CNN */
static u32 sw_ticks[SWCNN_TICKS];

/* Clock callback for sw_cnn_run()'s per-layer profiling. */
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
        if (!cam_shot) image_hold();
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

    /* "Classified as cat" / "in 523.4 ms" (camera: "No animal detected"
     * when even the best score is below CAM_NO_ANIMAL_SCORE) */
    s32 best = scores[0];
    for (u32 i = 1; i < 4U; i++) if (scores[i] > best) best = scores[i];
    Str l1, l2;
    s_reset(&l1);
    if (cam_shot && best < CAM_NO_ANIMAL_SCORE) {
        s_str(&l1, "No animal detected");
        color = LCD_BUSY;
    } else {
        s_str(&l1, "Classified as "); s_str(&l1, class_names[cls]);
    }
    s_reset(&l2); s_str(&l2, "in "); s_ms10(&l2, total10); s_str(&l2, " ms");
    if (mode.soft_cnn) s_str(&l2, " (SW)");
    /* For the web page: processing after the receive and the CNN time, then
     * (below) the LCD time: the image drawn during the CNN + the result. */
    if (!cam_shot) reply_timing("TIMING", index, to_ms10(t_rx, t_cnn), cnn10);
    const u32 t_draw = stopwatch_now();
    lcd_bar(l1.buf, color, l2.buf);
    lcd_bottom_result(verdict, color, rx10, cnn10, scores);
    if (lcd_ok) MBWB_LCD_waitIdle();
    sseg_ms10(MBWB_SSEG_HI, cnn10);         /* left: CNN */
    sseg_ms10(MBWB_SSEG_LO, rx10);          /* right: receive */
    u32 t_shown = stopwatch_now();
    if (!cam_shot && lcd_ok)
        reply_timing("LCD", index, to_ms10(0U, (t_ov1 - t_ov0) + (t_shown - t_draw)), 0U);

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
    if (!cam_shot) image_hold();
}

/*
 * One raw image upload (RGB565 or RGB888, depth 16 / 24), row by row:
 *   1. prepare: LCD bands, reset the downscaler / CRC, ABORT any CNN load,
 *      then set STATUS_IMAGE so the ESP32 starts sending;
 *   2. per row: read it from the link (as ready-made RGB565 pixel pairs when
 *      the hardware CRC / downscaler make the raw bytes unnecessary), CRC it
 *      in software if needed, store it in the frame buffer, and downscale it
 *      in software if the hardware downscaler is off;
 *   3. reply "IMAGE <i> <bytes> bytes crc32=<hex>" so the ESP32 can verify;
 *   4. START the CNN, draw the frame on the LCD while it runs, print the
 *      receive timing breakdown, then report the result in cnn_result().
 */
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
    photo_begin();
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
    set_link_status(STATUS_IDLE | STATUS_IMAGE | (mode.quad ? STATUS_QUAD : 0U));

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
    set_link_status(STATUS_IDLE);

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
        /* Clear stale interrupt causes and any stale task notification, so
         * the next notification can only come from this run. */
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
        image_hold();
        return;
    }

    cnn_result(index, label, t_start, t_rx, t_cnn, t_ov0, t_ov1, t_ov2,
               mode.buffered ? "LCD image" : "LCD status");
}

/* ---------------- JPEG images (wb_esp_spi v2.2 hardware decoder) ---------------- */

/* Read the stream header ("JPEG" + u32 length) from the RX FIFO; 0 if bad. */
static u32 jpg_hdr_skips;                  /* frames found after skipping stale bytes */
static u32 jpeg_header(u32 *got)
{
    /* Normally the magic is the first word.  After a failed frame the RX
     * FIFO can still hold the rest of it: skip bytes up to the magic, so the
     * link is back in step at this frame instead of failing every one after. */
    u8 b[8];
    u32 skipped = 0U;
    if (!read_exact(b, 8U, got)) return 0U;
    for (;;) {
        const u32 magic = (u32)b[0] | ((u32)b[1] << 8) | ((u32)b[2] << 16) | ((u32)b[3] << 24);
        const u32 len   = (u32)b[4] | ((u32)b[5] << 8) | ((u32)b[6] << 16) | ((u32)b[7] << 24);
        if (magic == JPEG_MAGIC && len >= 4U && len <= JPEG_MAX_BYTES) {
            if (skipped != 0U) {
                *got -= skipped;                /* the receipt counts this frame only */
                jpg_hdr_skips++;
                xil_printf("        JPEG header found after %lu stale bytes\r\n", (unsigned long)skipped);
            }
            return len;
        }
        if (skipped >= JPEG_MAX_BYTES + 16U) {
            xil_printf("        bad JPEG header %08x %08x\r\n", (unsigned)magic, (unsigned)len);
            return 0U;
        }
        memmove(b, b + 1, 7U);
        if (!read_exact(&b[7], 1U, got)) return 0U;
        skipped++;
    }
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
static u32 jpeg_finish(u32 len, bool *ok, u32 *got)
{
    u8 pad[4];
    const u32 npad = (4U - (len & 3U)) & 3U;

    MBWB_ESPSPI_jpegStop();
    if (*ok && npad != 0U && !read_exact(pad, npad, got)) *ok = false;
    set_link_status(STATUS_IDLE);
    if (!*ok) {
        vTaskDelay(pdMS_TO_TICKS(100));        /* let stragglers arrive, then drop them */
        MBWB_ESPSPI_flushRx();
    }
    return MBWB_ESPSPI_getCrc();
}

/* "IMAGE <i> <bytes> bytes crc32=<hex>" for a JPEG upload (same receipt
 * as receive_image() sends for raw images). */
static void jpeg_receipt(u32 index, u32 got, u32 crc)
{
    Str s;
    s_reset(&s);
    s_str(&s, "IMAGE "); s_uint(&s, index);
    s_str(&s, " "); s_uint(&s, got);
    s_str(&s, " bytes crc32="); s_hex8(&s, crc);
    s_str(&s, "\r\n");
    reply(s.buf);
}

/* SW2 up: the JPEG file in DDR2 for the software decoder (with its padding) */
static u32 jpeg_file[JPEG_MAX_BYTES / 4U + 1U];

/*
 * Software path for a JPEG (SW2 up): the whole file comes in through the RX
 * FIFO (the hardware decoder stays off), sw_jpeg_decode() turns it into the
 * RGB565 frame, and the CNN input is downscaled from that frame in software
 * (the hardware downscaler only takes the SPI stream).  On return the frame
 * and the CNN input are ready, as after the hardware decoder.
 */
static void jpeg_classify(u32 index, u32 label, bool ok, u32 len, u32 got, u32 crc,
                          u32 t_start, u32 t_rx);
static bool receive_jpeg_soft(u32 index, u32 len, u32 *got)
{
    const u32 words = (len + 3U) / 4U;          /* the file + 0..3 padding bytes */
    const u32 t0 = stopwatch_now();
    bool ok = read_words_exact(jpeg_file, words, RD_WORDS, got);
    set_link_status(STATUS_IDLE);
    if (!ok) {
        vTaskDelay(pdMS_TO_TICKS(100));
        MBWB_ESPSPI_flushRx();
        return false;
    }
    const u32 t1 = stopwatch_now();
    SwJpegTimes jt;
    const int rc = sw_jpeg_decode((const u8 *)jpeg_file, len, frame, IMG_W, IMG_H, stopwatch_now, &jt);
    const u32 t2 = stopwatch_now();
    if (rc != SWJPEG_OK) {
        xil_printf("[img %lu] software JPEG decoder: %s\r\n", (unsigned long)index, sw_jpeg_error(rc));
        return false;
    }
    if (cnn_ok) {
        for (u32 row = 0; row < IMG_H; row++) {
            const u32 phase = row % AREA_GROUP;
            downscale_row(row, 16U, &frame[row * IMG_W], true);
            if (phase == 2U || phase == 4U) cnn_load_row(2U * (row / AREA_GROUP) + (phase == 4U));
        }
    }
    const u32 t3 = stopwatch_now();
    Str a, b, c, d, e, f;
    s_reset(&a); s_ms10(&a, to_ms10(t0, t1));
    s_reset(&b); s_ms10(&b, to_ms10(t1, t2));
    s_reset(&c); s_ms10(&c, to_ms10(0U, jt.entropy));
    s_reset(&d); s_ms10(&d, to_ms10(0U, jt.idct));
    s_reset(&e); s_ms10(&e, to_ms10(0U, jt.color));
    s_reset(&f); s_ms10(&f, to_ms10(t2, t3));
    xil_printf("[img %lu] software JPEG: transfer %s ms, decode %s ms (Huffman %s + IDCT %s + colour %s), "
               "CNN downscale %s ms\r\n", (unsigned long)index, a.buf, b.buf, c.buf, d.buf, e.buf, f.buf);
    return true;
}

/*
 * One JPEG photo upload (mailbox format 0x4A).  The CPU reads the 8-byte
 * stream header ("JPEG" + length) itself; then either the link's hardware
 * decoder takes the file bytes straight off the wire (decoding into the
 * frame buffer via the pixel FIFO and into the CNN input via the
 * downscaler), or, with SW2 up, the whole file is read into DDR2 and decoded
 * by sw_jpeg.c.  Both paths end in jpeg_classify().
 */
static void receive_jpeg(u32 index, u32 label)
{
    u32 got = 0U;
    bool ok;

    xil_printf("[img %lu] receiving JPEG (expected %s)...\r\n", (unsigned long)index,
               (label < 4U) ? class_names[label] : "?");
    photo_begin();
    read_mode(index);
    lcd_top(index, label);
    lcd_bottom_state("rx JPEG", LCD_BUSY);

    if (cnn_ok) MBWB_CNN_Write(CNN_COMMAND, 2U);    /* ABORT: clear a partial load */
    MBWB_ESPSPI_jpegStop();                         /* RX FIFO to the CPU for the header */
    MBWB_ESPSPI_crcRestart();

    stopwatch_init();
    const u32 t_start = stopwatch_now();
    set_link_status(STATUS_IDLE | STATUS_IMAGE | (mode.quad ? STATUS_QUAD : 0U));
    const u32 len = jpeg_header(&got);
    ok = len != 0U;
    if (mode.soft_jpeg) {                           /* SW2 up: decode on the MicroBlaze */
        if (ok) ok = receive_jpeg_soft(index, len, &got);
        else    set_link_status(STATUS_IDLE);
        if (!ok) MBWB_ESPSPI_flushRx();
        const u32 crc = MBWB_ESPSPI_getCrc();
        const u32 t_rx = stopwatch_now();
        jpeg_receipt(index, ok ? got : 0U, ok ? crc : 0U);
        jpeg_classify(index, label, ok, len, got, crc, t_start, t_rx);
        return;
    }
    const bool draw = lcd_ok && !mode.buffered;
    if (draw) {
        MBWB_LCD_setWindow((u32)LCD_IMG_X, (u32)LCD_IMG_Y,
                           (u32)LCD_IMG_X + IMG_W - 1U, (u32)LCD_IMG_Y + IMG_H - 1U);
    }
    if (ok) {
        MBWB_ESPSPI_jpegStart(len, cnn_ok, true);
        for (u32 row = 0; row < IMG_H && ok; row++) {
            u32 decoded = 0U;
            u16 *const pixels = img_row(row);
            ok = read_words_exact((u32 *)pixels, IMG_W / 2U, RD_PIX565, &decoded);
            if (ok && draw) MBWB_LCD_writePixels(pixels, IMG_W);
        }
        if (ok) ok = jpeg_wait(len, cnn_ok);
        got += MBWB_ESPSPI_jpegCount();
    }
    const u32 size = MBWB_ESPSPI_jpegSize();
    if (ok && size != ((IMG_H << 16) | IMG_W)) {
        xil_printf("[img %lu] JPEG is %lux%lu, expected %lux%lu\r\n", (unsigned long)index,
                   (unsigned long)(size & 0xFFFFU), (unsigned long)(size >> 16),
                   (unsigned long)IMG_W, (unsigned long)IMG_H);
        ok = false;
    }
    const u32 crc = jpeg_finish(len, &ok, &got);
    const u32 t_rx = stopwatch_now();
    jpeg_receipt(index, ok ? got : 0U, ok ? crc : 0U);
    jpeg_classify(index, label, ok, len, got, crc, t_start, t_rx);
}

/* After either JPEG path: frame and CNN input are ready (if ok). */
static void jpeg_classify(u32 index, u32 label, bool ok, u32 len, u32 got, u32 crc,
                          u32 t_start, u32 t_rx)
{
    u32 errors = MBWB_ESPSPI_getErrors();
    if (errors != 0U) {
        ok = false;
        MBWB_ESPSPI_clearErrors(errors);
    }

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

    const u32 t_ov0 = stopwatch_now();
    if (ok && mode.buffered) lcd_draw_frame(IMG_H);
    const u32 t_ov1 = stopwatch_now();
    xil_printf("[img %lu] JPEG %lu bytes (stream %lu), crc32=%08x%s\r\n",
               (unsigned long)index, (unsigned long)len, (unsigned long)got,
               (unsigned)crc, ok ? "" : " - FAILED");
    const u32 t_ov2 = stopwatch_now();

    if (!classify) {
        lcd_bottom_state(ok ? "no CNN" : "FAILED", ok ? LCD_BUSY : LCD_BAD);
        if (!ok) lcd_bar("JPEG failed", LCD_BAD, NULL);
        sseg_blank(MBWB_SSEG_HI);
        if (ok) sseg_ms10(MBWB_SSEG_LO, to_ms10(t_start, t_rx));
        else    sseg_err(MBWB_SSEG_LO);
        image_hold();
        return;
    }
    cnn_result(index, label, t_start, t_rx, t_cnn, t_ov0, t_ov1, t_ov2, "LCD image");
}

/* ---------------- browser video (SW15 down, label 0xFF) ---------------- */

/*
 * One video frame: JPEG through the hardware decoder, or raw RGB565 (with the
 * CRC trailer when pipeline).  The hardware CRC and downscaler run as the
 * frame arrives, so the CNN starts the moment the last row is in.  The frame
 * then goes to the display task; this task answers the ESP32 (TIMING, CLASS,
 * IMAGE) and is free for the next frame while the LCD draws.  No console
 * output per frame (10-30 frames a second).
 */
static TickType_t video_last_tick;             /* last browser video frame */
static void receive_video(u32 index, bool jpeg, bool pipeline)
{
    u32 got = 0U, crc = 0U;
    bool ok = true;
    Str s;

    /* A free buffer, never the frame waiting for its turn on the LCD (the
     * display task paces browser video; see display_task). */
    frame = video_display_acquire(&video_display, false);
    /* switches that apply to video: SPI width, caches, LCD clock */
    const u16 sw = switches();
    mode.sw     = sw & SW_MODES;
    mode.quad   = (sw & SW_SINGLE) == 0U;
    mode.caches = (sw & SW_NO_CACHE) == 0U;
    mode.lcd_fast = (sw & SW_LCD_SLOW) == 0U;
    MBWB_BIO_setLEDs(mode.sw);
    if (mode.caches && !caches_on) caches_enable();
    else if (!mode.caches && caches_on) caches_disable();

    memset(&rx_t, 0, sizeof(rx_t));
    if (cnn_ok) MBWB_CNN_Write(CNN_COMMAND, 2U);    /* ABORT: clear a partial load */
    MBWB_ESPSPI_jpegStop();                         /* RX FIFO to the CPU for the header */
    MBWB_ESPSPI_crcRestart();
    if (!jpeg) MBWB_ESPSPI_downscaleStart(cnn_ok, false);

    /* Error flags left from earlier traffic (camera stream, an aborted frame)
     * would fail this frame: clear them before the ESP32 starts sending. */
    const u32 stale = MBWB_ESPSPI_getErrors();
    if (stale != 0U) MBWB_ESPSPI_clearErrors(stale);
    const char *why = "";

    stopwatch_init();
    const u32 t_start = stopwatch_now();
    set_link_status(STATUS_IDLE | STATUS_IMAGE | (mode.quad ? STATUS_QUAD : 0U));

    if (jpeg) {
        const u32 len = jpeg_header(&got);
        ok = len != 0U;
        if (!ok) why = " header";
        if (ok) {
            MBWB_ESPSPI_jpegStart(len, cnn_ok, true);
            for (u32 row = 0; row < IMG_H && ok; row++) {
                u32 decoded = 0U;
                ok = read_words_exact((u32 *)&frame[row * IMG_W], IMG_W / 2U, RD_PIX565, &decoded);
                taskYIELD();                        /* let the display task draw */
            }
            if (!ok) why = " pixels";
            if (ok) { ok = jpeg_wait(len, cnn_ok); if (!ok) why = " wait"; }
            if (ok) { ok = MBWB_ESPSPI_jpegSize() == ((IMG_H << 16) | IMG_W); if (!ok) why = " size"; }
            got += MBWB_ESPSPI_jpegCount();
        }
        crc = jpeg_finish(len, &ok, &got);          /* padding, STATUS_IMAGE off */
    } else {
        for (u32 row = 0; row < IMG_H && ok; row++) {
            ok = read_words_exact((u32 *)&frame[row * IMG_W], IMG_W / 2U, RD_PIX565, &got);
            if ((row % 4U) == 3U) taskYIELD();
        }
        if (pipeline && ok) {
            u8 trailer[4];
            u32 trailer_bytes = 0U;
            ok = read_exact(trailer, sizeof(trailer), &trailer_bytes);
            crc = (u32)trailer[0] | ((u32)trailer[1] << 8) |
                  ((u32)trailer[2] << 16) | ((u32)trailer[3] << 24);
            /* the CRC over data + trailer leaves the CRC-32 residue */
            if (ok) ok = MBWB_ESPSPI_getCrc() == VIDEO_CRC_RESIDUE;
        } else {
            crc = MBWB_ESPSPI_getCrc();
        }
        set_link_status(STATUS_IDLE);
        if (!ok) {
            vTaskDelay(pdMS_TO_TICKS(100));
            MBWB_ESPSPI_flushRx();
        }
        const u32 ds_words = cnn_ok ? MBWB_ESPSPI_getDownscaleCount() : 0U;
        MBWB_ESPSPI_downscaleStart(false, false);
        if (ok && cnn_ok && ds_words != CNN_INPUT_BYTES / 4U) ok = false;
    }
    const u32 t_rx = stopwatch_now();

    const u32 errors = MBWB_ESPSPI_getErrors();
    if (errors != 0U) {
        if (ok) why = " spi-errors";
        ok = false;
        MBWB_ESPSPI_clearErrors(errors);
    }

    /* The CNN: its input was loaded while the frame arrived. */
    bool classified = false;
    u32 t_cnn = t_rx;
    if (ok && cnn_ok) {
        MBWB_CNN_Write(CNN_IRQ_STATUS, 3U);
        (void)ulTaskNotifyTake(pdTRUE, 0);
        irq_causes = 0U;
        MBWB_CNN_Write(CNN_IRQ_ENABLE, 3U);
        t_cnn = stopwatch_now();
        MBWB_CNN_Write(CNN_COMMAND, 1U);                    /* START */
        classified = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(CNN_TIMEOUT_MS)) != 0U &&
                     (irq_causes & 2U) == 0U;
        MBWB_CNN_Write(CNN_IRQ_ENABLE, 0U);
    }
    if (!classified) {
        video_display_release(&video_display, frame);
        xil_printf("[video %lu] %s frame failed%s%s (SPI errors 0x%x, stale 0x%x)\r\n", (unsigned long)index,
                   jpeg ? "JPEG" : "RGB565", ok ? " (CNN)" : "", why, (unsigned)errors, (unsigned)stale);
        s_reset(&s);
        s_str(&s, jpeg ? "JPEG ERROR " : "VIDEO ERROR "); s_uint(&s, index); s_str(&s, "\r\n");
        reply(s.buf);
        return;
    }

    const DisplayFrame job = { frame, (u8)(MBWB_CNN_Read(CNN_CLASS) & 3U),
                               mode.lcd_fast ? LCD_CLKDIV : LCD_CLKDIV_SLOW, stopwatch_now() };
    video_display_submit(&video_display, &job);
    if (!pipeline) video_display_wait(&video_display);
    /* The display task owns the buffer now; answer so the next frame can come.
     * Video replies CLASS before IMAGE (the ESP32 waits for IMAGE only). */
    /* TIMING: processing after the last byte (the page's "FPGA processing")
     * and the CNN time ("CNN input transfer and classification"). */
    reply_timing("TIMING", index, to_ms10(t_rx, t_cnn), to_ms10(t_cnn, t_irq));
    s_reset(&s);
    s_str(&s, "CLASS "); s_uint(&s, index); s_str(&s, " ");
    s_str(&s, class_names[job.cls]); s_str(&s, " ");
    s_ms10(&s, to_ms10(t_start, t_irq)); s_str(&s, " ms -\r\n");
    reply(s.buf);
    s_reset(&s);
    s_str(&s, "IMAGE "); s_uint(&s, index);
    s_str(&s, " ");      s_uint(&s, got);
    s_str(&s, " bytes crc32="); s_hex8(&s, crc);
    s_str(&s, "\r\n");
    reply(s.buf);
    video_last_tick = xTaskGetTickCount();
}

/* ---------------- camera mode (SW15 up) ---------------- */

typedef enum { CAM_OFF, CAM_LIVE, CAM_RESULT } CamState;

static CamState   cam_state = CAM_OFF;
static bool       cam_periph_ok;        /* wb_camera is in the bitstream */
static bool       cam_sensor_ok;        /* the OV5640 answered and is set up */
static bool       cam_tp;               /* test bars instead of the sensor */
static bool       cam_refused;          /* SW15 up but no camera peripheral: said so once */
static u32        cam_zoom = CAM_ZOOM_DEFAULT;
static u32        cam_shots;
static TickType_t cam_t_result;         /* when the last result went up */
static TickType_t cam_t_info;           /* console report due (0 = none) */
static u8         btn_prev, cam_pending_buttons;
static TickType_t btn_t_last;

/* Live-view frame rate (lcd_speedup step 1: measure before redesigning).
 * The display task counts the frames it draws and times each draw; once a
 * second it shows the rate in the top band.  cam_preview() times each
 * capture (camera FIFO -> DDR2).  cam_print_info() prints the last window. */
static volatile bool cam_fps_on;        /* live view showing: count + show */
static volatile bool cam_fps_reset;     /* start a new window (set by cam_go_live) */
static volatile u32  cam_cap_ok, cam_cap_bad, cam_cap_clocks;  /* by cam_preview() */
static u32 cam_fps10, cam_draw_ms10, cam_cap_ms10;             /* last window */
static u32 cam_win_drawn, cam_win_captured, cam_win_bad;
/* Live view path: the hardware path, camera -> LCD FIFO with no CPU
 * (MBWB_CAM_liveStart); its rate comes from the peripheral's LCD frame
 * counter and shows on the 7-segment display (the LCD belongs to the camera
 * while live).  CAM_CPU_VIEW: the CPU path (cam_preview + display task). */
static bool cam_cpu_view;
static bool         cv_on;              /* SW4: the live view shows the CNN input (cv_render) */
static u32          cam_wake_redo;      /* fresh setups after a standby wake gave no frames */
static volatile u32 cv_drawn;           /* CNN-view pictures on the LCD */
static bool cam_hw_reset;               /* start a new hardware-path window */
static u32  cam_win_cut, cam_win_skipped;
/* Live classification (see cls_band() and the comment above it) */
static bool       cls_armed;            /* hardware path: a DS capture is armed */
static TickType_t cls_t_arm, cls_t_draw, cls_win_t;
static s32        cls_scores[4];        /* last result */
static int        cls_verdict = -2;     /* last result: -2 none yet, -1 no animal, 0..3 */
static int        cls_shown = -2;       /* verdict on the LCD */
static s32        cls_shown_scores[4];
static u32        cls_results, cls_fails, cls_cnn10, cls_rate10, cls_win_n;

/* Buttons that went down since the last call (one per BTN_LOCKOUT_MS). */
static u8 buttons_pressed(void)
{
    u8 b = (MBWB_BIO_getButtons() | test_btn) & 0x1FU;
    test_btn = 0U;
    u8 p = b & (u8)~btn_prev;
    btn_prev = b;
    if (p == 0U) return 0U;
    if ((xTaskGetTickCount() - btn_t_last) < pdMS_TO_TICKS(BTN_LOCKOUT_MS)) return 0U;
    btn_t_last = xTaskGetTickCount();
    return p;
}

/* LCD speed in camera mode.  The LCD clock and the camera's line period must
 * match (a 25 MHz LCD needs twice the line time), so these helpers return
 * the matching pair for the SW13 setting latched by cam_apply_speed(). */
static bool cam_lcd_slow;               /* SW13 up when the live view started */
static u32 cam_line_us(void) { return cam_lcd_slow ? CAM_LINE_US_SLOW : CAM_LINE_US; }
static u8  cam_lcd_div(void) { return cam_lcd_slow ? CAM_LCD_CLKDIV_SLOW : CAM_LCD_CLKDIV; }
static const char *cam_lcd_mhz(void) { return cam_lcd_slow ? "25" : "50"; }
/* SW13 moved since cam_apply_speed() */
static bool cam_speed_moved(void) { return ((switches() & SW_LCD_SLOW) != 0U) != cam_lcd_slow; }
/* Closest zoom level the sensor can time at the current line period. */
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
               (unsigned long)MBWB_CAM_ov5640ZoomSide(cam_zoom), cam_lcd_mhz());
    xil_printf("         PCLK %lu kHz, frame %s ms (%s fps), line %s us (HREF %s us), last frame %lux%lu\r\n",
               (unsigned long)i.pclk_khz, a.buf, b.buf, c.buf, d.buf,
               (unsigned long)i.last_w, (unsigned long)i.last_h);
    xil_printf("         frames %lu, to the LCD %lu, cut short %lu, skipped %lu, status 0x%06lx, CTRL 0x%03lx\r\n",
               (unsigned long)i.frames, (unsigned long)i.lcd_frames, (unsigned long)i.lcd_cut,
               (unsigned long)i.lcd_skipped, (unsigned long)i.status, (unsigned long)MBWB_CAM_getCtrl());
    s_reset(&a); s_ms10(&a, cam_fps10);
    s_reset(&b); s_ms10(&b, cam_draw_ms10);
    s_reset(&c); s_ms10(&c, cam_cap_ms10);
    if (cam_cpu_view)
        xil_printf("         live view (CPU path) %s fps: LCD draw %s ms/frame, capture %s ms/frame; "
                   "last 1 s: %lu captured, %lu drawn, %lu failed\r\n",
                   a.buf, b.buf, c.buf, (unsigned long)cam_win_captured,
                   (unsigned long)cam_win_drawn, (unsigned long)cam_win_bad);
    else
        xil_printf("         live view (hardware path, LCD %s MHz) %s fps; last 1 s: %lu frames to the LCD, "
                   "%lu cut short, %lu skipped\r\n", cam_lcd_mhz(), a.buf, (unsigned long)cam_win_drawn,
                   (unsigned long)cam_win_cut, (unsigned long)cam_win_skipped);
    if (cnn_ok && cam_state == CAM_LIVE) {
        s_reset(&a); s_ms10(&a, cls_rate10);
        xil_printf("         live CNN: %s results/s, %lu results, %lu failed frames, last %s "
                   "(scores %ld %ld %ld %ld; no animal below %d)\r\n", a.buf,
                   (unsigned long)cls_results, (unsigned long)cls_fails,
                   cls_verdict == -2 ? "-" : cls_verdict < 0 ? "no animal" : class_names[cls_verdict],
                   (long)cls_scores[0], (long)cls_scores[1], (long)cls_scores[2], (long)cls_scores[3],
                   (int)CAM_NO_ANIMAL_SCORE);
    }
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

/* Bottom band during live view: the button and switch help. */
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

/* LCD clock and camera line timing (the live view must be off). */
static bool cam_sensor_setup(void);

/* After a zoom or line-time change (the OV5640 goes to standby and back):
 * wait for two whole 320x320 frames.  Waking from standby fails now and then
 * on the board (board test: about 1 in 10, PCLK stopped or 320x0 frames);
 * then set the sensor up from scratch at once (~0.2 s) instead of leaving
 * the watchdog to notice a blank screen 2-3 s later. */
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
        xil_printf("Camera      register 0x%04x did not take (read 0x%02x, wanted 0x%02x%s): "
                   "setting the OV5640 up again\r\n", (unsigned)((bad >> 16) & 0x7FFFU),
                   (unsigned)((bad >> 8) & 0xFFU), (unsigned)(bad & 0xFFU),
                   (bad & 0x80000000UL) ? ", no ACK" : "");
    else
        xil_printf("Camera      no frames after the timing change (PCLK %lu kHz, last %lux%lu): "
                   "setting the OV5640 up again\r\n", (unsigned long)i.pclk_khz,
                   (unsigned long)i.last_w, (unsigned long)i.last_h);
    (void)MBWB_CAM_ov5640Stream(false);
    if (!cam_sensor_setup()) xil_printf("Camera      set-up failed: the watchdog will retry\r\n");
}

/* SW13: LCD clock and camera line time.  sensor = false right after a fresh
 * cam_sensor_setup(), which already used this line time and zoom. */
static void cam_apply_speed_ex(bool sensor)
{
    cam_lcd_slow = (switches() & SW_LCD_SLOW) != 0U;
    if (lcd_ok) MBWB_LCD_setClockDivider(cam_lcd_div());
    if (cam_tp) {
        MBWB_CAM_testPattern(true, CAM_TP_PCLKDIV, cam_lcd_slow ? CAM_TP_HBLANK_SLOW : CAM_TP_HBLANK,
                             CAM_TP_VBLANK);
    } else if (sensor) {
        if (cam_zoom > cam_max_zoom()) cam_zoom = cam_max_zoom();
        cam_frames_resume(MBWB_CAM_ov5640SetLineTime(cam_line_us()));    /* + zoom window */
    }
}
/* Usual form: also re-program the sensor's line timing. */
static void cam_apply_speed(void) { cam_apply_speed_ex(true); }

/* Live view: count and time this frame's draw; once a second show the rate
 * in the top band's left half (under "CAMERA").  Runs in the display task
 * before the frame is released, so video_display_wait() also waits for this
 * text and nothing else draws on the LCD meanwhile. */
static void cam_fps_frame(u32 t0, u32 t1)
{
    static bool started;
    static u32  win_t, frames, draw_clocks, cap0, bad0;

    if (cam_fps_reset) {
        cam_fps_reset = false;
        started = false;
    }
    if (started) {
        frames++;
        draw_clocks += t1 - t0;
    }
    if (started && (t1 - win_t) < SW_HZ) return;    /* a 1 s window */

    if (started) {                          /* window complete: publish it */
        const u32 captured = cam_cap_ok - cap0;
        cam_fps10        = (u32)(((u64)SW_HZ * 10U * frames) / (t1 - win_t));
        cam_draw_ms10    = to_ms10(0U, draw_clocks / frames);
        cam_cap_ms10     = captured ? to_ms10(0U, cam_cap_clocks / captured) : 0U;
        cam_win_drawn    = frames;
        cam_win_captured = captured;
        cam_win_bad      = cam_cap_bad - bad0;
    }
    /* the next window starts at the end of this frame */
    started = true;
    win_t = t1; frames = 0U; draw_clocks = 0U;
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

/* Hardware path: once a second, the frames the peripheral sent to the LCD
 * (16-bit counters) over the stopwatch time -> fps on the 7-segment display
 * (left four digits) and for cam_print_info().  Main task, no LCD access. */
static void cam_hw_fps_step(void)
{
    static u32 win_t, lcd0, cut0, skip0, cv0;
    const u32 now = stopwatch_now();
    MBWB_CAM_Info i;

    if (!cam_hw_reset && (now - win_t) < SW_HZ) return;
    MBWB_CAM_getInfo(&i);
    if (!cam_hw_reset) {
        /* the CNN view counts its own pictures (the camera's live view is off) */
        const u32 frames = cv_on ? cv_drawn - cv0 : (i.lcd_frames - lcd0) & 0xFFFFU;
        cam_fps10       = (u32)(((u64)SW_HZ * 10U * frames) / (now - win_t));
        cam_win_drawn   = frames;
        cam_win_cut     = (i.lcd_cut - cut0) & 0xFFFFU;
        cam_win_skipped = (i.lcd_skipped - skip0) & 0xFFFFU;
        sseg_ms10(MBWB_SSEG_HI, cam_fps10);
    }
    cam_hw_reset = false;
    win_t = now; lcd0 = i.lcd_frames; cut0 = i.lcd_cut; skip0 = i.lcd_skipped; cv0 = cv_drawn;
}

/*
 * SW4 up: what the CNN sees.  Instead of the camera's 320x320 picture, the
 * image area shows the 128x128 RGB888 image the CNN classified (read back
 * from its input RAM after each live result, so exactly what the network
 * got), doubled to 256x256, and under it the four int8 scores as bars on a
 * -128..127 scale: the winner green, a yellow mark at CAM_NO_ANIMAL_SCORE
 * ("No animal detected" when every bar ends left of it).  The hardware live
 * view is off meanwhile (the CPU owns the LCD) and each picture goes through
 * the display task like the CPU live path; the left digits show its rate.
 */
#define CV_SIDE             256U        /* 128 x 2 */
#define CV_X                ((IMG_W - CV_SIDE) / 2U)
#define CV_BAR_X            48U
#define CV_BAR_W            216U
#define CV_TRACK            0x2104U     /* dark grey */

static inline u16 rgb565(u32 r, u32 g, u32 b)
{
    return (u16)(((r & 0xF8U) << 8) | ((g & 0xFCU) << 3) | (b >> 3));
}

/* Text into an IMG_W-wide RGB565 buffer (transparent background). */
static void cv_text(u16 *px, u32 x, u32 y, const char *t, u16 fg)
{
    for (; *t != '\0' && x + MBWB_LCD_FONT_WIDTH <= IMG_W; t++, x += MBWB_LCD_FONT_WIDTH) {
        const u8 *g = &MBWB_LCD_Font8x16[(u32)(u8)*t * MBWB_LCD_FONT_HEIGHT];
        for (u32 r = 0; r < MBWB_LCD_FONT_HEIGHT && y + r < IMG_H; r++)
            for (u32 c = 0; c < MBWB_LCD_FONT_WIDTH; c++)
                if (g[r] & (0x80U >> c)) px[(y + r) * IMG_W + x + c] = fg;
    }
}

/*
 * SW4 up ("what the CNN sees"): build a frame showing the 128x128 CNN input,
 * read back from the CNN's image RAM and enlarged 2x, with one bar per class
 * underneath (score -128..127 mapped to the bar length; the yellow tick marks
 * CAM_NO_ANIMAL_SCORE; the winning class in green).  The frame goes to the
 * display task like any other.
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

/*
 * Browser video plays out on a clock.  Frames reach the FPGA unevenly (Wi-Fi
 * and the relay deliver them in bunches; the ESP32 queues them), so instead
 * of drawing each one the moment it is decoded, the display task draws it
 * one frame interval after the previous one.  The interval is the running
 * average of the arrival intervals, 3% shorter while another frame already
 * waits behind this one (12% with two) and 3% longer while none does: the
 * queue settles at about one waiting frame, slack that covers a late frame
 * for about one frame time of extra latency.  The wait sleeps whole RTOS
 * ticks (to within 5 ms of the due time).  A pause over VIDEO_PACE_RESET_MS restarts the clock.
 */
#define VIDEO_PACE_RESET_MS 250U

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

/* Camera preview (CPU path) and browser video share the display queue and
 * the RGB565 buffers.  Camera jobs have cls == CAM_JOB; a video
 * job carries its class, and finishing it counts in USER[15:8]. */
static void display_task(void *unused)
{
    (void)unused;
    for (;;) {
        DisplayFrame job;
        xQueueReceive(video_display.pending, &job, portMAX_DELAY);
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

/*
 * Live classification.  While the live view runs, the hardware CNN classifies
 * the camera frames continuously.  A capture to the downscaler only (DS sink,
 * no LCD) leaves the live view running, so the same frame goes to the LCD and
 * becomes the CNN input; the CNN starts when the frame is in and is done
 * 0.8 ms later, then the next frame is armed.  The result goes in the bottom
 * band: the class, or "No animal detected" when the best score is below
 * CAM_NO_ANIMAL_SCORE.  The hardware path must pause the live view to draw
 * (the camera owns the LCD FIFO), so the band is redrawn only when the
 * verdict changes, or at most every CAM_CLS_DRAW_MS for new scores; a redraw
 * costs about one skipped frame.  Always the hardware CNN (SW0 is ignored
 * here: the software CNN takes far longer than a frame).
 */

static void cls_band(void)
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

/* Redraw the band if the verdict changed (or the scores, rate-limited). */
static void cls_show(void)
{
    bool scores_moved = false;
    for (u32 i = 0; i < 4U; i++) scores_moved = scores_moved || (cls_scores[i] != cls_shown_scores[i]);
    if (cls_verdict == cls_shown &&
        (!scores_moved || (xTaskGetTickCount() - cls_t_draw) < pdMS_TO_TICKS(CAM_CLS_DRAW_MS)))
        return;
    if (cls_verdict != cls_shown) {
        if (cls_verdict < 0)
            xil_printf("[live] no animal detected (scores %ld %ld %ld %ld)\r\n", (long)cls_scores[0],
                       (long)cls_scores[1], (long)cls_scores[2], (long)cls_scores[3]);
        else
            xil_printf("[live] %s (scores %ld %ld %ld %ld)\r\n", class_names[cls_verdict],
                       (long)cls_scores[0], (long)cls_scores[1], (long)cls_scores[2], (long)cls_scores[3]);
    }
    if (!lcd_ok) return;
    if (cam_cpu_view || cv_on) {
        video_display_wait(&video_display);     /* the display task is idle */
        cls_band();
    } else {
        MBWB_CAM_liveStop();                    /* waits for the end of the frame */
        cls_band();
        MBWB_CAM_liveStart((u32)LCD_IMG_X, (u32)LCD_IMG_Y);
    }
}

/* Ready the downscaler for a camera frame (before arming the capture). */
static void cls_prepare(void)
{
    MBWB_CNN_Write(CNN_COMMAND, 2U);            /* ABORT: clear a partial load */
    MBWB_ESPSPI_downscaleStart(true, false);    /* row 0, RGB565 */
}

/* A DS capture ended with Status: check the CNN input, classify, show. */
static void cls_frame_done(u32 status)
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

    MBWB_CNN_Write(CNN_IRQ_STATUS, 3U);
    (void)ulTaskNotifyTake(pdTRUE, 0);
    irq_causes = 0U;
    MBWB_CNN_Write(CNN_IRQ_ENABLE, 3U);
    const u32 t_cnn = stopwatch_now();
    MBWB_CNN_Write(CNN_COMMAND, 1U);            /* START */
    const bool done = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100U)) != 0U;
    MBWB_CNN_Write(CNN_IRQ_ENABLE, 0U);
    if (!done || (irq_causes & 2U) != 0U) {
        cls_fails++;
        xil_printf("[live] CNN %s (status 0x%08x, error 0x%08x)\r\n", done ? "error" : "timed out",
                   (unsigned)MBWB_CNN_Read(CNN_STATUS), (unsigned)MBWB_CNN_Read(CNN_ERROR));
        return;
    }
    cls_cnn10 = to_ms10(t_cnn, t_irq);
    const u32 cls = MBWB_CNN_Read(CNN_CLASS) & 3U;
    s32 best = -0x7FFFFFFF;
    for (u32 i = 0; i < 4U; i++) {
        cls_scores[i] = (s32)MBWB_CNN_Read(CNN_LOGITS + i * 4U);
        if (cls_scores[i] > best) best = cls_scores[i];
    }
    cls_verdict = (best < CAM_NO_ANIMAL_SCORE) ? -1 : (int)cls;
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

/* Disarm (hardware path): let a capture already in its frame finish, so the
 * downscaler is not restarted under it. */
static void cls_stop(void)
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

/* Restart the result display (entering the live view). */
static void cls_reset(void)
{
    cls_verdict = -2;
    cls_shown   = -2;
    cls_rate10  = 0U;
    cls_win_n   = 0U;
    cls_win_t   = xTaskGetTickCount();
}

/* Website stream: the ESP32's last MBOX_STREAM keep-alive, and the viewer
 * count it carried (-1: firmware without the count). */
static bool       stream_req;
static TickType_t stream_req_t;
static s32        stream_viewers = -1;

/* Stream frames only while: someone is watching (keep-alive seen within
 * STREAM_KEEP_MS), the camera is live, and SW14 allows it. */
static bool stream_wanted(void)
{
    return stream_req && cam_state == CAM_LIVE && cam_periph_ok &&
           (switches() & SW_NO_STREAM) == 0U &&
           (xTaskGetTickCount() - stream_req_t) < pdMS_TO_TICKS(STREAM_KEEP_MS);
}

/* A stream buffer that is not full, not being sent and not being filled by
 * the encoder; -1 if there is none. */
static int stream_free_buffer(void)
{
    for (int i = 0; i < 2; i++)
        if (!stream_full[i] && i != stx_buf && i != jpg_buf) return i;
    return -1;
}

/* Start or stop the hardware JPEG encoder to match stream_wanted() and
 * SW5, and reload its tables when the website asks for a new quality. */
static void jpeg_control(void)
{
    const bool want = stream_wanted() && stream_hw_jpeg();
    /* A new quality: stop (the frame being encoded is dropped; finished ones
     * keep the header they were encoded with) and start with its tables. */
    if (want && jpg_on && jpg_quality != stream_quality) jpeg_stop();
    if (want && !jpg_on) {
        MBWB_CAM_jpegReset();
        jpg_quality = stream_quality;
        MBWB_CAM_jpegSetup(jpg_quality, jpg_header);
        jpg_buf = -1;
        jpg_words = jpg_len = 0U;
        MBWB_CAM_jpegStart(true);
        jpg_on = true;
    } else if (!want && jpg_on) {
        jpeg_stop();
    }
}

/* One camera frame to stream buffer b (pixel FIFO) and, as every live frame,
 * to the CNN (downscaler); the live view keeps going to the LCD.  The pixel
 * FIFO holds a few rows, so this drains it for the whole frame (~40 ms),
 * feeding the previous frame to the ESP32 in between. */
static void stream_capture(int b)
{
    u32 *dst = stream_buf[b];
    u32 words[IMG_W / 2U];
    u32 count = 0U;
    u32 status;
    const u32 errors = MBWB_CAM_STATUS_SIZE_ERR_MASK | MBWB_CAM_STATUS_FIFO_OVF_MASK;
    while (MBWB_CAM_readPixels(words, IMG_W / 2U) != 0U) { }
    if (cnn_ok) cls_prepare();
    const TickType_t start = xTaskGetTickCount();
    MBWB_CAM_capture(MBWB_CAM_CAPTURE_FIFO_MASK | (cnn_ok ? MBWB_CAM_CAPTURE_DS_MASK : 0U));
    do {
        const u32 n = MBWB_CAM_readPixels(words, IMG_W / 2U);
        for (u32 i = 0; i < n && count < IMG_W * IMG_H / 2U; i++) {
            const u32 w = words[i];                 /* two pixels, first in [15:0] */
            dst[count++] = ((w & 0x00FF00FFU) << 8) | ((w >> 8) & 0x00FF00FFU);   /* high byte first */
        }
        status = MBWB_CAM_getStatus();
        if ((status & MBWB_CAM_STATUS_CAP_DONE_MASK) != 0U && MBWB_CAM_pixelLevel() == 0U) break;
        if (n == 0U) (void)stream_pump_once();   /* one step: the camera FIFO must not wait */
        cam_pending_buttons |= buttons_pressed();
    } while ((xTaskGetTickCount() - start) < pdMS_TO_TICKS(CAM_CAPTURE_MS));
    MBWB_CAM_captureCancel();
    const bool ok = (status & (MBWB_CAM_STATUS_CAP_DONE_MASK | errors)) == MBWB_CAM_STATUS_CAP_DONE_MASK &&
                    count == IMG_W * IMG_H / 2U && MBWB_CAM_pixelLevel() == 0U;
    if (cnn_ok) {
        if ((status & MBWB_CAM_STATUS_CAP_DONE_MASK) != 0U) cls_frame_done(status);
        else MBWB_ESPSPI_downscaleStart(false, false);
    }
    if (ok) {
        stream_cls_of[b]  = cls_verdict;            /* this frame's result */
        stream_seq_of[b]  = ++stream_seq;
        stream_len_of[b]  = STREAM_BYTES;
        stream_off_of[b]  = 0U;
        stream_jpeg_of[b] = false;
        stream_full[b]    = true;
    } else {
        stream_cap_bad++;
    }
}

/* Hardware path, every main-loop pass: arm a DS capture, or finish one. */
static void cls_step(void)
{
    if (!cls_armed && stream_wanted() && !jpg_on) {   /* raw stream: frames through the CPU */
        const int b = stream_free_buffer();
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

/* Drain the hardware FIFO as pixels arrive. It holds only a few rows.
 * Publish only complete frames with no size or overflow errors. */
static void cam_preview(void)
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
        cam_pending_buttons |= buttons_pressed();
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

static bool cam_lost;                   /* live-view watchdog, see cam_health_step() */
static void cam_health_restart(u32 delay_ms);

/* Redraw the camera panels after any queued preview frame finishes. */
static void cam_go_live(void)
{
    video_display_wait(&video_display);
    cls_stop();                             /* hardware path: disarm the CNN frame */
    MBWB_CAM_liveStop();                    /* the LCD is ours until liveStart */
    if (cam_speed_moved()) cam_apply_speed();
    cam_cpu_view = CAM_CPU_VIEW;
    cv_on = cnn_ok && lcd_ok && !cam_cpu_view && (switches() & SW_CNN_VIEW) != 0U;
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
    MBWB_BIO_setLEDs((u16)((switches() & SW_MODES) | SW_CAMERA));
    stopwatch_init();
    cam_win_drawn = 0U;                     /* display task idle: safe to clear */
    cam_fps10     = 0U;
    cam_fps_reset = true;
    cam_hw_reset  = true;
    cam_fps_on    = cam_cpu_view;
    sseg_blank(MBWB_SSEG_HI);
    if (!cam_cpu_view && !cv_on && lcd_ok) MBWB_CAM_liveStart((u32)LCD_IMG_X, (u32)LCD_IMG_Y);
    cam_lost = false;
    cam_health_restart(1500U);              /* the first frames after a change */
    cam_state = CAM_LIVE;
}

/*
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
        xil_printf("Camera      no OV5640 on the SCCB bus (chip ID 0x%04x)\r\n", (unsigned)id);
        return false;
    }
    u32 t0 = stopwatch_now();
    int st = MBWB_CAM_ov5640Init(&cfg);
    Str a;
    s_reset(&a); s_ms10(&a, to_ms10(t0, stopwatch_now()));
    xil_printf("Camera      OV5640 (chip ID 0x%04x) set up in %s ms%s\r\n", (unsigned)id, a.buf,
               (st == XST_SUCCESS) ? "" : " - some register writes were not acknowledged");
    if (MBWB_CAM_detectPolarity() != XST_SUCCESS) {
        xil_printf("Camera      no 320x320 frames from the OV5640\r\n");
        cam_print_info();
        (void)MBWB_CAM_ov5640Stream(false);
        return false;
    }
    xil_printf("Camera      320x320 frames arriving (HREF %s, VSYNC %s edge)\r\n",
               (MBWB_CAM_getCtrl() & MBWB_CAM_CTRL_HREF_POL_MASK) ? "active low" : "active high",
               (MBWB_CAM_getCtrl() & MBWB_CAM_CTRL_VSYNC_POL_MASK) ? "falling" : "rising");
    cam_sensor_ok = true;
    return true;
}

/*
 * Live-view watchdog (camera only, not the test bars).  Once a second: PCLK
 * running, the last frame 320x320 and >= CAM_HEALTH_MIN_FRAMES new frames,
 * and on the hardware path >= CAM_HEALTH_MIN_FRAMES of them on the LCD (the
 * camera can be fine while the LCD shows a frozen picture: then the live
 * view is restarted once; a second stall in a row resets the sensor).
 * Two bad seconds in a row (a power dip or a RESET/PWDN glitch resets the
 * sensor to its defaults; a loose wire garbles the sync) -> cam_recover():
 * reset the sensor and set it up again.  If that fails, retry every
 * CAM_RETRY_MS until it works or SW15 goes down.
 */
#define CAM_HEALTH_MIN_FRAMES 5U
#define CAM_RETRY_MS          3000U

static TickType_t cam_health_t;         /* next check */
static bool       cam_health_first;     /* the next check only takes the frame count */
static u32        cam_health_frames, cam_health_lcd, cam_health_bad, cam_recoveries;
static bool       cam_lcd_restarted;    /* the last LCD stall restarted the live view */

static void cam_health_restart(u32 delay_ms)
{
    cam_health_t     = xTaskGetTickCount() + pdMS_TO_TICKS(delay_ms);
    cam_health_first = true;
    cam_health_bad   = 0U;
}

/*
 * The camera stopped delivering good frames (cable, power glitch, sensor
 * lock-up): stop everything that depends on it, set the sensor up again and
 * go live.  If that fails too, show "Camera lost" and let cam_health_step()
 * retry after CAM_RETRY_MS.
 */
static void cam_recover(const char *why)
{
    video_display_wait(&video_display);
    cam_fps_on = false;
    cls_stop();
    MBWB_CAM_captureCancel();
    MBWB_CAM_liveStop();
    cam_recoveries++;
    xil_printf("[camera] %s: resetting and setting up the OV5640 again (recovery %lu)\r\n",
               why, (unsigned long)cam_recoveries);
    if (!cam_lost) cam_print_info();        /* what it looked like (once per loss) */
    if (lcd_ok) {
        MBWB_LCD_fillRect(LCD_IMG_X, LCD_IMG_Y, (s32)IMG_W, (s32)IMG_H, LCD_BG);
        lcd_box(0, LCD_IMG_Y + 120, LCD_W, 40, "Resetting camera", LCD_BUSY, 2U);
        lcd_box(0, LCD_IMG_Y + 160, LCD_W, 20, why, LCD_DIM, 1U);
    }
    (void)MBWB_CAM_ov5640Stream(false);
    cam_lcd_slow = (switches() & SW_LCD_SLOW) != 0U;   /* line time for the setup */
    if (cam_sensor_setup()) {
        cam_lost = false;
        cam_apply_speed_ex(false);
        cam_go_live();
        xil_printf("[camera] recovered: live again\r\n");
        return;
    }
    cam_lost = true;
    xil_printf("[camera] still no good frames: retrying in %lu s (check the JA/JB wires and 3.3V)\r\n",
               (unsigned long)(CAM_RETRY_MS / 1000U));
    if (lcd_ok) lcd_box(0, LCD_IMG_Y + 120, LCD_W, 40, "Camera lost: retrying", LCD_BAD, 2U);
    cam_health_restart(CAM_RETRY_MS);
    cam_health_first = false;               /* retry straight after the wait */
    cam_health_bad   = 1U;
}

static void cam_health_step(void)
{
    MBWB_CAM_Info i;
    Str s;

    if (cam_tp || (s32)(xTaskGetTickCount() - cam_health_t) < 0) return;
    cam_health_t = xTaskGetTickCount() + pdMS_TO_TICKS(1000U);
    MBWB_CAM_getInfo(&i);
    const u32 frames = (i.frames - cam_health_frames) & 0xFFFFU;
    const u32 lcd    = (i.lcd_frames - cam_health_lcd) & 0xFFFFU;
    cam_health_frames = i.frames;
    cam_health_lcd    = i.lcd_frames;
    if (cam_health_first) {
        cam_health_first = false;
        return;
    }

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
        xil_printf("[camera] %lu camera frames but %lu on the LCD in 1 s (cut %lu, skipped %lu, "
                   "live %u, LCD FIFO %lu)\r\n", (unsigned long)frames, (unsigned long)lcd,
                   (unsigned long)i.lcd_cut, (unsigned long)i.lcd_skipped,
                   MBWB_CAM_liveIsOn() ? 1U : 0U,
                   (unsigned long)((Xil_In32(MBWB_LCD_BASEADDR + MBWB_LCD_STATUS_REG) &
                                    MBWB_LCD_STATUS_LEVEL_MASK) >> MBWB_LCD_STATUS_LEVEL_SHIFT));
        if (!cam_lcd_restarted) {
            cam_lcd_restarted = true;
            xil_printf("[camera] LCD frozen: restarting the live view\r\n");
            cam_go_live();                  /* also restarts the watchdog */
            return;
        }
        s_str(&s, "LCD frozen");
    }
    if (s.n == 0U && !cam_lost) {            /* healthy */
        cam_health_bad = 0U;
        cam_lcd_restarted = false;
        return;
    }
    if (s.n == 0U) s_str(&s, "camera lost");
    if (++cam_health_bad >= 2U) cam_recover(s.buf);
}

/* SW15 up: power up / set up the camera (or the test bars) and go live. */
static void cam_enter(void)
{
    xil_printf("\r\n=== camera mode (SW15 up) ===\r\n");
    video_display_wait(&video_display);         /* queued browser video first */
    video_layout = false;
    set_link_status(STATUS_CAMERA);             /* no video while the camera runs */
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
    /* Every entry resets the OV5640 and sets it up from scratch (~0.2 s).
     * Waking it from software standby instead failed about 1 in 10 times on
     * the board (board test): PCLK stopped, or 320x0 frames every 0.2 ms,
     * sometimes a second after the frames had looked right. */
    cam_lcd_slow = (switches() & SW_LCD_SLOW) != 0U;   /* line time for the setup */
    if (!cam_sensor_setup()) {
        xil_printf("Camera      using the test bars\r\n");
    }
    cam_tp = !cam_sensor_ok;
    cam_apply_speed_ex(false);
    sseg_blank(MBWB_SSEG_HI);
    sseg_blank(MBWB_SSEG_LO);
    cam_go_live();
    cam_t_info = xTaskGetTickCount() + pdMS_TO_TICKS(1000U);
    xil_printf("Camera      live, CNN classifying continuously: BTNC freeze + details, BTNL/BTNR zoom, "
               "BTND info, SW15 down for Wi-Fi images\r\n");
}

/* SW15 down: give the LCD and the downscaler back to the Wi-Fi image path. */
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
    if (lcd_ok) MBWB_LCD_setClockDivider((switches() & SW_LCD_SLOW) ? LCD_CLKDIV_SLOW : LCD_CLKDIV);
    cam_state = CAM_OFF;
    cam_pending_buttons = 0U;
    jpeg_stop();
    stream_finish();                            /* a frame part-way out goes out whole */
    stream_full[0] = stream_full[1] = false;
    MBWB_BIO_setLEDs(switches() & SW_MODES);
    video_layout = false;
    set_link_status(STATUS_IDLE);
    lcd_waiting();
    sseg_ready();
    xil_printf("=== Wi-Fi image mode (SW15 down) ===\r\n");
}

/* BTNL (dir < 0) / BTNR (dir > 0): one zoom level out / in, within the
 * levels the current line time allows. */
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
    cls_stop();
    MBWB_CAM_liveStop();                    /* no half-zoomed frame on the LCD */
    const int zst = MBWB_CAM_ov5640SetZoom(cam_zoom);
    xil_printf("[camera] zoom %lu: %lu sensor pixels square\r\n", (unsigned long)cam_zoom,
               (unsigned long)MBWB_CAM_ov5640ZoomSide(cam_zoom));
    cam_frames_resume(zst);
    cam_go_live();
}

/*
 * BTNC: capture the next whole frame to the LCD (frozen there) and the CNN
 * downscaler, start the CNN the moment the frame is in, show the result.
 */
static void cam_capture(void)
{
    video_display_wait(&video_display);
    cls_stop();                             /* hardware path: disarm the CNN frame */
    cam_fps_on = false;                     /* the shot is not live view */
    const u32 index = ++cam_shots;
    const u16 sw = switches();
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

/* Right 7-segment digits in the live view: website viewers. */
#define VW_OFF              (-2)        /* streaming switched off: "0FF" */
#define VW_NONE             (-3)        /* nothing shown yet */
static void sseg_viewers(s32 v)
{
    if (v == VW_OFF) {
        (void)MBWB_SSEG_setAllDigits(MBWB_SSEG_LO, SS_BLANK, MBWB_SSEG_CC_0, MBWB_SSEG_CC_F,
                                     MBWB_SSEG_CC_F, MBWB_SSEG_DP_NONE);
    } else if (v < 0) {                 /* count unknown: "--" */
        (void)MBWB_SSEG_setAllDigits(MBWB_SSEG_LO, SS_BLANK, SS_BLANK, MBWB_SSEG_CC_SEGg,
                                     MBWB_SSEG_CC_SEGg, MBWB_SSEG_DP_NONE);
    } else {
        MBWB_SSEG_charcodes_t d[4];
        u32 n = (u32)v > 9999U ? 9999U : (u32)v;
        for (u32 i = 0; i < 4U; i++) {
            d[i] = (n == 0U && i > 0U) ? SS_BLANK : (MBWB_SSEG_charcodes_t)(n % 10U);
            n /= 10U;
        }
        (void)MBWB_SSEG_setAllDigits(MBWB_SSEG_LO, d[3], d[2], d[1], d[0], MBWB_SSEG_DP_NONE);
    }
}

/* Camera mode: STATUS_CAM_STREAM follows SW14 (down = streaming allowed);
 * RGB LEDs green = streaming allowed, red = someone is watching, off
 * otherwise; the right digits show the viewer count. */
static u32 rgb_now = 0xFFFFFFFFU;       /* RGB LED value set last */
static s32 vw_shown = VW_NONE, vw_said = VW_NONE;
static void stream_status_step(void)
{
    const bool allowed = cam_state != CAM_OFF && cam_periph_ok && !cam_refused &&
                         (switches() & SW_NO_STREAM) == 0U;
    if (cam_state != CAM_OFF) {
        const u16 want = (u16)(STATUS_CAMERA | (allowed ? STATUS_CAM_STREAM : 0U));
        if (link_status != want) set_link_status(want);
    }
    if (!allowed) {                 /* SW14 up: captured frames not started are dropped */
        for (int i = 0; i < 2; i++) if (i != stx_buf) stream_full[i] = false;
    }
    const bool watched = allowed && stream_req &&
                         (xTaskGetTickCount() - stream_req_t) < pdMS_TO_TICKS(STREAM_KEEP_MS);
    const u32 v = !allowed ? MBWB_BIO_RGB_OFF :
                  watched  ? MBWB_BIO_RGB_VALUE(1U, 96U, 0U, 0U) : MBWB_BIO_RGB_VALUE(1U, 0U, 96U, 0U);
    if (v != rgb_now) {
        rgb_now = v;
        MBWB_BIO_setRGB(MBWB_BIO_RGB1, v);
        MBWB_BIO_setRGB(MBWB_BIO_RGB2, v);
    }
    const s32 viewers = !allowed ? VW_OFF : !watched ? 0 : stream_viewers;
    if (cam_state != CAM_LIVE) {
        vw_shown = VW_NONE;             /* shot timings there: redraw when live */
    } else if (viewers != vw_shown) {
        vw_shown = viewers;
        sseg_viewers(viewers);
    }
    if (cam_state == CAM_OFF) {
        vw_said = VW_NONE;
    } else if (viewers != vw_said) {
        vw_said = viewers;
        if (viewers == VW_OFF) xil_printf("[stream] off (SW14 up)\r\n");
        else xil_printf("[stream] viewers %ld\r\n", (long)viewers);
    }
}

/* One step of camera mode: buttons, result hold, console report. */

static void cam_step(void)
{
    const u8 p = buttons_pressed() | cam_pending_buttons;
    cam_pending_buttons = 0U;

    if (cam_t_info != 0U && (s32)(xTaskGetTickCount() - cam_t_info) >= 0) {
        cam_t_info = 0U;
        cam_print_info();
    }
    if (cam_state == CAM_LIVE) {
        cam_health_step();                  /* may reset + set up the camera again */
        if (p & BTN_C)      cam_capture();
        else if (p & BTN_L) cam_zoom_step(-1);
        else if (p & BTN_R) cam_zoom_step(+1);
        else if (p & BTN_D) cam_print_info();
        else if (((switches() & SW_CNN_VIEW) != 0U) != cv_on && cnn_ok && lcd_ok) {
            xil_printf("[camera] %s\r\n", cv_on ? "camera view (SW4 down)" : "what the CNN sees (SW4 up)");
            cam_go_live();
        } else if (cam_speed_moved()) {
            video_display_wait(&video_display);
            cls_stop();
            MBWB_CAM_liveStop();
            cam_apply_speed();              /* SW13 moved: LCD clock + camera lines */
            xil_printf("[camera] LCD %s MHz, %lu us camera lines, zoom %lu\r\n", cam_lcd_mhz(),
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

/*
 * Board test hooks (scripts/board_test/board_test.py runs every feature
 * without anyone at the board).  Commands on the console UART, one per line:
 *   @sw XXXX   the switches read as hex XXXX (all 16) until "@sw -"
 *   @btn C     one press of a button: C, U, D, L or R (camera mode)
 *   @state     one line: mode, switches, zoom, fps, CNN, stream, viewers ...
 * Each is answered with one line starting with '@'.  The UART Lite RX FIFO
 * holds 16 characters and is read between main-loop steps (a photo or a
 * camera capture can take a while), so the script sends one command at a
 * time and waits for its answer.
 */
#ifndef XPAR_AXI_UARTLITE_0_BASEADDR
#define XPAR_AXI_UARTLITE_0_BASEADDR 0x40600000U
#endif
#define CON_RX              (XPAR_AXI_UARTLITE_0_BASEADDR + 0x0U)
#define CON_STAT            (XPAR_AXI_UARTLITE_0_BASEADDR + 0x8U)
#define CON_RX_VALID        0x01U
#define CON_OVERRUN         0x20U       /* characters were lost (cleared by reading STAT) */

static void test_state(void)
{
    const char *st = cam_state == CAM_OFF ? "wifi" : cam_state == CAM_LIVE ? "live" : "result";
    const char *cls = cls_verdict == -2 ? "-" : cls_verdict < 0 ? "none" : class_names[cls_verdict];
    const bool allowed = cam_state != CAM_OFF && cam_periph_ok && !cam_refused &&
                         (switches() & SW_NO_STREAM) == 0U;
    const char *rgb = rgb_now == MBWB_BIO_RGB_OFF ? "off" : (rgb_now & 0xFF00U) ? "green" :
                      (rgb_now & 0xFF0000U) ? "red" : "?";
    xil_printf("@state mode=%s sw=%04x zoom=%lu max=%lu lcd=%s fps10=%lu view=%s cls=%s rate10=%lu "
               "res=%lu fail=%lu stream=%s viewers=%ld shown=%ld rgb=%s seq=%lu sent=%lu abort=%lu "
               "capbad=%lu shots=%lu recov=%lu redo=%lu tp=%u cnn=%u jpg=%s jq=%lu jframes=%lu jdrop=%lu jbad=%lu jresync=%lu\r\n",
               st, (unsigned)switches(), (unsigned long)cam_zoom, (unsigned long)cam_max_zoom(),
               cam_lcd_mhz(), (unsigned long)cam_fps10, cv_on ? "cnn" : "camera", cls,
               (unsigned long)cls_rate10, (unsigned long)cls_results, (unsigned long)cls_fails,
               allowed ? (stream_wanted() ? "watched" : "on") : "off", (long)stream_viewers,
               (long)vw_shown, rgb, (unsigned long)stream_seq, (unsigned long)stream_sent,
               (unsigned long)stream_aborts, (unsigned long)stream_cap_bad, (unsigned long)cam_shots,
               (unsigned long)cam_recoveries, (unsigned long)cam_wake_redo, cam_tp ? 1U : 0U, cnn_ok ? 1U : 0U,
               !jpg_hw ? "none" : jpg_on ? "on" : stream_hw_jpeg() ? "ready" : "raw",
               (unsigned long)stream_quality, (unsigned long)jpg_frames, (unsigned long)jpg_drops, (unsigned long)jpg_bad,
               (unsigned long)jpg_resyncs);
}

/*
 * One board-test console command (the leading '@' already removed):
 *   "sw XXXX"  override the switches with hex XXXX ("sw -" back to the board)
 *   "btn C"    press button C, U, D, L or R for one read (camera mode only)
 *   "state"    print the application state for scripts/board_test
 * Replies start with "@ok" / "@err" (or "@state") so the test script can
 * parse them.
 */
static void test_command(const char *c)
{
    if (c[0] == 's' && c[1] == 'w' && c[2] == ' ') {
        if (c[3] == '-') {
            test_sw_on = false;
            xil_printf("@ok sw board %04x\r\n", (unsigned)MBWB_BIO_getSwitches());
            return;
        }
        u32 v = 0U, n = 0U;
        for (const char *p = c + 3; *p != '\0'; p++, n++) {
            const char h = *p;
            const u32 d = (h >= '0' && h <= '9') ? (u32)(h - '0') : (h >= 'a' && h <= 'f') ? (u32)(h - 'a' + 10) :
                          (h >= 'A' && h <= 'F') ? (u32)(h - 'A' + 10) : 16U;
            if (d > 15U || n >= 4U) { xil_printf("@err sw %s\r\n", c + 3); return; }
            v = (v << 4) | d;
        }
        if (n == 0U) { xil_printf("@err sw\r\n"); return; }
        test_sw = (u16)v;
        test_sw_on = true;
        xil_printf("@ok sw %04x\r\n", (unsigned)test_sw);
        return;
    }
    if (c[0] == 'b' && c[1] == 't' && c[2] == 'n' && c[3] == ' ') {
        const u8 b = c[4] == 'C' ? BTN_C : c[4] == 'U' ? BTN_U : c[4] == 'D' ? BTN_D :
                     c[4] == 'L' ? BTN_L : c[4] == 'R' ? BTN_R : 0U;
        if (b == 0U || cam_state == CAM_OFF) { xil_printf("@err btn %s\r\n", c + 4); return; }
        test_btn = b;
        xil_printf("@ok btn %c\r\n", c[4]);
        return;
    }
    if (!strcmp(c, "state")) { test_state(); return; }
    xil_printf("@err unknown %s\r\n", c);
}

/* Collect console characters; a line that starts with '@' is a command. */
static void test_console_step(void)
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
            if (lost && n > 0U) xil_printf("@err lost characters\r\n");
            else if (n > 1U && line[0] == '@') test_command(line + 1);
            n = 0U;
            lost = false;
        } else if (n < sizeof line - 1U) {
            line[n++] = ch;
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
    scheduler_running = true;           /* caches_enable/disable: patch the other tasks too */
    xil_printf("\r\n=== final_application: Wi-Fi photos + browser video + OV5640 camera -> LCD + CNN ===\r\n");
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
    if (jpeg_ok) caps |= STATUS_JPEG | STATUS_JPEG_VIDEO;
    xil_printf("JPEG        %s\r\n", jpeg_ok ? "hardware decoder present" : "no decoder in this bitstream");
    set_link_status(STATUS_IDLE);
    (void)MBWB_SSEG_initialize(MBWB_SSEG_BASEADDR);
    sseg_ready();

    /* Camera peripheral: camera held in reset, XCLK off until camera mode. */
    cam_periph_ok = MBWB_CAM_initialize(MBWB_CAM_BASEADDR) == XST_SUCCESS;
    jpg_hw = cam_periph_ok && MBWB_CAM_jpegAvailable();
    xil_printf("Camera      %s\r\n", cam_periph_ok ? "peripheral ok (SW15 up: camera mode)"
                                                   : "no camera peripheral in this bitstream");
    reply("FPGA image app ready\r\n");
    xil_printf("ESP32 link  ready - type /img all in the ESP32 serial monitor\r\n");

    for (;;) {
        test_console_step();
        /* SW15: camera mode or Wi-Fi images (checked between images) */
        const bool cam_wanted = (switches() & SW_CAMERA) != 0U;
        if (cam_wanted && cam_state == CAM_OFF && !cam_refused) cam_enter();
        else if (!cam_wanted && cam_state != CAM_OFF) cam_leave();
        if (!cam_wanted) cam_refused = false;
        if (cam_state != CAM_OFF) cam_step();

        stream_status_step();
        jpeg_control();
        stream_pump();

        if (MBWB_ESPSPI_getMailbox(&mailbox)) {
            if (MBOX_CMD(mailbox) == MBOX_STREAM) {
                if (mailbox & MBOX_STREAM_COUNT) {
                    stream_viewers = (s32)(mailbox & 0xFFFFU);
                    stream_req     = stream_viewers > 0;    /* 0: the last viewer left */
                    const u32 q = MBOX_STREAM_QUALITY(mailbox);
                    if (q >= 1U && q <= 100U) stream_quality = q; /* 0: older ESP32 firmware */
                } else {
                    stream_viewers = -1;                    /* older ESP32 firmware */
                    stream_req     = true;
                }
                stream_req_t = xTaskGetTickCount();
                continue;
            }
            if (MBOX_CMD(mailbox) == MBOX_TXTEST) {
                tx_test(mailbox & 0x00FFFFFFU);
                continue;
            }
            if (MBOX_CMD(mailbox) == MBOX_IMAGE && cam_state != CAM_OFF) {
                xil_printf("[mailbox] 0x%08x image refused: camera mode (SW15 up)\r\n", (unsigned)mailbox);
                reply("IMAGE error camera mode\r\n");
                continue;
            }
            if (MBOX_CMD(mailbox) == MBOX_IMAGE) {
                /* Low mailbox byte = pixel depth.  The original sender leaves
                 * it 0 (RGB565); unsupported values start no receive. */
                u32 depth = mailbox & 0xFFU;
                const u32 label = (mailbox >> 8) & 0xFFU;
                /* Label 0xFF = browser video: JPEG, RGB565 + CRC trailer
                 * (0x80) or plain RGB565 (0 / 16). */
                if (label == VIDEO_LABEL &&
                    ((depth == MBOX_FMT_JPEG && jpeg_ok) || depth == VIDEO_DEPTH || depth == 0U || depth == 16U)) {
                    receive_video((mailbox >> 16) & 0xFFU, depth == MBOX_FMT_JPEG,
                                  depth == MBOX_FMT_JPEG || depth == VIDEO_DEPTH);
                    continue;
                }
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

        /* Streaming, or browser video in the last 0.5 s: no 10 ms sleep (it
         * delayed each video mailbox by ~5 ms on average). */
        if (stx_buf >= 0 || jpg_on || (stream_wanted() && stream_free_buffer() >= 0) ||
            (xTaskGetTickCount() - video_last_tick) < pdMS_TO_TICKS(500)) taskYIELD();
        else if (n == 0U) vTaskDelay(1);
    }
}

/*
 * Turn on the MicroBlaze caches when the hardware has them (the DDR2 build:
 * program memory in DDR2 at 0x8800_0000, 8 KB I- and D-cache).  Nothing in the
 * FreeRTOS BSP does this, and without it every fetch and load goes to DDR2
 * uncached (~50x slower).  Peripherals are outside the cacheable range, so
 * register accesses are unaffected.  On the BRAM-only build this is a no-op.
 */
/*
 * SW3 turns the caches off for every task, not just this one.  The MSR's
 * cache-enable bits (ICE, DCE) belong to each task: the FreeRTOS MicroBlaze
 * port saves the MSR in every task's context and restores it on each switch
 * (portasm.S, portMSR_OFFSET).  Changing them in the image task alone left
 * the display and idle tasks, and every interrupt that hit them, running
 * with the caches on: kernel data written back-and-forth through a cache
 * that the image task then ignored or invalidated.  The board test caught
 * it (SW3 up for one photo, down again: the app crashed into a restart
 * loop).  So the change is made with interrupts off (a tick between
 * Xil_DCacheDisable's write-back and invalidate would also lose data), and
 * the other tasks' saved MSRs get the same bits.
 */
#if (defined(XPAR_MICROBLAZE_USE_ICACHE) && (XPAR_MICROBLAZE_USE_ICACHE != 0)) || \
    (defined(XPAR_MICROBLAZE_USE_DCACHE) && (XPAR_MICROBLAZE_USE_DCACHE != 0))
#include "mb_interface.h"
#define PORT_MSR_OFFSET     128U        /* portasm.S, 32-bit MicroBlaze */
#define MSR_ICE             0x20U
#define MSR_DCE             0x80U
#define CACHE_TASKS_MAX     8U
static TaskStatus_t cache_tasks[CACHE_TASKS_MAX];
static UBaseType_t  cache_task_n;
/* Before interrupts go off (uxTaskGetSystemState suspends the scheduler). */
static void cache_tasks_collect(void)
{
    cache_task_n = scheduler_running ? uxTaskGetSystemState(cache_tasks, CACHE_TASKS_MAX, NULL) : 0U;
}
/* Interrupts off: every other task's saved MSR gets these cache bits. */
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

/* SW3 down: instruction and data caches on (invalidate first so no stale
 * lines are used).  caches_disable() flushes the data cache before turning
 * it off, so DDR2 holds everything the CPU wrote. */
static void caches_enable(void)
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

/* SW6 up: both caches off (the D-cache is flushed first). */
static void caches_disable(void)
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

/*
 * Entry point: caches on, CNN interrupt masked, frame-buffer queues created,
 * then two FreeRTOS tasks of equal priority:
 *   display_task  draws frames handed over through video_display
 *   image_task    everything else: peripheral setup, the ESP32 link, the
 *                 camera, the CNN, the switches and the console
 * vTaskStartScheduler() does not return unless FreeRTOS runs out of memory.
 */
int main(void)
{
    caches_enable();

    /* CNN interrupt off until the handler is installed. */
    MBWB_CNN_Write(CNN_IRQ_ENABLE, 0U);
    MBWB_CNN_Write(CNN_IRQ_STATUS, 3U);
    u16 *const buffers[DISPLAY_FRAMES] = { frames[0], frames[1], frames[2], frames[3] };
    if (!video_display_init_n(&video_display, buffers, DISPLAY_FRAMES, DISPLAY_WAITING)) return 1;
    if (xTaskCreate(display_task, "display", 1024, NULL, tskIDLE_PRIORITY + 2, NULL) != pdPASS ||
        xTaskCreate(image_task, "image", 1024, NULL, tskIDLE_PRIORITY + 2, NULL) != pdPASS) return 1;
    vTaskStartScheduler();
    return 2;
}
