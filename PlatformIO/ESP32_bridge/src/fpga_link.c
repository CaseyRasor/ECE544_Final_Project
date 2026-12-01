/**
 * @file    fpga_link.c
 * @brief   SPI-master driver for the FPGA link. See fpga_link.h.
 *
 * Timing notes for the FPGA side (wb_esp_spi):
 *   - The FPGA oversamples SCLK at 100 MHz; keep SCLK <= 20 MHz.
 *   - MISO changes 20-30 ns after each falling edge (standard mode 0), so at
 *     10 MHz each bit is valid from 20 ns before to 70 ns after the rising
 *     edge the ESP32 samples on. The ESP32-S3 samples somewhat after its
 *     rising edge, which is well inside that window. (The first FPGA version
 *     changed MISO right after the rising edge, and the S3 read every bit one
 *     position late: A5 12 10 .. arrived as 4A 24 20 ..)
 *   - input_delay_ns is left at 0; on the S3 it does not move the sample
 *     point in full-duplex mode anyway.
 *   - CS# must be high for >= 30 ns between transactions (always true here).
 */
#include "fpga_link.h"

#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define HDR_LEN         8
#define HDR_SYNC        0xA5
#define CMD_WRITE       0x01
#define CMD_READ        0x02
#define CMD_MAILBOX     0x04

/* Transactions up to this size use polling (lower latency than interrupts). */
#define POLL_XFER_MAX   64

/* When a READ has no size hint, ask for this many bytes. */
#define READ_DEFAULT    256

static const char *TAG = "fpga_link";

static spi_device_handle_t s_dev;
static SemaphoreHandle_t   s_lock;
static uint8_t            *s_tx;        /* DMA buffers: header + payload */
static uint8_t            *s_rx;

static fpga_hdr_t          s_hdr;       /* last header received */
static uint32_t            s_rx_free;   /* conservative free space at the FPGA */
static bool                s_rx_free_valid;
static fpga_link_stats_t   s_stats;
static uint8_t             s_bad_raw[HDR_LEN];
static int                 s_clock_hz = FPGA_LINK_SPI_HZ;

static void (*s_attn_cb)(void *);
static void  *s_attn_arg;

/* -------------------------------------------------------------------------- */
/*  Low level                                                                 */
/* -------------------------------------------------------------------------- */

static void IRAM_ATTR attn_isr(void *arg)
{
    (void)arg;
    if (s_attn_cb != NULL) {
        s_attn_cb(s_attn_arg);
    }
}

/*
 * One transaction: header + payload_len payload bytes, full duplex.
 * tx_payload may be NULL (zeros are sent). Caller holds s_lock.
 * On return s_rx[HDR_LEN..] holds the MISO payload.
 */
static esp_err_t xfer(uint8_t cmd, uint32_t mbox, const void *tx_payload,
                      size_t payload_len, fpga_hdr_t *hdr)
{
    size_t total = HDR_LEN + payload_len;

    memset(s_tx, 0, HDR_LEN);
    s_tx[0] = cmd;
    s_tx[4] = (uint8_t)(mbox >> 24);
    s_tx[5] = (uint8_t)(mbox >> 16);
    s_tx[6] = (uint8_t)(mbox >> 8);
    s_tx[7] = (uint8_t)mbox;
    if (payload_len > 0) {
        if (tx_payload != NULL) {
            memcpy(s_tx + HDR_LEN, tx_payload, payload_len);
        } else {
            memset(s_tx + HDR_LEN, 0, payload_len);
        }
    }

    spi_transaction_t t = {
        .length    = total * 8,
        .tx_buffer = s_tx,
        .rx_buffer = s_rx,
    };

    esp_err_t err = (total <= POLL_XFER_MAX) ? spi_device_polling_transmit(s_dev, &t)
                                             : spi_device_transmit(s_dev, &t);
    if (err != ESP_OK) {
        return err;
    }

    s_stats.transactions++;

    fpga_hdr_t h = {
        .sync     = s_rx[0],
        .flags    = s_rx[1],
        .rx_free  = (uint16_t)((s_rx[2] << 8) | s_rx[3]),
        .tx_avail = (uint16_t)((s_rx[4] << 8) | s_rx[5]),
        .user     = (uint16_t)((s_rx[6] << 8) | s_rx[7]),
    };

    if (h.sync != HDR_SYNC) {
        memcpy(s_bad_raw, s_rx, HDR_LEN);
        s_stats.bad_sync++;
        s_rx_free_valid = false;
        return ESP_ERR_INVALID_RESPONSE;
    }

    s_hdr = h;

    /*
     * RX_FREE was captured before this transaction's payload. The FPGA only
     * ever frees space, so subtracting what we just wrote gives a safe lower
     * bound for the next WRITE.
     */
    s_rx_free       = h.rx_free - ((cmd & CMD_WRITE) ? payload_len : 0);
    s_rx_free_valid = true;

    if (hdr != NULL) {
        *hdr = h;
    }
    return ESP_OK;
}

