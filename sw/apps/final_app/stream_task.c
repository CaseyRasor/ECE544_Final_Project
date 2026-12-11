/**
 * @file    stream_task.c
 * @brief   Stream task: camera frames to the website viewers through the
 *          ESP32.
 *
 * @author    Casey Rasor and Claude
 * @copyright Copyright (c) 2026 Casey Rasor
 * @license   MIT
 *
 * @date    10-Dec-2026
 * @version 1.0
 *
 * @detail
 * Camera mode only, and only with SW14 down.
 *
 * While the ESP32 sends MBOX_STREAM keep-alives (every ~0.5 s, while someone
 * watches the website; LinkTask passes them to Stream_KeepAlive()), camera
 * frames go to the ESP32 through the link's 1 KB TX FIFO, one at a time:
 *
 *   SW5 down (hardware JPEG encoder, wb_camera v1.1): the encoder compresses
 *     the camera's frames continuously; jpeg_drain() collects each one in a
 *     stream buffer behind its header and sends
 *       "CAMJPEG <seq> <bytes> <class> <quality> <LCD bands...>\r\n" + the JPEG
 *   SW5 up (raw): CameraTask copies a frame into a stream buffer alongside the
 *     live classification (stream_capture) and this task sends
 *       "CAMFRAME <seq> 204800 <class>\r\n" + 320x320 RGB565, high byte first
 *
 * stream_pump() moves what fits into the TX FIFO and never waits long.
 * gStreamMutex (recursive) guards the TX FIFO and the two stream buffers:
 * StreamTask holds it for each pump, CameraTask while it publishes a raw
 * frame, LinkTask for every reply (reply() first finishes a frame in
 * progress, so no text lands inside one).
 *
 * Status: STATUS_CAM_STREAM follows SW14; RGB LEDs green = streaming allowed,
 * red = someone is watching, off otherwise; the right 7-segment digits show
 * the viewer count ("0FF" with SW14 up, "--" from older ESP32 firmware).
 */
/* SPDX-License-Identifier: MIT */

#include "app.h"
#include "MBWB_BIO.h"
#include "MBWB_CAM.h"
#include "MBWB_ESPSPI.h"

/* -------------------------------------------------------------------------- */
/*  State (all under gStreamMutex)                                            */
/* -------------------------------------------------------------------------- */

static u32  stream_buf[2][IMG_W * IMG_H / 2U] __attribute__((aligned(4)));
static bool stream_full[2];             /* captured, not sent yet */
static u32  stream_seq_of[2];
static int  stream_cls_of[2];
static u32  stream_len_of[2];           /* bytes to send */
static u32  stream_off_of[2];           /* ... from this byte of the buffer */
static bool stream_jpeg_of[2];          /* a JPEG file (else raw RGB565) */
static u32  stream_q_of[2];             /* ... and its JPEG quality */
static int  stream_cap_buf = -1;        /* CameraTask is filling this one */
/* JPEG quality for the stream: the website's slider, through the ESP32's
 * keep-alive (MBOX_STREAM_QUALITY).  A change reloads the encoder's tables. */
u32  stream_quality = STREAM_QUALITY;
u32  stream_seq, stream_sent, stream_aborts, stream_cap_bad;
static int  stx_buf = -1;               /* the buffer being sent, or -1 */
static char stx_head[128];
static u32  stx_head_len, stx_head_sent, stx_sent, stx_last;

/* The ESP32's last keep-alive and the viewer count it carried (-1: firmware
 * without the count). */
static bool       stream_req;
static TickType_t stream_req_t;
s32 stream_viewers = -1;

u32 rgb_now = 0xFFFFFFFFU;              /* RGB LED value set last */
s32 vw_shown = VW_NONE;
static s32 vw_said = VW_NONE;

/* Hardware JPEG encoder -> stream buffers.  The encoder's scan words go
 * straight into a free stream buffer at byte JPG_OFF + the header (JPG_OFF
 * makes that 4-byte aligned); the header from MBWB_CAM_jpegSetup() goes in
 * front and FF D9 behind once the frame's length comes (JPG_LEN).  With no
 * free buffer when a frame begins, or a frame the encoder flags bad, the
 * frame's words are read and dropped. */
