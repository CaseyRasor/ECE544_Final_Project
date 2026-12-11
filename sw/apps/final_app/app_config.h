/**
 * @file    app_config.h
 * @brief   Constants of the final application: tasks, switches, buttons, LCD
 *          layout, ESP32 protocol, camera timing.
 *
 * @author    Casey Rasor and Claude
 * @copyright Copyright (c) 2026 Casey Rasor
 * @license   MIT
 *
 * @date    10-Dec-2026
 * @version 1.0
 *
 * @detail
 * Nothing in here allocates memory or generates code: it is included by every
 * file of the application (see app.h for the shared state and functions).
 */
/* SPDX-License-Identifier: MIT */
#ifndef APP_CONFIG_H
#define APP_CONFIG_H

#include "FreeRTOS.h"
#include "MBWB_CNN.h"
#include "MBWB_LCD.h"
#include "xparameters.h"

/* -------------------------------------------------------------------------- */
/*  FreeRTOS tasks: name (<= 9 characters), stack (words), priority           */
/* -------------------------------------------------------------------------- */
/*
 *   priority  task      file              owns / does
 *   idle+4    BoardIo   boardio_task.c    board I/O interrupt -> buttons and switches
 *   idle+3    Cnn       cnn_task.c        the hardware CNN (start, interrupt, result)
 *   idle+3    Console   console_task.c    board-test commands (@sw, @btn, @state, @tasks)
 *   idle+3    Watchdog  watchdog_task.c   camera live-view health check, once a second
 *   idle+2    Link      link_task.c       the ESP32 link: mailbox interrupt, photos, video
 *   idle+2    Camera    camera_task.c     camera mode: live view, live CNN, capture, zoom
 *   idle+2    Stream    stream_task.c     camera frames to the website viewers (TX FIFO)
 *   idle+2    Display   display_task.c    the LCD frame queue (video frames, CNN view)
 *
 * The idle+3/+4 tasks block almost all the time and run for microseconds
 * when they wake.  The idle+2 tasks are the busy ones; they share the CPU by
 * time slicing and taskYIELD().
 */
#define BOARDIO_TASK_NAME       "boardio"
#define BOARDIO_STACK_SIZE      384U
#define BOARDIO_PRIORITY        (tskIDLE_PRIORITY + 4U)

#define CNN_TASK_NAME           "cnn"
#define CNN_STACK_SIZE          384U
#define CNN_PRIORITY            (tskIDLE_PRIORITY + 3U)

#define CONSOLE_TASK_NAME       "console"
#define CONSOLE_STACK_SIZE      512U
#define CONSOLE_PRIORITY        (tskIDLE_PRIORITY + 3U)
#define CONSOLE_POLL_MS         10U     /* the UART Lite holds 16 characters */

#define WATCHDOG_TASK_NAME      "watchdog"
#define WATCHDOG_STACK_SIZE     512U
#define WATCHDOG_PRIORITY       (tskIDLE_PRIORITY + 3U)
#define WATCHDOG_POLL_MS        100U

#define LINK_TASK_NAME          "link"
#define LINK_STACK_SIZE         1024U   /* photos, software CNN and JPEG */
#define LINK_PRIORITY           (tskIDLE_PRIORITY + 2U)
#define LINK_POLL_MS            10U     /* ESP32 text and errors; mailboxes interrupt */

#define CAMERA_TASK_NAME        "camera"
#define CAMERA_STACK_SIZE       1024U   /* shots: software CNN */
#define CAMERA_PRIORITY         (tskIDLE_PRIORITY + 2U)

#define STREAM_TASK_NAME        "stream"
#define STREAM_STACK_SIZE       512U
#define STREAM_PRIORITY         (tskIDLE_PRIORITY + 2U)

#define DISPLAY_TASK_NAME       "display"
#define DISPLAY_STACK_SIZE      1024U
#define DISPLAY_PRIORITY        (tskIDLE_PRIORITY + 2U)

/* Queue lengths */
#define MAILBOX_QUEUE_LENGTH    8U      /* ESP32 mailbox words, from the link ISR */
#define BUTTON_QUEUE_LENGTH     8U      /* button presses, from BoardIoTask */
#define CAMERA_REQUEST_LENGTH   2U      /* watchdog -> camera task */

/* -------------------------------------------------------------------------- */
/*  Images                                                                    */
/* -------------------------------------------------------------------------- */
#define IMAGE_HOLD_MS       3000U       /* how long each result stays up */
#define IMAGE_TIMEOUT_MS    2000U       /* give up if no data arrives for this long */
#define CNN_TIMEOUT_MS      3000U

