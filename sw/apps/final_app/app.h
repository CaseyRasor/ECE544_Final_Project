/**
 * @file    app.h
 * @brief   Shared declarations of the final application: FreeRTOS objects,
 *          state and functions.
 *
 * @author    Casey Rasor and Claude
 * @copyright Copyright (c) 2026 Casey Rasor
 * @license   MIT
 *
 * @date    10-Dec-2026
 * @version 1.0
 *
 * @detail
 * Every .c file of the application includes this header.  Each block below
 * is headed by the file that defines it; the other files only call its
 * functions or read its state (comments say who may write what).
 * README.md in this folder has the overview: the tasks, the interrupts and
 * how they talk to each other.
 */
/* SPDX-License-Identifier: MIT */
#ifndef APP_H
#define APP_H

#include <stdbool.h>
#include "FreeRTOS.h"
#include "queue.h"
#include "semphr.h"
#include "task.h"
#include "video_display.h"
#include "MBWB_SSEG.h"
#include "xil_io.h"
#include "xil_types.h"
#include "app_config.h"

/* -------------------------------------------------------------------------- */
/*  app_main.c: start-up, FreeRTOS objects, the peripherals found             */
/* -------------------------------------------------------------------------- */

/* Task handles (for task notifications) */
extern TaskHandle_t gBoardIoTask, gCnnTask, gConsoleTask, gWatchdogTask;
extern TaskHandle_t gLinkTask, gCameraTask, gStreamTask, gDisplayTask;

/* Interrupt -> task */
extern SemaphoreHandle_t gBoardIoSemaphore;   /* binary: board I/O ISR -> BoardIoTask */
extern QueueHandle_t     gMailboxQueue;       /* u32: ESP32 link ISR (mailbox) -> LinkTask */
/* (the CNN ISR notifies CnnTask directly: vTaskNotifyGiveFromISR) */

/* Task -> task */
extern QueueHandle_t gButtonQueue;            /* u8 button presses: BoardIoTask -> CameraTask */
extern QueueHandle_t gCnnRequestQueue;        /* CnnRequest: Link/Camera -> CnnTask */
extern QueueHandle_t gCnnResultQueue;         /* CnnResult:  CnnTask -> Link/Camera */
extern QueueHandle_t gCameraRequestQueue;     /* CamRequest: WatchdogTask -> CameraTask */

/* Mutexes */
extern SemaphoreHandle_t gConsoleMutex;       /* recursive: one task's console lines at a time */
extern SemaphoreHandle_t gSsegMutex;          /* the 7-segment display (as in the demo app) */
extern SemaphoreHandle_t gStreamMutex;        /* recursive: the ESP32 TX FIFO + stream buffers */
extern SemaphoreHandle_t gPipelineMutex;      /* the image pipeline: LCD image area, the link's
                                                 downscaler, the CNN input.  Held by LinkTask for
                                                 one photo / video frame, by CameraTask for all
                                                 of camera mode. */

/* Peripherals found at start-up (written once, before the scheduler starts) */
extern bool lcd_ok, cnn_ok, esp_ok, jpeg_ok, cam_periph_ok, jpg_hw;

/* -------------------------------------------------------------------------- */
/*  app_util.c: strings, stopwatch, CRC-32, console output, caches            */
/* -------------------------------------------------------------------------- */

extern const char *const class_names[4];

/* Small string builder (no snprintf in the build) */
typedef struct { char buf[64]; u32 n; } Str;
void s_reset(Str *s);
void s_str(Str *s, const char *t);
void s_uint(Str *s, u32 v);
void s_int(Str *s, s32 v);
void s_hex8(Str *s, u32 v);
void s_ms10(Str *s, u32 tenths);          /* tenths of a ms: 5234 -> "523.4" */

/* Stopwatch: AXI timer 0 counter 1, SW_HZ counts per second */
void stopwatch_init(void);
static inline u32 stopwatch_now(void) { return Xil_In32(SW_BASE + TMR_TCR1); }
u32  to_ms10(u32 from, u32 to);           /* elapsed counts -> 0.1 ms */

/* CRC-32 (zlib) in software, and the RGB565 -> 8-bit channel tables */
extern u8 exp5[32], exp6[64];
void crc_init(void);
u32  crc_update_words(u32 crc, const u32 *w, u32 n);
u32  crc_update_bytes(u32 crc, const u8 *p, u32 n);

/* Console: xil_printf under gConsoleMutex, so lines from different tasks
 * never mix.  Console_Lock()/Unlock() keep a line built from several calls
 * together. */
void Console_Printf(const char *fmt, ...);
void Console_Lock(void);
void Console_Unlock(void);

/* MicroBlaze caches (SW3): every task's saved MSR is changed too */
extern bool caches_on;
void caches_enable(void);
void caches_disable(void);
void caches_apply(bool on);               /* enable/disable if not already so */

/* -------------------------------------------------------------------------- */
/*  boardio_task.c: BoardIoTask, buttons, switches, LEDs, 7-segment display    */
/* -------------------------------------------------------------------------- */