#define JPG_OFF         3U
#define JPG_DATA_OFF    (JPG_OFF + MBWB_CAM_JPEG_HEADER_BYTES)
#define JPG_MAX_WORDS   ((STREAM_BYTES - JPG_DATA_OFF - 2U) / 4U)
bool jpg_on;                            /* it encodes the camera for the stream */
static u8   jpg_header[MBWB_CAM_JPEG_HEADER_BYTES];
static u32  jpg_quality;                /* quality of jpg_header and the encoder's tables */
static int  jpg_buf = -1;               /* buffer of the frame being read (-1: dropping it) */
static u32  jpg_words;                  /* words of that frame read */
static u32  jpg_len;                    /* its JPG_LEN once known, else 0 */
u32 jpg_frames, jpg_drops, jpg_bad, jpg_resyncs;

/* -------------------------------------------------------------------------- */
/*  Who wants frames                                                          */
/* -------------------------------------------------------------------------- */

/***** stream_hw_jpeg() - returns true if the stream uses the hardware JPEG encoder (SW5 down) *****/
bool stream_hw_jpeg(void)
{
    return jpg_hw && (BoardIo_Switches() & SW_RAW_STREAM) == 0U;
}

/***** stream_wanted() - returns true while someone watches the stream *****/
bool stream_wanted(void)
{
    return stream_req && cam_state == CAM_LIVE && cam_periph_ok &&
           (BoardIo_Switches() & SW_NO_STREAM) == 0U &&
           (xTaskGetTickCount() - stream_req_t) < pdMS_TO_TICKS(STREAM_KEEP_MS);
}

/***** stream_free_buffer() - returns a free stream buffer, or -1 *****/
int stream_free_buffer(void)
{
    for (int i = 0; i < 2; i++)
        if (!stream_full[i] && i != stx_buf && i != jpg_buf && i != stream_cap_buf) return i;
    return -1;
}

/***** Stream_KeepAlive() - handles an MBOX_STREAM keep-alive from LinkTask (viewer count, quality) *****/
void Stream_KeepAlive(u32 mailbox)
{
    (void)xSemaphoreTakeRecursive(gStreamMutex, portMAX_DELAY);
    if (mailbox & MBOX_STREAM_COUNT) {
        stream_viewers = (s32)(mailbox & 0xFFFFU);
        stream_req     = stream_viewers > 0;            /* 0: the last viewer left */
        const u32 q = MBOX_STREAM_QUALITY(mailbox);
        if (q >= 1U && q <= 100U) stream_quality = q;   /* 0: older ESP32 firmware */
    } else {
        stream_viewers = -1;                            /* older ESP32 firmware */
        stream_req     = true;
    }
    stream_req_t = xTaskGetTickCount();
    (void)xSemaphoreGiveRecursive(gStreamMutex);
    xTaskNotifyGive(gStreamTask);
}

/***** Stream_Busy() - returns true while the stream needs the CPU often *****/
bool Stream_Busy(void)
{
    return stx_buf >= 0 || jpg_on || (stream_wanted() && stream_free_buffer() >= 0);
}

/* -------------------------------------------------------------------------- */
/*  Sending                                                                   */
/* -------------------------------------------------------------------------- */

/**
 * @brief stream_start_next()
 *
 * Starts sending the next ready frame: its header line, then the pixels or
 * the JPEG.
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

static void jpeg_drain(void);

/**
 * @brief stream_pump_once()
 *
 * Move what fits of the current frame into the TX FIFO (never waits).  If
 * the ESP32 has read nothing for 2 s, the frame is dropped (and the FIFO
 * emptied) so replies are not held up.
 */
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

/**
 * @brief stream_pump()
 *
 * The TX FIFO holds 1 KB, which the ESP32 reads in ~0.5 ms (2 MB/s): keep
 * refilling while the ESP32 keeps reading, for up to STREAM_PUMP_MS, and
 * stop once it has read nothing for STREAM_IDLE_US.
 */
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

/***** stream_finish() - sends the rest of a frame in progress (before any other TX data) *****/
void stream_finish(void)
{
    while (stx_buf >= 0) stream_pump();
}

/* -------------------------------------------------------------------------- */
/*  Hardware JPEG encoder                                                     */
/* -------------------------------------------------------------------------- */

/**
 * @brief jpeg_stop()
 *
 * Encoder off (and reset).  A part-read frame's buffer stays free.
 */
static void jpeg_stop(void)
{
    if (!jpg_on) return;
    MBWB_CAM_jpegStop();
    MBWB_CAM_jpegReset();
    jpg_on = false;
    jpg_buf = -1;
    jpg_words = jpg_len = 0U;
}

/**
 * @brief jpeg_drain()
 *
 * Collects finished JPEG frames from the encoder into a stream buffer, behind
 * their header.
 */
