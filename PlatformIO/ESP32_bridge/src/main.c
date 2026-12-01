/**
 * @file    main.c
 * @brief   ESP32-S3 <-> FPGA bridge over SPI (bring-up / test firmware).
 *
 * Text typed in the serial monitor (UART0, the board's "COM"/UART USB port)
 * is sent to the FPGA one line at a time over the SPI link. Anything the FPGA
 * sends back is printed to the serial monitor. Works with
 * sw/apps/test_mbwb_espspi.c on the MicroBlaze.
 *
 * Commands (type them like a normal line):
 *   /help            list commands
 *   /status          show the FPGA header and link statistics
 *   /bulk [bytes]    throughput test: send bytes (default 204800, one
 *                    320x320 RGB565 image) and check the FPGA's CRC-32
 *   /mbox <hex>      send a raw 32-bit mailbox word
 *   /clk <kHz>       change the SPI clock (100..20000) for timing tests
 *   /img <n>|all     send test image n (or all of them, in order) with the
 *                    IMAGE protocol below; needs the FPGA image app
 *   /imgbulk <n>     send test image n as a /bulk transfer: works with the
 *                    existing FPGA apps and checks the data by CRC-32
 *   /imgs            list the test images
 *
 * Test images: images/images.bin, made by scripts/make_esp_images.py, is
 * linked into the firmware. Each image is 320x320 RGB565, big-endian (high
 * byte first), row-major from the top-left: 204,800 bytes.
 *
 * IMAGE protocol (one image):
 *   1. ESP32 sends mailbox 0x02IILL00: II = image index, LL = expected class
 *      (0 bird, 1 cat, 2 dog, 3 horse, 0xFF unknown).
 *   2. When it is ready to receive, the FPGA sets FPGA_STATUS_IMAGE in its
 *      user status word. The ESP32 waits for it, so the FPGA sets the pace
 *      (e.g. while it still shows the previous result).
 *   3. ESP32 WRITEs the 204,800 image bytes (normal RX_FREE flow control).
 *   4. FPGA clears FPGA_STATUS_IMAGE and replies with the text line
 *        "IMAGE <II> <bytes> bytes crc32=<hex>"
 *      and, once the CNN has run, any further lines (e.g. "CLASS ..."),
 *      which are printed like all other FPGA output.
 *
 * The ESP32 is the SPI master; the link driver is in fpga_link.c. The FPGA
 * drives ATTN (GPIO9) high when it has replies waiting; the ESP32 also polls
 * every LINK_POLL_MS, so the link still works if ATTN is not wired.
 *
 * Wiring (ESP32-S3 DevKitC -> Nexys A7 Pmod JB):
 *   GPIO10 CS#  -> JB4      GPIO11 MOSI -> JB10     GPIO12 SCLK -> JB3
 *   GPIO13 MISO <- JB9      GPIO9  ATTN <- JB2      GND -- JB5 or JB11
 * Do not connect Pmod VCC; the ESP32 is powered from its own USB cable.
 *
 * The earlier UART version of this firmware is in legacy_uart/main_uart.c.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <inttypes.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "fpga_link.h"
#include "esp_images.h"

/* images/images.bin, linked in by EMBED_FILES (src/CMakeLists.txt). */
extern const uint8_t images_bin_start[] asm("_binary_images_bin_start");
extern const uint8_t images_bin_end[]   asm("_binary_images_bin_end");

/* -------------------------------------------------------------------------- */
/*  Configuration                                                             */
/* -------------------------------------------------------------------------- */

#define CON_UART            UART_NUM_0      /* serial monitor                 */
#define CON_BAUD            115200
#define CON_RX_BUF          1024

#define LINE_LEN            256
#define FPGA_LINE_IDLE_MS   50              /* flush a partial FPGA line      */
#define LINK_POLL_MS        50              /* poll even without ATTN         */
#define LINK_WRITE_TIMEOUT  2000            /* ms the FPGA may stay full      */