#define IMG_W               320U
#define IMG_H               320U
#define IMG_ROW_BYTES       (IMG_W * 3U)                    /* maximum: RGB888 */
#define CNN_W               CNN_INPUT_WIDTH
#define AREA_GROUP          5U

/* RGB565 frames in DDR2: one on the LCD, one being received, two waiting
 * their turn (browser video is paced, see video_pace() in display_task.c) */
#define DISPLAY_FRAMES      4U
#define DISPLAY_WAITING     2U

/* -------------------------------------------------------------------------- */
/*  LCD                                                                       */
/* -------------------------------------------------------------------------- */
/* Portrait: the landscape-flipped picture the other apps use, turned 90
 * degrees clockwise.  If the screen is upside down, use
 * MBWB_LCD_ROTATION_PORTRAIT_FLIPPED. */
#define LCD_ROTATION        MBWB_LCD_ROTATION_PORTRAIT_FLIPPED  /* LCD on JC, mounted turned 180 (2026-12-04) */
/* LCD SPI clock = 100 MHz / (2 * (DIV + 1)): 0 = 50 MHz, 1 = 25 MHz.
 * A 320x320 image is 1.64 Mbit: 33 ms at 50 MHz, 66 ms at 25 MHz. */
#define LCD_CLKDIV          0U          /* 50 MHz (wb_lcd v1.4's fastest) */
#define LCD_CLKDIV_SLOW     1U          /* SW13 up: 25 MHz */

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

/* -------------------------------------------------------------------------- */
/*  Switches and buttons                                                      */
/* -------------------------------------------------------------------------- */
/* Demo switches (see README.md): up = the slow version, or the option on. */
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

/* Pushbuttons (MBWB_BIO_getButtons: {BTNC, BTNU, BTND, BTNL, BTNR}) */
#define BTN_R               0x01U
#define BTN_L               0x02U
#define BTN_D               0x04U
#define BTN_U               0x08U
#define BTN_C               0x10U
#define BTN_ALL             0x1FU
#define BTN_LOCKOUT_MS      200U        /* ignore bounces after a press */

/* Board I/O interrupt: IRQ_ENABLE and IRQ_STATUS use BOARD_IN's bit positions
 * (as in the FreeRTOS demo app): buttons [31:27], switches [15:0]. */
#define BOARDIO_BUTTON_IRQ_MASK 0xF8000000U
#define BOARDIO_SWITCH_IRQ_MASK 0x0000FFFFU
#define BOARDIO_INPUT_IRQ_MASK  (BOARDIO_BUTTON_IRQ_MASK | BOARDIO_SWITCH_IRQ_MASK)
#define BOARDIO_POLL_MS         50U     /* also read the inputs this often (no IRQ: still works) */

/* -------------------------------------------------------------------------- */
/*  ESP32 link (must match PlatformIO/ESP32_bridge/src/main.c and             */
/*  PlatformIO/ESP32-image-uploader/src/SpiLink.cpp)                          */
/* -------------------------------------------------------------------------- */
#define STATUS_READY        0x0001U
#define STATUS_JPEG_VIDEO   0x0002U         /* JPEG frames may carry the video label */
#define STATUS_IMAGE        0x0004U
#define STATUS_RGB888       0x0008U         /* capability, always advertised */
#define STATUS_QUAD         0x0010U         /* ESP32 may send quad writes (v2.0) */
#define STATUS_JPEG         0x0020U         /* capability: hardware JPEG decoder (v2.2) */
#define STATUS_VIDEO        0x0040U         /* RGB565 with the live-video label */
#define STATUS_PIPELINE     0x0080U         /* video CRC trailer and LCD counter */
/* Camera mode with SW14 down: frames may be streamed to the website.  Bit 8
 * is the LCD counter's while STATUS_PIPELINE is set, so only without it. */
#define STATUS_CAM_STREAM   0x0100U
/* Status word between images: Wi-Fi mode advertises video, camera mode not. */
#define STATUS_IDLE         (STATUS_READY | link_caps | STATUS_VIDEO | STATUS_PIPELINE)
#define STATUS_CAMERA       (STATUS_READY | link_caps)

