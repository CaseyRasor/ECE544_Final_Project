/**
 * @file    link_task.c
 * @brief   Link task: the ESP32 SPI link, its mailbox interrupt, commands and
 *          replies.
 *
 * @author    Casey Rasor and Claude
 * @copyright Copyright (c) 2026 Casey Rasor
 * @license   MIT
 *
 * @date    10-Dec-2026
 * @version 1.0
 *
 * @detail
 * The link is wb_esp_spi (Wishbone region 4). This file also holds the replies
 * and the receive helpers that link_photo.c and link_video.c use.
 *
 * Synchronization:
 *
 *   ESP32 link ISR (MBWB_ESPSPI_INTERRUPT_ID, mailbox written)
 *      -> takes the mailbox word (clears STATUS.MBOX), gMailboxQueue
 *      -> LinkTask:  0x02 image / video frame   take gPipelineMutex, receive,
 *                                               classify (CnnTask), reply
 *                    0x03 TX test               FPGA -> ESP32 throughput
 *                    0x04 stream keep-alive     Stream_KeepAlive()
 *   Every write to the TX FIFO takes gStreamMutex: a camera frame being sent
 *   to the website goes out whole before any text (reply()).
 *
 * Receive stays polled (the hardware FIFO is read as the data arrives);
 * only the mailbox interrupts.  LinkTask also wakes every LINK_POLL_MS to
 * echo text lines typed on the ESP32 and report link errors, and checks the
 * mailbox itself then too, so it works without the interrupt.
 *
 * IMAGE protocol (must match PlatformIO/ESP32_bridge/src/main.c and
 * PlatformIO/ESP32-image-uploader/src/SpiLink.cpp):
 *   1. ESP32 mailbox 0x02IILLDD: II = image index, LL = expected class
 *      (0 bird, 1 cat, 2 dog, 3 horse, 0xFF unknown / browser video),
 *      DD = format: 0 or 16 (RGB565), 24 (RGB888), 0x4A 'J' (JPEG),
 *      0x80 (video RGB565 with a CRC-32 trailer).
 *   2. This app sets STATUS_IMAGE in the user status word when it is ready
 *      (STATUS_RGB888, STATUS_QUAD, STATUS_JPEG ... advertise what it takes).
 *   3. The ESP32 WRITEs the image: 320x320 RGB565 (high byte first), RGB888,
 *      or "JPEG" + its 32-bit little-endian length + the file.
 *   4. This app clears STATUS_IMAGE and replies
 *        "IMAGE <II> <bytes> bytes crc32=<hex>\r\n"
 *      then classifies the image and replies
 *        "CLASS <II> <class> <ms> ms PASS|FAIL|-\r\n"
 */
/* SPDX-License-Identifier: MIT */

#include <string.h>
#include "app.h"
#include "MBWB_ESPSPI.h"
#include "MBWB_HW.h"

u16 link_caps = STATUS_RGB888;
u16 link_status;
RxTiming rx_t;

static volatile u32 gLinkIrqCount;      /* mailbox interrupts (diagnostics) */
static volatile u32 gMailboxDropped;    /* mailbox words that found the queue full */

/* -------------------------------------------------------------------------- */
/*  Replies and status                                                        */
/* -------------------------------------------------------------------------- */

/***** reply() - sends a text line to the ESP32 (after any stream frame in progress) *****/
void reply(const char *text)
{
    (void)xSemaphoreTakeRecursive(gStreamMutex, portMAX_DELAY);
    stream_finish();                    /* a camera frame part-way out goes first */
    MBWB_ESPSPI_writeString(text);
    (void)xSemaphoreGiveRecursive(gStreamMutex);
}

/***** reply_timing() - sends a TIMING or LCD reply with two times *****/
void reply_timing(const char *tag, u32 index, u32 first, u32 second)
{
    Str r;
    s_reset(&r);
    s_str(&r, tag); s_str(&r, " "); s_uint(&r, index);
    s_str(&r, " "); s_uint(&r, first);
    s_str(&r, " "); s_uint(&r, second); s_str(&r, "\r\n");
    reply(r.buf);
}

/***** set_link_status() - sets the user status word: status bits, LCD frame counter above them *****/
void set_link_status(u16 status)
{
    taskENTER_CRITICAL();
    link_status = status;
    MBWB_ESPSPI_setUserStatus((status & STATUS_PIPELINE) ? (u16)(status | ((u16)displayed_count << 8)) : status);
    taskEXIT_CRITICAL();
}