/* Must match test_mbwb_espspi.c */
#define FPGA_STATUS_READY   0x0001          /* user word: app in link mode    */
#define FPGA_STATUS_BULK    0x0002          /* user word: bulk receive active */
#define MBOX_BULK(n)        (0x01000000u | ((n) & 0x00FFFFFFu))
#define BULK_DEFAULT        (320 * 320 * 2) /* one RGB565 image               */
#define BULK_MAX            0x00FFFFFFu

/* IMAGE protocol (see the top of this file); must match the FPGA image app */
#define FPGA_STATUS_IMAGE   0x0004          /* user word: ready for image data */
#define MBOX_IMAGE(i, cls)  (0x02000000u | (((uint32_t)(i) & 0xFFu) << 16) | \
                             (((uint32_t)(cls) & 0xFFu) << 8))
#define IMAGE_READY_MS      15000           /* FPGA may first finish showing the last one */
#define IMAGE_REPLY_MS      5000            /* data sent -> "IMAGE ..." reply */

static const char *const class_names[] = { "bird", "cat", "dog", "horse" };

static const char *TAG = "bridge";

/* -------------------------------------------------------------------------- */
/*  Console output                                                            */
/* -------------------------------------------------------------------------- */

/* Both tasks print to the console; the mutex keeps their output separate and
 * protects the line being typed so it can be redrawn after FPGA output. */
static SemaphoreHandle_t con_lock;
static char   edit_line[LINE_LEN];
static size_t edit_len;

static void con_write(const char *s, size_t n)
{
    uart_write_bytes(CON_UART, s, n);
}

static void con_puts(const char *s)
{
    con_write(s, strlen(s));
}

static void con_prompt(void)
{
    con_puts("> ");
    con_write(edit_line, edit_len);
}

/* Write printable text; show other bytes as \xNN so binary is visible. */
static void con_write_escaped(const char *s, size_t n)
{
    char hex[5];
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 0x20 && c < 0x7F) {
            con_write((const char *)&c, 1);
        } else if (c != '\r' && c != '\n') {
            snprintf(hex, sizeof hex, "\\x%02X", c);
            con_puts(hex);
        }
    }
}

/* Print a message line above the prompt (takes the console lock). */
static void con_message(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void con_message(const char *fmt, ...)
{
    char buf[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);

    xSemaphoreTake(con_lock, portMAX_DELAY);
    con_puts("\r\x1b[K");                       /* erase the prompt line */
    con_puts(buf);
    con_puts("\r\n");
    con_prompt();                               /* redraw what was typed */
    xSemaphoreGive(con_lock);
}

/* "A5 12 10 00 00 00 00 01" - the last header that failed the sync check. */
static const char *bad_header_text(void)
{
    static char text[32];
    uint8_t raw[8];
    fpga_link_last_bad_header(raw);
    snprintf(text, sizeof text, "%02X %02X %02X %02X %02X %02X %02X %02X",
             raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7]);
    return text;
}

/* -------------------------------------------------------------------------- */
/*  Bulk test state (shared between the console and link tasks)               */
/* -------------------------------------------------------------------------- */

static volatile bool     bulk_pending;      /* waiting for the FPGA's reply  */
static volatile uint32_t bulk_len;
static volatile uint32_t bulk_crc;

/* Check a "BULK <n> bytes crc32=<hex>" reply from the FPGA. */
static void check_bulk_reply(const char *line, size_t len)
{
    char tmp[LINE_LEN + 1];
    unsigned long n = 0, crc = 0;

    if (!bulk_pending || len < 5 || strncmp(line, "BULK ", 5) != 0) {
        return;
    }
    memcpy(tmp, line, len);
    tmp[len] = '\0';
    if (sscanf(tmp, "BULK %lu bytes crc32=%lx", &n, &crc) != 2) {
        return;
    }

    bulk_pending = false;
    if (n == bulk_len && crc == bulk_crc) {
        con_message("[bulk] PASS: FPGA received %lu bytes, CRC-32 0x%08lx matches", n, crc);
    } else {
        con_message("[bulk] FAIL: FPGA got %lu bytes crc32=0x%08lx, sent %" PRIu32
                    " bytes crc32=0x%08" PRIx32, n, crc, bulk_len, bulk_crc);
    }
}