static esp_err_t add_device(int hz)
{
    const spi_device_interface_config_t dev = {
        .mode             = 0,                  /* CPOL 0, CPHA 0 */
        .clock_speed_hz   = hz,
        .input_delay_ns   = 0,                  /* see note at the top */
        .spics_io_num     = FPGA_LINK_PIN_CS,
        .cs_ena_posttrans = 2,                  /* hold CS# a little after the last edge */
        .queue_size       = 1,
    };
    esp_err_t err = spi_bus_add_device(SPI2_HOST, &dev, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_add_device: %s", esp_err_to_name(err));
        return err;
    }

    int khz = 0;
    spi_device_get_actual_freq(s_dev, &khz);
    s_clock_hz = khz * 1000;
    return ESP_OK;
}

/* -------------------------------------------------------------------------- */
/*  Public API                                                                */
/* -------------------------------------------------------------------------- */

esp_err_t fpga_link_init(void (*attn_cb)(void *arg), void *attn_arg)
{
    s_lock = xSemaphoreCreateMutex();
    s_tx   = heap_caps_malloc(HDR_LEN + FPGA_LINK_MAX_PAYLOAD, MALLOC_CAP_DMA);
    s_rx   = heap_caps_malloc(HDR_LEN + FPGA_LINK_MAX_PAYLOAD, MALLOC_CAP_DMA);
    if (s_lock == NULL || s_tx == NULL || s_rx == NULL) {
        return ESP_ERR_NO_MEM;
    }

    const spi_bus_config_t bus = {
        .mosi_io_num     = FPGA_LINK_PIN_MOSI,
        .miso_io_num     = FPGA_LINK_PIN_MISO,
        .sclk_io_num     = FPGA_LINK_PIN_SCLK,
        .quadwp_io_num   = -1,
        .quadhd_io_num   = -1,
        .max_transfer_sz = HDR_LEN + FPGA_LINK_MAX_PAYLOAD,
    };
    esp_err_t err = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_initialize: %s", esp_err_to_name(err));
        return err;
    }

    err = add_device(FPGA_LINK_SPI_HZ);
    if (err != ESP_OK) {
        return err;
    }

    ESP_LOGI(TAG, "SPI2 mode 0 at %d kHz: CS=GPIO%d MOSI=GPIO%d SCLK=GPIO%d MISO=GPIO%d ATTN=GPIO%d",
             fpga_link_get_clock() / 1000, FPGA_LINK_PIN_CS, FPGA_LINK_PIN_MOSI,
             FPGA_LINK_PIN_SCLK, FPGA_LINK_PIN_MISO, FPGA_LINK_PIN_ATTN);

    /* ATTN: input, pulled low so an unconfigured FPGA reads "nothing to say". */
    const gpio_config_t io = {
        .pin_bit_mask = 1ULL << FPGA_LINK_PIN_ATTN,
        .mode         = GPIO_MODE_INPUT,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .intr_type    = (attn_cb != NULL) ? GPIO_INTR_POSEDGE : GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));

    if (attn_cb != NULL) {
        s_attn_cb  = attn_cb;
        s_attn_arg = attn_arg;
        err = gpio_install_isr_service(0);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {   /* already installed is fine */
            return err;
        }
        ESP_ERROR_CHECK(gpio_isr_handler_add(FPGA_LINK_PIN_ATTN, attn_isr, NULL));
    }

    return ESP_OK;
}

esp_err_t fpga_link_poll(fpga_hdr_t *hdr)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = xfer(0, 0, NULL, 0, hdr);
    xSemaphoreGive(s_lock);
    return err;
}

fpga_hdr_t fpga_link_last_hdr(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    fpga_hdr_t h = s_hdr;
    xSemaphoreGive(s_lock);
    return h;
}