static void jpeg_drain(void)
{
    if (!jpg_on) return;
    /* A frame finished while the 4-entry length queue was full: its length
     * is lost and every later frame would be split in the wrong place.
     * Restart the encoder (jpeg_control() starts it again) so the frames
     * line up again. */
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
                 * words the encoder dropped, so this frame's last words were
                 * really the next frame's first ones: restart the encoder. */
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

/**
 * @brief jpeg_control()
 *
 * Encoder on while the stream is watched in hardware-JPEG mode.
 */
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

/* -------------------------------------------------------------------------- */
/*  Raw frames (SW5 up): captured by CameraTask                               */
/* -------------------------------------------------------------------------- */

/*
 * One camera frame to stream buffer b (pixel FIFO) and, as every live frame,
 * to the CNN (downscaler); the live view keeps going to the LCD.  The pixel
 * FIFO holds a few rows, so this drains it for the whole frame (~40 ms),
 * feeding the previous frame to the ESP32 in between.
 */
/***** stream_capture() - captures one camera frame into a stream buffer and the CNN input *****/
void stream_capture(int b)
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
        /* one step of the previous frame: the camera FIFO must not wait */
        if (n == 0U && xSemaphoreTakeRecursive(gStreamMutex, 0) == pdPASS) {
            (void)stream_pump_once();
            (void)xSemaphoreGiveRecursive(gStreamMutex);
        }
    } while ((xTaskGetTickCount() - start) < pdMS_TO_TICKS(CAM_CAPTURE_MS));
    MBWB_CAM_captureCancel();
    const bool ok = (status & (MBWB_CAM_STATUS_CAP_DONE_MASK | errors)) == MBWB_CAM_STATUS_CAP_DONE_MASK &&
                    count == IMG_W * IMG_H / 2U && MBWB_CAM_pixelLevel() == 0U;
    if (cnn_ok) {
        if ((status & MBWB_CAM_STATUS_CAP_DONE_MASK) != 0U) cls_frame_done(status);
        else MBWB_ESPSPI_downscaleStart(false, false);
    }
    (void)xSemaphoreTakeRecursive(gStreamMutex, portMAX_DELAY);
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
    stream_cap_buf = -1;
    (void)xSemaphoreGiveRecursive(gStreamMutex);
}

/***** Stream_ReserveRawBuffer() - reserves a free buffer for a raw frame, or returns -1 *****/
int Stream_ReserveRawBuffer(void)
{
    int b = -1;
    (void)xSemaphoreTakeRecursive(gStreamMutex, portMAX_DELAY);
    if (stream_wanted() && !jpg_on) {
        b = stream_free_buffer();
        stream_cap_buf = b;
    }
    (void)xSemaphoreGiveRecursive(gStreamMutex);
    return b;
}

/***** Stream_Stop() - stops the stream when camera mode ends; a frame part-way out finishes *****/
void Stream_Stop(void)
{
    (void)xSemaphoreTakeRecursive(gStreamMutex, portMAX_DELAY);
    jpeg_stop();
    stream_finish();
    stream_full[0] = stream_full[1] = false;
    (void)xSemaphoreGiveRecursive(gStreamMutex);
}

/* -------------------------------------------------------------------------- */
/*  Status: link bit, RGB LEDs, viewer count                                  */
/* -------------------------------------------------------------------------- */

/**
 * @brief stream_status_step()
 *
 * Updates the stream status bit, the RGB LEDs and the viewer digits when they
 * change.
 */
static void stream_status_step(void)
{
    const bool allowed = cam_state != CAM_OFF && cam_periph_ok && !cam_refused &&
                         (BoardIo_Switches() & SW_NO_STREAM) == 0U;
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
        BoardIo_SetRgb(v);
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
        if (viewers == VW_OFF) Console_Printf("[stream] off (SW14 up)\r\n");
        else Console_Printf("[stream] viewers %ld\r\n", (long)viewers);
    }
}

/* -------------------------------------------------------------------------- */
/*  StreamTask                                                                */
/* -------------------------------------------------------------------------- */

/***** StreamTask() - sends camera frames while someone watches *****/
void StreamTask(void *unused)
{
    (void)unused;
    for (;;) {
        (void)xSemaphoreTakeRecursive(gStreamMutex, portMAX_DELAY);
        stream_status_step();
        jpeg_control();
        stream_pump();
        const bool busy = Stream_Busy();
        (void)xSemaphoreGiveRecursive(gStreamMutex);
        /* Streaming: back as soon as the other busy tasks had a turn.
         * Otherwise once a tick, or at once for a keep-alive. */
        if (busy) taskYIELD();
        else (void)ulTaskNotifyTake(pdTRUE, 1);
    }
}