void BoardIoTask(void *unused);
u16  BoardIo_Switches(void);              /* the switches (or the console's "@sw") */
u8   BoardIo_TakeButtons(void);           /* presses since the last call (BTN_*) */
void BoardIo_DropButtons(void);
void BoardIo_TestSwitches(bool on, u16 value);    /* console "@sw XXXX" / "@sw -" */
void BoardIo_TestPress(u8 button);                /* console "@btn X" */
void BoardIo_SetLeds(u16 value);
void BoardIo_SetRgb(u32 value);           /* both RGB LEDs */

/* 7-segment display (each call takes gSsegMutex) */
#define VW_OFF              (-2)          /* sseg_viewers: streaming switched off, "0FF" */
#define VW_NONE             (-3)          /* nothing shown yet */
void sseg_ready(void);                    /* "rEAd4" */
void sseg_err(MBWB_SSEG_banks_t bank);    /* " Err" */
void sseg_blank(MBWB_SSEG_banks_t bank);
void sseg_ms10(MBWB_SSEG_banks_t bank, u32 ms10);
void sseg_viewers(s32 v);                 /* right digits: website viewers */

/* -------------------------------------------------------------------------- */
/*  console_task.c: ConsoleTask (board-test commands on the UART)              */
/* -------------------------------------------------------------------------- */

void ConsoleTask(void *unused);

/* -------------------------------------------------------------------------- */
/*  display_task.c: LCD drawing helpers and DisplayTask (the frame queue)          */
/* -------------------------------------------------------------------------- */

extern u16 frames[DISPLAY_FRAMES][IMG_W * IMG_H];
extern u16 *frame;                        /* the frame being received (photos: frames[0]) */
extern VideoDisplay video_display;        /* free buffers + frames waiting for DisplayTask */
extern bool video_layout;                 /* the LCD shows the video panels */
extern u8   displayed_count;              /* video frames finished on the LCD (USER[15:8]) */

void DisplayTask(void *unused);
void lcd_box(s32 x, s32 y, s32 w, s32 h, const char *text, u16 fg, u32 scale);
void lcd_waiting(void);
void lcd_top(u32 index, u32 label);
void lcd_bottom_state(const char *state, u16 color);
void lcd_bar(const char *line1, u16 c1, const char *line2);
void lcd_bottom_result(const char *verdict, u16 color, u32 rx_ms10, u32 cnn_ms10, const s32 *scores);
void lcd_draw_frame(u32 rows);

/* -------------------------------------------------------------------------- */
/*  cnn_task.c: CnnTask (the hardware CNN) and the CNN input                   */
/* -------------------------------------------------------------------------- */

typedef struct {
    u32 id;
    u32 timeout_ms;
} CnnRequest;

typedef struct {
    u32  id;
    bool done;                            /* the CNN interrupt came in time */
    bool ok;                              /* ... and reported no error */
    u32  cls;                             /* 0..3 */
    s32  scores[4];
    u32  cycles;                          /* CNN clock cycles */
    u32  t_start, t_done;                 /* stopwatch: START written, interrupt taken */
    u32  status, error;                   /* CNN_STATUS / CNN_ERROR on a failure */
} CnnResult;

void CnnTask(void *unused);
void Cnn_Abort(void);                     /* ABORT: clears a partial input load */
void Cnn_Start(u32 timeout_ms);           /* CnnTask starts the CNN at once */
bool Cnn_Wait(CnnResult *r);              /* the result of the last Cnn_Start(); r->ok */

extern u8 cnn_img[CNN_INPUT_BYTES];       /* software downscale: 128 x 128 x RGB888 */
extern u8 sw_img[CNN_INPUT_BYTES];        /* the CNN input read back (software CNN, CNN view) */
void cnn_downscale_reset(void);
void downscale_row(u32 row, u32 depth, const u16 *row565, const u8 *row888, bool fast);
void cnn_load_row(u32 by);
void cnn_read_input(u8 *dst);

/* -------------------------------------------------------------------------- */
/*  app_result.c: showing and sending a classification                        */
/* -------------------------------------------------------------------------- */

/* Demo modes, read from the switches at the start of each image. */
typedef struct {
    u16  sw;
    bool buffered, lcd_fast, fifo_words, crc4, down_fast, caches;
    bool quad, hw_crc, hw_down, soft_cnn, soft_jpeg;
} Mode;
extern Mode mode;                         /* written by the pipeline's owner */
/* A camera shot is being classified: LCD labels say SHOT/capture, nothing is
 * sent to the ESP32, and cnn_result() does not hold the result itself. */
extern bool cam_shot;

void cnn_result(u32 index, u32 label, u32 t_start, u32 t_rx,
                u32 t_ov0, u32 t_ov1, u32 t_ov2, const char *overlap);
void image_hold(void);

/* -------------------------------------------------------------------------- */
/*  link_task.c: LinkTask (the ESP32 link) and its receive helpers             */
/* -------------------------------------------------------------------------- */

extern u16 link_caps;                     /* capability bits in every status word */
extern u16 link_status;                   /* user status word without the LCD counter */