#define MBOX_CMD(w)         ((w) >> 24)
#define MBOX_IMAGE          0x02U
#define MBOX_TXTEST         0x03U           /* 0x03NNNNNN: send N test bytes to the ESP32 */
#define MBOX_STREAM         0x04U           /* 0x04......: website viewers: camera frames for 2 s */
#define MBOX_STREAM_COUNT   0x00800000U     /* 0x0480NNNN: ... and there are NNNN viewers (0: stop) */
#define MBOX_STREAM_QUALITY(w) (((w) >> 16) & 0x7FU)  /* 0x048QNNNN: Q = JPEG quality 1-100 (0: keep) */
#define MBOX_FMT_JPEG       0x4AU           /* mailbox DD for a JPEG stream ('J') */
#define JPEG_MAGIC          0x4745504AU     /* "JPEG" as read by ESP_RXDATA32 */
#define JPEG_MAX_BYTES      (IMG_W * IMG_H * 3U)
#define VIDEO_LABEL         0xFFU
#define VIDEO_DEPTH         0x80U           /* RGB565 with CRC trailer */
#define VIDEO_CRC_RESIDUE   0x2144DF1CU     /* CRC-32 of data + its little-endian CRC */
#define VIDEO_PACE_RESET_MS 250U

/* Camera stream to the website (stream_task.c) */
#define STREAM_BYTES        (IMG_W * IMG_H * 2U)
#define STREAM_KEEP_MS      2000U
#define STREAM_QUALITY      70U             /* hardware JPEG quality until the ESP32 sends one */
#define STREAM_PUMP_MS      4U
#define STREAM_IDLE_US      1000U

/* -------------------------------------------------------------------------- */
/*  Camera mode                                                               */
/* -------------------------------------------------------------------------- */
#define CAM_CPU_VIEW        false       /* live view through the CPU (no switch any more) */
#define CAM_HOLD_MS         5000U       /* result on screen, then back to live */
#define CAM_CAPTURE_MS      300U        /* a capture waits <= 1 frame, then takes 1 */
/* Live classification: the network has no "nothing" class, so "No animal
 * detected" means even the best of the four int8 scores is below this. */
#define CAM_NO_ANIMAL_SCORE (-30)
#define CAM_CLS_DRAW_MS     500U        /* redraw changed scores at most this often */
#define CAM_ZOOM_DEFAULT    1U          /* 1536 sensor pixels square */
#define CAM_FLIP            true        /* image orientation (0x3820/0x3821) */
#define CAM_MIRROR          false
/* LCD SPI clock and camera line period: 50 MHz SCLK (32.8 ms per frame)
 * and 116 us camera lines: ~25 fps. */
#define CAM_LCD_CLKDIV      MBWB_LCD_CLKDIV_50MHZ
#define CAM_LINE_US         116U
#define CAM_LCD_CLKDIV_SLOW 1U          /* SW13 up: 25 MHz (65.6 ms per frame) */
#define CAM_LINE_US_SLOW    232U        /* ... with 232 us camera lines */
/* Built-in test bars: PCLK 12.5 MHz, 640 data + hblank PCLKs per line */
#define CAM_TP_PCLKDIV      3U
#define CAM_TP_HBLANK       760U        /* 112 us lines: 27 fps */
#define CAM_TP_HBLANK_SLOW  2260U       /* 232 us lines: 13 fps (SW13 up) */
#define CAM_TP_VBLANK       8U
#define CAM_JOB             0xFFU       /* DisplayFrame.cls of a camera picture */
/* Live-view watchdog (watchdog_task.c) */
#define CAM_HEALTH_MIN_FRAMES 5U
#define CAM_RETRY_MS          3000U

/* -------------------------------------------------------------------------- */
/*  Stopwatch: AXI timer 0, counter 1                                         */
/* -------------------------------------------------------------------------- */
/*
 * Counting up and wrapping (42.9 s at 100 MHz).  The xiltimer BSP library
 * owns counter 0 of both timers: timer 0 is its sleep/usleep timer and
 * timer 1 drives the FreeRTOS tick, so neither of those may be reprogrammed.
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

/* Console UART (board-test commands, console_task.c) */
#ifndef XPAR_AXI_UARTLITE_0_BASEADDR
#define XPAR_AXI_UARTLITE_0_BASEADDR 0x40600000U
#endif
#define CON_RX              (XPAR_AXI_UARTLITE_0_BASEADDR + 0x0U)
#define CON_STAT            (XPAR_AXI_UARTLITE_0_BASEADDR + 0x8U)
#define CON_RX_VALID        0x01U
#define CON_OVERRUN         0x20U       /* characters were lost (cleared by reading STAT) */

#endif /* APP_CONFIG_H */