/* -------------------------------------------------------------------------- */
/*  Image reply state (shared between the console and link tasks)             */
/* -------------------------------------------------------------------------- */

static SemaphoreHandle_t  img_reply_sem;    /* given when the "IMAGE" reply arrives */
static volatile bool      img_pending;
static volatile uint32_t  img_index;
static volatile uint32_t  img_crc;
static volatile bool      img_ok;

/* Check an "IMAGE <i> <n> bytes crc32=<hex>" reply from the FPGA. */
static void check_image_reply(const char *line, size_t len)
{
    char tmp[LINE_LEN + 1];
    unsigned long i = 0, n = 0, crc = 0;

    if (!img_pending || len < 6 || strncmp(line, "IMAGE ", 6) != 0) {
        return;
    }
    memcpy(tmp, line, len);
    tmp[len] = '\0';
    if (sscanf(tmp, "IMAGE %lu %lu bytes crc32=%lx", &i, &n, &crc) != 3 || i != img_index) {
        return;
    }

    img_pending = false;
    img_ok      = (n == ESP_IMG_BYTES) && (crc == img_crc);
    if (!img_ok) {
        con_message("[img] FAIL: FPGA got %lu bytes crc32=0x%08lx, sent %u bytes crc32=0x%08"
                    PRIx32, n, crc, (unsigned)ESP_IMG_BYTES, img_crc);
    }
    xSemaphoreGive(img_reply_sem);
}

/* -------------------------------------------------------------------------- */
/*  FPGA -> serial monitor                                                    */
/* -------------------------------------------------------------------------- */

static SemaphoreHandle_t attn_sem;

static void IRAM_ATTR on_attn(void *arg)
{
    (void)arg;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(attn_sem, &woken);
    portYIELD_FROM_ISR(woken);
}

static void fpga_print_line(const char *line, size_t len)
{
    xSemaphoreTake(con_lock, portMAX_DELAY);
    con_puts("\r\x1b[K");
    con_puts("[FPGA -> ESP32] ");
    con_write_escaped(line, len);
    con_puts("\r\n");
    con_prompt();
    xSemaphoreGive(con_lock);

    check_bulk_reply(line, len);
    check_image_reply(line, len);
}