void LinkTask(void *unused);
void set_link_status(u16 status);
void reply(const char *text);             /* text to the ESP32 (after a stream frame) */
void reply_timing(const char *tag, u32 index, u32 first, u32 second);

/* Where the receive time goes (stopwatch counts), see print_rx_timing() */
typedef struct { u32 wait, fifo, crc, swap, lcd, down, load; } RxTiming;
extern RxTiming rx_t;
enum { RD_WORDS, RD_PIX565, RD_PIX888 };
bool read_exact(u8 *buf, u32 len, u32 *got_total);
bool read_words_exact(u32 *buf, u32 nwords, int kind, u32 *got_total);
void print_rx_timing(u32 index, u32 total);
u32  jpeg_header(u32 *got);
bool jpeg_wait(u32 len, bool need_ds);
u32  jpeg_finish(u32 len, bool *ok, u32 *got);
void jpeg_receipt(u32 index, u32 got, u32 crc);

/* -------------------------------------------------------------------------- */
/*  link_photo.c / link_video.c: Wi-Fi images and browser video                 */
/* -------------------------------------------------------------------------- */

void receive_image(u32 index, u32 label, u32 depth);
void receive_jpeg(u32 index, u32 label);
void receive_video(u32 index, bool jpeg, bool pipeline);

/* -------------------------------------------------------------------------- */
/*  camera_task.c: CameraTask (camera mode)                                    */
/* -------------------------------------------------------------------------- */

typedef enum { CAM_OFF, CAM_LIVE, CAM_RESULT } CamState;

/* Requests from WatchdogTask */
typedef enum { CAM_REQ_RESTART_LIVE, CAM_REQ_RECOVER } CamRequestKind;
typedef struct {
    u32  kind;                            /* CamRequestKind */
    u32  gen;                             /* Watchdog_Arm() generation it was made in */
    char why[40];
} CamRequest;

/* Camera state: written by CameraTask only */
extern volatile CamState cam_state;
extern bool cam_sensor_ok, cam_tp, cam_refused, cam_cpu_view, cv_on, cam_lost, cam_lcd_slow;
extern u32  cam_zoom, cam_shots, cam_wake_redo, cam_recoveries;

void CameraTask(void *unused);
u32  cam_max_zoom(void);
u32  cam_line_us(void);
u8   cam_lcd_div(void);
const char *cam_lcd_mhz(void);
void cam_print_info(void);

/* -------------------------------------------------------------------------- */
/*  camera_live.c: camera mode's live classification and live-view rate          */
/* -------------------------------------------------------------------------- */

extern s32  cls_scores[4];                /* last result */
extern int  cls_verdict;                  /* -2 none yet, -1 no animal, 0..3 */
extern u32  cls_cnn10, cls_rate10, cls_results, cls_fails;
extern volatile bool cam_fps_on, cam_fps_reset;
extern volatile u32  cam_cap_ok, cam_cap_bad, cam_cap_clocks, cv_drawn;
extern u32  cam_fps10, cam_draw_ms10, cam_cap_ms10;
extern u32  cam_win_drawn, cam_win_captured, cam_win_bad, cam_win_cut, cam_win_skipped;
extern bool cam_hw_reset;

void cls_band(void);
void cls_prepare(void);
void cls_frame_done(u32 status);
void cls_stop(void);
void cls_reset(void);
void cls_step(void);
void cam_preview(void);
void cam_hw_fps_step(void);
void cam_fps_frame(u32 t0, u32 t1);

/* -------------------------------------------------------------------------- */
/*  stream_task.c: StreamTask (camera frames to the website)                   */
/* -------------------------------------------------------------------------- */

/* Counters for "@state" (written by the stream code) */
extern u32  stream_seq, stream_sent, stream_aborts, stream_cap_bad, stream_quality;
extern s32  stream_viewers, vw_shown;
extern u32  rgb_now;
extern bool jpg_on;
extern u32  jpg_frames, jpg_drops, jpg_bad, jpg_resyncs;

void StreamTask(void *unused);
void Stream_KeepAlive(u32 mailbox);       /* LinkTask: an MBOX_STREAM word */
bool Stream_Busy(void);                   /* sending or about to: keep the CPU busy */
bool stream_wanted(void);
bool stream_hw_jpeg(void);
void stream_finish(void);                 /* caller holds gStreamMutex */
int  stream_free_buffer(void);            /* caller holds gStreamMutex */
int  Stream_ReserveRawBuffer(void);       /* CameraTask: a buffer for a raw frame, or -1 */
void stream_capture(int b);               /* CameraTask: a raw frame to that buffer */
void Stream_Stop(void);                   /* CameraTask, leaving camera mode */

/* -------------------------------------------------------------------------- */
/*  watchdog_task.c: WatchdogTask (camera live-view health)                    */
/* -------------------------------------------------------------------------- */

void WatchdogTask(void *unused);
/* CameraTask: the next check after delay_ms; first = that check only takes
 * the frame count; bad = bad seconds so far.  Starts a new generation:
 * requests made before it are stale. */
void Watchdog_Arm(u32 delay_ms, bool first, u32 bad);
u32  Watchdog_Generation(void);

#endif /* APP_H */