/*
 * FPGA -> ESP32 throughput test (mailbox 0x03NNNNNN): N bytes of a fixed
 * pattern (byte i = (i * 7) ^ (i >> 9)) from DDR through the 1 KB TX FIFO as
 * fast as the ESP32 reads them, then "TXTEST <sent> <ms*10>".  Gives up when
 * the ESP32 stops reading for 2 s.
 */
#define TX_TEST_MAX (320U * 320U * 3U)
static u8 tx_test_buf[TX_TEST_MAX] __attribute__((aligned(4)));

/**
 * @brief tx_test()
 *
 * Runs the TX throughput test described above TX_TEST_MAX.
 */
static void tx_test(u32 n)
{
    static bool filled;
    if (!filled) {
        for (u32 i = 0; i < TX_TEST_MAX; i++) tx_test_buf[i] = (u8)((i * 7U) ^ (i >> 9));
        filled = true;
    }
    if (n > TX_TEST_MAX) n = TX_TEST_MAX;
    (void)xSemaphoreTakeRecursive(gStreamMutex, portMAX_DELAY);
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
    (void)xSemaphoreGiveRecursive(gStreamMutex);
    s_reset(&r); s_ms10(&r, ms10);
    Console_Printf("[txtest] %lu of %lu bytes to the ESP32 in %s ms (%lu KB/s)\r\n", (unsigned long)sent,
                   (unsigned long)n, r.buf, (unsigned long)(ms10 ? (sent * 10U) / ms10 : 0U));
}

/* -------------------------------------------------------------------------- */
/*  Receive helpers                                                           */
/* -------------------------------------------------------------------------- */

/***** read_exact() - reads exactly len bytes; false if nothing arrives for IMAGE_TIMEOUT_MS *****/
bool read_exact(u8 *buf, u32 len, u32 *got_total)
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

/*
 * read_exact() for whole 32-bit words, no unpacking.
 * kind: RD_WORDS  raw words (ESP_RXDATA32, 4 bytes each)
 *       RD_PIX565 RGB565 pixel pairs, bytes swapped in hardware (ESP_RXPIX32)
 *       RD_PIX888 RGB888 pixel pairs converted to RGB565 in hardware
 *                 (ESP_RXPIX888, 6 bytes each)
 */
/***** read_words_exact() - reads exactly nwords 32-bit words *****/
bool read_words_exact(u32 *buf, u32 nwords, int kind, u32 *got_total)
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

/***** print_rx_timing() - prints the receive timing breakdown of one image *****/
void print_rx_timing(u32 index, u32 total)
{
    const u32 parts[7] = { rx_t.wait, rx_t.fifo, rx_t.crc, rx_t.swap, rx_t.lcd, rx_t.down, rx_t.load };
    static const char *const names[7] = { "SPI wait", "FIFO read", "CRC", "pixels", "LCD",
                                          "downscale", "CNN load" };
    u32 sum = 0;
    Str s;

    Console_Lock();                         /* one line from several calls */
    s_reset(&s); s_ms10(&s, to_ms10(0U, total));
    Console_Printf("[img %lu] receive %s ms =", (unsigned long)index, s.buf);
    for (u32 i = 0; i < 7U; i++) {
        if (parts[i] == 0U) continue;       /* e.g. no separate swap on the RGB565 path */
        sum += parts[i];
        s_reset(&s); s_ms10(&s, to_ms10(0U, parts[i]));
        Console_Printf("%s %s %s", (sum == parts[i]) ? "" : " +", names[i], s.buf);
    }
    s_reset(&s); s_ms10(&s, to_ms10(0U, (total > sum) ? total - sum : 0U));
    Console_Printf(" + other %s ms\r\n", s.buf);
    Console_Unlock();
}

/* ---- JPEG streams (photos and video; wb_esp_spi v2.2 hardware decoder) ---- */

/* Read the stream header ("JPEG" + u32 length) from the RX FIFO; 0 if bad.
 * Normally the magic is the first word.  After a failed frame the RX FIFO
 * can still hold the rest of it: skip bytes up to the magic, so the link is
 * back in step at this frame instead of failing every one after. */
static u32 jpg_hdr_skips;               /* frames found after skipping stale bytes */