/* Wait for the MicroBlaze app to report READY, reporting link problems. */
static void wait_for_fpga(void)
{
    int64_t last_msg = 0;
    bool    talked   = false;

    for (;;) {
        fpga_hdr_t h;
        esp_err_t err = fpga_link_poll(&h);
        int64_t now = esp_timer_get_time();

        if (err == ESP_OK && (h.user & FPGA_STATUS_READY)) {
            con_message("[link] FPGA ready (protocol v%u, RX free %u bytes)",
                        h.flags >> 4, h.rx_free);
            return;
        }

        if (now - last_msg >= 3000000) {
            last_msg = now;
            if (err == ESP_ERR_INVALID_RESPONSE) {
                con_message("[link] bad header from FPGA: %s (expected A5 ..) - check MISO "
                            "wiring, GND, and that the SPI bitstream is loaded", bad_header_text());
            } else if (err != ESP_OK) {
                con_message("[link] SPI error: %s", esp_err_to_name(err));
            } else if (!talked) {
                con_message("[link] FPGA found, waiting for test_mbwb_espspi to start...");
                talked = true;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

static void link_rx_task(void *arg)
{
    (void)arg;
    static char    line[LINE_LEN];
    static uint8_t buf[512];
    size_t  len = 0;
    int64_t last_data = 0;

    wait_for_fpga();

    for (;;) {
        /* Sleep until ATTN rises or the poll interval passes. */
        xSemaphoreTake(attn_sem, pdMS_TO_TICKS(LINK_POLL_MS));

        fpga_hdr_t h;
        if (fpga_link_poll(&h) != ESP_OK) {
            continue;       /* a bad header is counted in the statistics */
        }

        /* Drain everything the FPGA has queued. */
        while (h.tx_avail > 0 || fpga_link_attn()) {
            size_t got = 0;
            if (fpga_link_read(buf, sizeof buf, &got) != ESP_OK || got == 0) {
                break;
            }
            last_data = esp_timer_get_time();

            for (size_t i = 0; i < got; i++) {
                char c = (char)buf[i];
                if (c == '\n') {
                    fpga_print_line(line, len);
                    len = 0;
                } else if (c == '\r') {
                    /* dropped; '\n' ends the line */
                } else {
                    line[len++] = c;
                    if (len == sizeof line) {
                        fpga_print_line(line, len);
                        len = 0;
                    }
                }
            }
            h = fpga_link_last_hdr();
        }

        /* Print a partial line once the FPGA has gone quiet. */
        if (len > 0 && (esp_timer_get_time() - last_data) >= FPGA_LINE_IDLE_MS * 1000) {
            fpga_print_line(line, len);
            len = 0;
        }
    }
}

/* -------------------------------------------------------------------------- */
/*  Commands                                                                  */
/* -------------------------------------------------------------------------- */

static void cmd_status(void)
{
    fpga_hdr_t h = {0};
    esp_err_t err = fpga_link_poll(&h);
    fpga_link_stats_t s = fpga_link_stats();

    if (err != ESP_OK) {
        con_message("[status] poll failed: %s, header bytes %s",
                    esp_err_to_name(err), bad_header_text());
    } else {
        con_message("[status] sync 0x%02X, protocol v%u, flags%s%s%s%s, RX free %u, "
                    "TX avail %u, user 0x%04X",
                    h.sync, h.flags >> 4,
                    (h.flags & FPGA_FLAG_TX_PENDING) ? " TX_PENDING" : "",
                    (h.flags & FPGA_FLAG_RX_EMPTY)   ? " RX_EMPTY"   : "",
                    (h.flags & FPGA_FLAG_OVERRUN)    ? " OVERRUN"    : "",
                    (h.flags & FPGA_FLAG_ATTN)       ? " ATTN"       : "",
                    h.rx_free, h.tx_avail, h.user);
    }
    con_message("[status] %" PRIu32 " transactions, %" PRIu32 " bytes written, %" PRIu32
                " read, %" PRIu32 " bad headers, %" PRIu32 " full-FIFO polls, ATTN pin %d, "
                "SCLK %d kHz",
                s.transactions, s.bytes_written, s.bytes_read, s.bad_sync,
                s.write_stalls, fpga_link_attn() ? 1 : 0, fpga_link_get_clock() / 1000);
    if (s.bad_sync != 0) {
        con_message("[status] last bad header: %s", bad_header_text());
    }
}

/* Announce a bulk transfer of n bytes and wait for the FPGA to accept it. */
static bool bulk_begin(uint32_t n, uint32_t crc)
{
    bulk_len     = n;
    bulk_crc     = crc;
    bulk_pending = true;

    if (fpga_link_mailbox(MBOX_BULK(n)) != ESP_OK ||
        fpga_link_wait_user(FPGA_STATUS_BULK, FPGA_STATUS_BULK, 1, 2000) != ESP_OK) {
        bulk_pending = false;
        con_message("[bulk] FPGA did not start bulk mode - is test_mbwb_espspi in link mode?");
        return false;
    }
    return true;
}

static const uint8_t *image_data(uint32_t i)
{
    return images_bin_start + (size_t)i * ESP_IMG_BYTES;
}

static void cmd_imgs(void)
{
    size_t have = (size_t)(images_bin_end - images_bin_start);

    con_message("[imgs] %d images, %u bytes each (%u embedded)", ESP_IMG_COUNT,
                (unsigned)ESP_IMG_BYTES, (unsigned)have);
    for (uint32_t i = 0; i < ESP_IMG_COUNT; i++) {
        con_message("  %2" PRIu32 "  %-6s %s", i, class_names[esp_img_labels[i]],
                    esp_img_names[i]);
    }
}

/* Send image i as a /bulk transfer (checks the data path with today's FPGA apps). */
static void cmd_imgbulk(uint32_t i)
{
    if (i >= ESP_IMG_COUNT) {
        con_message("[imgbulk] image must be 0..%d", ESP_IMG_COUNT - 1);
        return;
    }

    const uint8_t *data = image_data(i);
    if (!bulk_begin(ESP_IMG_BYTES, fpga_crc32(0, data, ESP_IMG_BYTES))) {
        return;
    }

    con_message("[imgbulk] sending image %" PRIu32 " (%s)...", i, esp_img_names[i]);
    int64_t t0 = esp_timer_get_time();
    esp_err_t err = fpga_link_write(data, ESP_IMG_BYTES, LINK_WRITE_TIMEOUT);
    int64_t us = esp_timer_get_time() - t0;

    if (err != ESP_OK) {
        bulk_pending = false;
        con_message("[imgbulk] write failed: %s", esp_err_to_name(err));
        return;
    }
    con_message("[imgbulk] sent in %lld.%03lld ms, waiting for the FPGA's CRC...",
                us / 1000, us % 1000);
}

/*
 * Send image i with the IMAGE protocol and wait for the FPGA's receipt.
 * Returns true if the FPGA got all the bytes with the right CRC.
 */
static bool send_image(uint32_t i)
{
    const uint8_t *data  = image_data(i);
    uint8_t        label = esp_img_labels[i];

    img_index = i;
    img_crc   = fpga_crc32(0, data, ESP_IMG_BYTES);
    img_ok    = false;
    xSemaphoreTake(img_reply_sem, 0);           /* drop a stale reply */
    img_pending = true;

    con_message("[img] %" PRIu32 ": %s (%s), waiting for the FPGA...", i,
                esp_img_names[i], class_names[label]);

    if (fpga_link_mailbox(MBOX_IMAGE(i, label)) != ESP_OK ||
        fpga_link_wait_user(FPGA_STATUS_IMAGE, FPGA_STATUS_IMAGE, 1, IMAGE_READY_MS) != ESP_OK) {
        img_pending = false;
        con_message("[img] FPGA did not accept the image - is the FPGA image app running?");
        return false;
    }

    int64_t t0 = esp_timer_get_time();
    esp_err_t err = fpga_link_write(data, ESP_IMG_BYTES, LINK_WRITE_TIMEOUT);
    int64_t us = esp_timer_get_time() - t0;

    if (err != ESP_OK) {
        img_pending = false;
        con_message("[img] write failed after %lld ms: %s", us / 1000, esp_err_to_name(err));
        return false;
    }

    if (xSemaphoreTake(img_reply_sem, pdMS_TO_TICKS(IMAGE_REPLY_MS)) != pdTRUE) {
        img_pending = false;
        con_message("[img] sent in %lld ms, but no IMAGE reply from the FPGA", us / 1000);
        return false;
    }

    if (img_ok) {
        con_message("[img] %" PRIu32 " sent in %lld.%03lld ms (%lld kB/s), CRC-32 0x%08"
                    PRIx32 " matches", i, us / 1000, us % 1000,
                    ((int64_t)ESP_IMG_BYTES * 1000) / (us > 0 ? us : 1), img_crc);
    }
    return img_ok;
}

static void cmd_img(const char *arg)
{
    if (strcmp(arg, "all") == 0) {
        uint32_t ok = 0;
        for (uint32_t i = 0; i < ESP_IMG_COUNT; i++) {
            if (!send_image(i)) {
                break;                          /* each failure is already reported */
            }
            ok++;
        }
        con_message("[img] done: %" PRIu32 " of %d images received correctly", ok, ESP_IMG_COUNT);
        return;
    }

    char *end;
    unsigned long i = strtoul(arg, &end, 0);
    if (end == arg || *end != '\0' || i >= ESP_IMG_COUNT) {
        con_message("[img] use /img <0..%d> or /img all", ESP_IMG_COUNT - 1);
        return;
    }
    send_image((uint32_t)i);
}

static void cmd_bulk(uint32_t n)
{
    static uint8_t block[FPGA_LINK_MAX_PAYLOAD];
    uint32_t x = 0x12345678u;
    uint32_t crc = 0;

    if (n == 0 || n > BULK_MAX) {
        con_message("[bulk] size must be 1..%lu bytes", (unsigned long)BULK_MAX);
        return;
    }

    /* Pseudo-random block, sent repeatedly; work out the CRC before timing. */
    for (size_t i = 0; i < sizeof block; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        block[i] = (uint8_t)x;
    }
    for (uint32_t done = 0; done < n; done += sizeof block) {
        uint32_t chunk = (n - done < sizeof block) ? (n - done) : sizeof block;
        crc = fpga_crc32(crc, block, chunk);
    }

    if (!bulk_begin(n, crc)) {
        return;
    }

    con_message("[bulk] sending %" PRIu32 " bytes...", n);

    int64_t t0 = esp_timer_get_time();
    esp_err_t err = ESP_OK;
    for (uint32_t done = 0; done < n && err == ESP_OK; done += sizeof block) {
        uint32_t chunk = (n - done < sizeof block) ? (n - done) : sizeof block;
        err = fpga_link_write(block, chunk, LINK_WRITE_TIMEOUT);
    }
    int64_t us = esp_timer_get_time() - t0;

    if (err != ESP_OK) {
        bulk_pending = false;
        con_message("[bulk] write failed: %s", esp_err_to_name(err));
        return;
    }

    if (us <= 0) {
        us = 1;
    }
    con_message("[bulk] sent in %lld.%03lld ms = %lld kB/s (crc32=0x%08" PRIx32
                "), waiting for the FPGA's CRC...",
                us / 1000, us % 1000, ((int64_t)n * 1000) / us, crc);
}

static void handle_command(const char *line)
{
    if (strcmp(line, "/help") == 0) {
        con_message("commands: /status, /bulk [bytes] (default %d), /mbox <hex>, /clk <kHz>,",
                    BULK_DEFAULT);
        con_message("          /imgs, /img <n>|all, /imgbulk <n>");
    } else if (strcmp(line, "/imgs") == 0) {
        cmd_imgs();
    } else if (strncmp(line, "/img ", 5) == 0) {
        cmd_img(line + 5);
    } else if (strncmp(line, "/imgbulk ", 9) == 0) {
        cmd_imgbulk((uint32_t)strtoul(line + 9, NULL, 0));
    } else if (strncmp(line, "/clk ", 5) == 0) {
        int khz = (int)strtol(line + 5, NULL, 0);
        if (khz < 100 || khz > 20000) {
            con_message("[clk] use 100..20000 kHz");
        } else {
            esp_err_t err = fpga_link_set_clock(khz * 1000);
            con_message("[clk] SCLK now %d kHz%s", fpga_link_get_clock() / 1000,
                        (err == ESP_OK) ? "" : " (error)");
        }
    } else if (strcmp(line, "/status") == 0) {
        cmd_status();
    } else if (strncmp(line, "/bulk", 5) == 0 && (line[5] == '\0' || line[5] == ' ')) {
        uint32_t n = (line[5] == ' ') ? (uint32_t)strtoul(line + 6, NULL, 0) : BULK_DEFAULT;
        cmd_bulk(n);
    } else if (strncmp(line, "/mbox ", 6) == 0) {
        uint32_t w = (uint32_t)strtoul(line + 6, NULL, 16);
        esp_err_t err = fpga_link_mailbox(w);
        con_message("[mbox] 0x%08" PRIx32 " %s", w, (err == ESP_OK) ? "sent" : esp_err_to_name(err));
    } else {
        con_message("unknown command - try /help");
    }
}

/* -------------------------------------------------------------------------- */
/*  Serial monitor -> FPGA                                                    */
/* -------------------------------------------------------------------------- */

static void send_line(const char *text, size_t len)
{
    static uint32_t sent = 0;
    char out[LINE_LEN];

    memcpy(out, text, len);
    out[len]     = '\r';
    out[len + 1] = '\n';

    esp_err_t err = fpga_link_write(out, len + 2, LINK_WRITE_TIMEOUT);
    if (err == ESP_OK) {
        sent++;
        con_message("[ESP32 -> FPGA] #%" PRIu32 " sent (%u bytes)", sent, (unsigned)(len + 2));
    } else {
        con_message("[ESP32 -> FPGA] send failed: %s, header bytes %s", esp_err_to_name(err),
                    (err == ESP_ERR_INVALID_RESPONSE) ? bad_header_text() : "-");
    }
}

static void console_task(void *arg)
{
    (void)arg;
    uint8_t buf[64];
    bool    last_cr = false;

    for (;;) {
        /* uart_read_bytes() waits until it has *all* the requested bytes, so
         * block for one byte, then take whatever else is already waiting. */
        int n = uart_read_bytes(CON_UART, buf, 1, portMAX_DELAY);
        if (n <= 0) {
            continue;
        }
        int more = uart_read_bytes(CON_UART, buf + 1, sizeof buf - 1, 0);
        if (more > 0) {
            n += more;
        }

        for (int i = 0; i < n; i++) {
            char c = (char)buf[i];

            if (c == '\n' && last_cr) {         /* CR LF: LF already handled */
                last_cr = false;
                continue;
            }
            last_cr = (c == '\r');

            xSemaphoreTake(con_lock, portMAX_DELAY);
            if (c == '\r' || c == '\n') {
                char   line[LINE_LEN];
                size_t len = edit_len;

                memcpy(line, edit_line, len);
                line[len] = '\0';
                edit_len = 0;
                con_puts("\r\n");
                if (len == 0) {
                    con_prompt();
                }
                xSemaphoreGive(con_lock);

                /* Talk to the FPGA without holding the console lock. */
                if (len > 0) {
                    if (line[0] == '/') {
                        handle_command(line);
                    } else {
                        send_line(line, len);
                    }
                }
                continue;
            } else if (c == '\b' || c == 0x7F) {  /* backspace / delete */
                if (edit_len > 0) {
                    edit_len--;
                    con_puts("\b \b");
                }
            } else if (c >= 0x20 && c < 0x7F) {
                if (edit_len < LINE_LEN - 2) {    /* leave room for CR LF */
                    edit_line[edit_len++] = c;
                    con_write(&c, 1);             /* local echo */
                }
            }
            /* other control characters are ignored */
            xSemaphoreGive(con_lock);
        }
    }
}

/* -------------------------------------------------------------------------- */
/*  Setup                                                                     */
/* -------------------------------------------------------------------------- */

static void console_uart_init(void)
{
    const uart_config_t cfg = {
        .baud_rate  = CON_BAUD,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    /* UART0 is already the log console; installing the driver lets us read
     * input with uart_read_bytes(). Let any pending log text finish first so
     * reconfiguring does not corrupt it. */
    uart_wait_tx_idle_polling(CON_UART);
    ESP_ERROR_CHECK(uart_driver_install(CON_UART, CON_RX_BUF, 0, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(CON_UART, &cfg));
}

void app_main(void)
{
    con_lock = xSemaphoreCreateMutex();
    attn_sem = xSemaphoreCreateBinary();
    img_reply_sem = xSemaphoreCreateBinary();

    if ((size_t)(images_bin_end - images_bin_start) < (size_t)ESP_IMG_COUNT * ESP_IMG_BYTES) {
        ESP_LOGE(TAG, "images.bin is smaller than esp_images.h says - rerun make_esp_images.py");
    }

    ESP_ERROR_CHECK(fpga_link_init(on_attn, NULL));
    console_uart_init();

    con_puts("\r\nESP32-S3 <-> FPGA bridge (SPI). Type a line and press Enter, or /help.\r\n");
    con_prompt();

    xTaskCreate(link_rx_task, "link_rx", 4096, NULL, 6, NULL);
    xTaskCreate(console_task, "console", 4096, NULL, 5, NULL);

    ESP_LOGI(TAG, "started");
}