esp_err_t fpga_link_mailbox(uint32_t word)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = xfer(CMD_MAILBOX, word, NULL, 0, NULL);
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t fpga_link_write(const void *data, size_t len, uint32_t timeout_ms)
{
    const uint8_t *p = data;
    int64_t stall_start = 0;
    uint32_t spins = 0;

    while (len > 0) {
        xSemaphoreTake(s_lock, portMAX_DELAY);

        esp_err_t err = ESP_OK;
        size_t chunk = 0;

        if (!s_rx_free_valid) {
            err = xfer(0, 0, NULL, 0, NULL);        /* learn RX_FREE */
        }
        if (err == ESP_OK) {
            chunk = len;
            if (chunk > s_rx_free) {
                chunk = s_rx_free;
            }
            if (chunk > FPGA_LINK_MAX_PAYLOAD) {
                chunk = FPGA_LINK_MAX_PAYLOAD;
            }
            if (chunk > 0) {
                err = xfer(CMD_WRITE, 0, p, chunk, NULL);
            } else {
                err = xfer(0, 0, NULL, 0, NULL);    /* FPGA full: refresh */
                s_stats.write_stalls++;
            }
        }

        xSemaphoreGive(s_lock);

        if (err != ESP_OK) {
            return err;
        }

        if (chunk > 0) {
            p   += chunk;
            len -= chunk;
            s_stats.bytes_written += chunk;
            stall_start = 0;
            spins = 0;
            continue;
        }

        /* Waiting for the MicroBlaze to drain its FIFO. */
        int64_t now = esp_timer_get_time();
        if (stall_start == 0) {
            stall_start = now;
        } else if (timeout_ms != 0 && (now - stall_start) >= (int64_t)timeout_ms * 1000) {
            return ESP_ERR_TIMEOUT;
        }
        if (++spins < 50) {
            esp_rom_delay_us(20);       /* short waits: stay responsive */
        } else {
            vTaskDelay(1);              /* long waits: let other tasks run */
        }
    }
    return ESP_OK;
}

esp_err_t fpga_link_read(void *buf, size_t max, size_t *got)
{
    *got = 0;
    if (max == 0) {
        return ESP_OK;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);

    /*
     * Size the READ from the last TX_AVAIL we saw; the FPGA caps the reply at
     * the TX_AVAIL in this transaction's own header, so asking for more is
     * harmless (the extra bytes are filler and nothing is lost).
     */
    size_t want = s_hdr.tx_avail;
    if (want == 0) {
        want = READ_DEFAULT;
    }
    if (want > max) {
        want = max;
    }
    if (want > FPGA_LINK_MAX_PAYLOAD) {
        want = FPGA_LINK_MAX_PAYLOAD;
    }

    fpga_hdr_t h;
    esp_err_t err = xfer(CMD_READ, 0, NULL, want, &h);
    if (err == ESP_OK) {
        size_t n = (h.tx_avail < want) ? h.tx_avail : want;
        memcpy(buf, s_rx + HDR_LEN, n);
        *got = n;
        s_stats.bytes_read += n;
        s_hdr.tx_avail = (uint16_t)(h.tx_avail - n);   /* what is still waiting */
    }

    xSemaphoreGive(s_lock);
    return err;
}

bool fpga_link_attn(void)
{
    return gpio_get_level(FPGA_LINK_PIN_ATTN) != 0;
}

esp_err_t fpga_link_wait_user(uint16_t mask, uint16_t value,
                              uint32_t interval_ms, uint32_t timeout_ms)
{
    int64_t start = esp_timer_get_time();
    TickType_t delay = pdMS_TO_TICKS(interval_ms);
    if (delay == 0) {
        delay = 1;
    }

    for (;;) {
        fpga_hdr_t h;
        esp_err_t err = fpga_link_poll(&h);
        if (err == ESP_OK && (h.user & mask) == value) {
            return ESP_OK;
        }
        if (timeout_ms != 0 &&
            (esp_timer_get_time() - start) >= (int64_t)timeout_ms * 1000) {
            return (err != ESP_OK) ? err : ESP_ERR_TIMEOUT;
        }
        vTaskDelay(delay);
    }
}

fpga_link_stats_t fpga_link_stats(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    fpga_link_stats_t s = s_stats;
    xSemaphoreGive(s_lock);
    return s;
}

void fpga_link_last_bad_header(uint8_t raw[8])
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(raw, s_bad_raw, HDR_LEN);
    xSemaphoreGive(s_lock);
}

esp_err_t fpga_link_set_clock(int hz)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = spi_bus_remove_device(s_dev);
    if (err == ESP_OK) {
        err = add_device(hz);
    }
    s_rx_free_valid = false;
    xSemaphoreGive(s_lock);
    return err;
}

int fpga_link_get_clock(void)
{
    return s_clock_hz;
}

uint32_t fpga_crc32(uint32_t crc, const void *data, size_t len)
{
    static uint32_t table[256];
    static bool     ready;
    const uint8_t  *p = data;

    if (!ready) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) {
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            table[i] = c;
        }
        ready = true;
    }

    crc = ~crc;
    while (len--) {
        crc = table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    }
    return ~crc;
}