/***** jpeg_header() - reads the JPEG stream header ("JPEG" + length); 0 if bad *****/
u32 jpeg_header(u32 *got)
{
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
                Console_Printf("        JPEG header found after %lu stale bytes\r\n", (unsigned long)skipped);
            }
            return len;
        }
        if (skipped >= JPEG_MAX_BYTES + 16U) {
            Console_Printf("        bad JPEG header %08x %08x\r\n", (unsigned)magic, (unsigned)len);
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
/***** jpeg_wait() - waits until the hardware has decoded the whole JPEG *****/
bool jpeg_wait(u32 len, bool need_ds)
{
    TickType_t last = xTaskGetTickCount();
    u32 last_cnt = 0U, last_ds = 0U;

    for (;;) {
        const u32 ctrl = MBWB_ESPSPI_getDownscaleControl();
        const u32 cnt  = MBWB_ESPSPI_jpegCount();
        const u32 ds   = need_ds ? MBWB_ESPSPI_getDownscaleCount() : 0U;
        if ((ctrl & MBWB_ESPSPI_DSCTRL_JERROR_MASK) != 0U) {
            Console_Printf("        JPEG decoder error (bad or unsupported JPEG)\r\n");
            return false;
        }
        if (cnt == len && (ctrl & MBWB_ESPSPI_DSCTRL_JDONE_MASK) != 0U &&
            (!need_ds || ds == CNN_INPUT_BYTES / 4U))
            return true;
        if (cnt != last_cnt || ds != last_ds) {
            last_cnt = cnt; last_ds = ds;
            last = xTaskGetTickCount();
        } else if ((xTaskGetTickCount() - last) > pdMS_TO_TICKS(IMAGE_TIMEOUT_MS)) {
            Console_Printf("        JPEG stalled: %lu of %lu bytes, DSCTRL 0x%03x, %lu CNN words\r\n",
                           (unsigned long)cnt, (unsigned long)len, (unsigned)ctrl, (unsigned long)ds);
            return false;
        }
        taskYIELD();
    }
}

/*
 * End of a JPEG pass: leave JPEG mode, read the 0..3 padding bytes from the
 * RX FIFO (they follow the file), clear STATUS_IMAGE.  Returns the CRC of
 * the stream; *got counts the bytes.
 */
/***** jpeg_finish() - ends a JPEG pass and returns its CRC *****/
u32 jpeg_finish(u32 len, bool *ok, u32 *got)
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

/***** jpeg_receipt() - sends the IMAGE receipt for a JPEG *****/
void jpeg_receipt(u32 index, u32 got, u32 crc)
{
    Str s;
    s_reset(&s);
    s_str(&s, "IMAGE "); s_uint(&s, index);
    s_str(&s, " "); s_uint(&s, got);
    s_str(&s, " bytes crc32="); s_hex8(&s, crc);
    s_str(&s, "\r\n");
    reply(s.buf);
}

/* -------------------------------------------------------------------------- */
/*  Mailbox interrupt                                                         */
/* -------------------------------------------------------------------------- */

/**
 * @brief LinkIntrHandler()
 *
 * Level-sensitive while STATUS.MBOX is set: MBWB_ESPSPI_getMailbox() takes
 * the word and clears it.
 */
static void LinkIntrHandler(void *CallbackRef)
{
    BaseType_t woken = pdFALSE;
    u32 mailbox;
    (void)CallbackRef;
    gLinkIrqCount++;
    if (MBWB_ESPSPI_getMailbox(&mailbox) &&
        xQueueSendFromISR(gMailboxQueue, &mailbox, &woken) != pdPASS) {
        gMailboxDropped++;
    }
    portYIELD_FROM_ISR(woken);
}

/**
 * @brief InitLinkInterrupt()
 *
 * Installs the mailbox interrupt handler and enables the interrupt.
 */
static void InitLinkInterrupt(void)
{
    MBWB_ESPSPI_enableMailboxInterrupt(false);
    if (xPortInstallInterruptHandler(MBWB_ESPSPI_INTERRUPT_ID, (XInterruptHandler)LinkIntrHandler,
                                     NULL) != pdPASS) {
        Console_Printf("ESP32 link  cannot install the interrupt handler: polling the mailbox\r\n");
        return;
    }
    vPortEnableInterrupt(MBWB_ESPSPI_INTERRUPT_ID);
    MBWB_ESPSPI_enableMailboxInterrupt(true);
}

/* -------------------------------------------------------------------------- */
/*  LinkTask                                                                  */
/* -------------------------------------------------------------------------- */

/**
 * @brief LinkImage()
 *
 * An image or video frame: the pipeline must be free (not camera mode).
 */
static void LinkImage(u32 mailbox)
{
    if (cam_state != CAM_OFF ||
        xSemaphoreTake(gPipelineMutex, pdMS_TO_TICKS(500U)) != pdPASS) {
        Console_Printf("[mailbox] 0x%08x image refused: camera mode (SW15 up)\r\n", (unsigned)mailbox);
        reply("IMAGE error camera mode\r\n");
        return;
    }
    /* Low mailbox byte = pixel depth.  The original sender leaves it 0
     * (RGB565); unsupported values start no receive. */
    u32 depth = mailbox & 0xFFU;
    const u32 index = (mailbox >> 16) & 0xFFU;
    const u32 label = (mailbox >> 8) & 0xFFU;
    /* Label 0xFF = browser video: JPEG, RGB565 + CRC trailer (0x80) or
     * plain RGB565 (0 / 16). */
    if (label == VIDEO_LABEL &&
        ((depth == MBOX_FMT_JPEG && jpeg_ok) || depth == VIDEO_DEPTH || depth == 0U || depth == 16U)) {
        receive_video(index, depth == MBOX_FMT_JPEG, depth == MBOX_FMT_JPEG || depth == VIDEO_DEPTH);
    } else if (depth == MBOX_FMT_JPEG) {
        if (!jpeg_ok) {
            Console_Printf("[mailbox] 0x%08x JPEG, but no decoder in this bitstream\r\n", (unsigned)mailbox);
            reply("IMAGE error no JPEG decoder\r\n");
        } else {
            receive_jpeg(index, label);
        }
    } else {
        if (depth == 0U) depth = 16U;
        if (depth != 16U && depth != 24U) {
            Console_Printf("[mailbox] 0x%08x unsupported depth\r\n", (unsigned)mailbox);
            reply("IMAGE error unsupported depth\r\n");
        } else {
            receive_image(index, label, depth);
        }
    }
    (void)xSemaphoreGive(gPipelineMutex);
}

/**
 * @brief LinkDispatch()
 *
 * Handles one mailbox word: image or video frame, stream keep-alive, TX test,
 * or ignored.
 */
static void LinkDispatch(u32 mailbox)
{
    switch (MBOX_CMD(mailbox)) {
    case MBOX_STREAM: Stream_KeepAlive(mailbox);             break;
    case MBOX_TXTEST: tx_test(mailbox & 0x00FFFFFFU);        break;
    case MBOX_IMAGE:  LinkImage(mailbox);                    break;
    default:
        Console_Printf("[mailbox] 0x%08x ignored\r\n", (unsigned)mailbox);
        break;
    }
}

/***** LinkTask() - announces the link, then handles each mailbox word and the ESP32's text *****/
void LinkTask(void *unused)
{
    u8 text[64];
    (void)unused;

    if (!esp_ok) vTaskSuspend(NULL);    /* no link in this bitstream (reported at start-up) */
    InitLinkInterrupt();
    reply("FPGA image app ready\r\n");
    Console_Printf("ESP32 link  ready - type /img all in the ESP32 serial monitor\r\n");

    for (;;) {
        u32 mailbox;
        /* The ISR queues each mailbox word; the timeout is for the rest. */
        bool got = xQueueReceive(gMailboxQueue, &mailbox, pdMS_TO_TICKS(LINK_POLL_MS)) == pdPASS;
        if (!got) got = MBWB_ESPSPI_getMailbox(&mailbox);    /* (no interrupt) */
        if (got) LinkDispatch(mailbox);

        /* Text lines typed on the ESP32 just go to the console. */
        const u32 n = MBWB_ESPSPI_read(text, sizeof(text));
        if (n != 0U) {
            Console_Lock();
            for (u32 i = 0; i < n; i++) {
                if (text[i] == '\n') Console_Printf("\r\n");
                else if (text[i] != '\r') Console_Printf("%c", text[i]);
            }
            Console_Unlock();
        }

        const u32 errors = MBWB_ESPSPI_getErrors();
        if (errors != 0U) {
            Console_Printf("[link error] 0x%x\r\n", (unsigned)errors);
            MBWB_ESPSPI_clearErrors(errors);
        }
    }
}
