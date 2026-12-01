/**
 * @file    fpga_link.h
 * @brief   SPI-master driver for the FPGA link (wb_esp_spi on the Nexys A7).
 *
 * The ESP32 is the SPI master (mode 0, MSB first) and the FPGA is the slave.
 * Every transaction starts with an 8-byte header exchange:
 *
 *   byte   MOSI (ESP32 -> FPGA)    MISO (FPGA -> ESP32)
 *    0     CMD                     0xA5 sync
 *    1-3   0                       FLAGS, RX_FREE[15:8], RX_FREE[7:0]
 *    4-7   MAILBOX[31:0]           TX_AVAIL[15:0], USER[15:0]
 *    8..   payload in (WRITE)      payload out (READ)
 *
 * CMD bits: 0x01 WRITE, 0x02 READ, 0x04 MAILBOX. Full protocol:
 * hdl/esp32_spi/wb_esp_spi.sv in the FPGA repo.
 *
 * This driver keeps the most recent header values and uses them for flow
 * control: a WRITE never sends more than RX_FREE bytes, so the FPGA's RX FIFO
 * cannot overflow, and a READ asks for TX_AVAIL bytes. All functions are
 * thread-safe (one mutex around each transaction).
 *
 * Wiring (ESP32-S3 SPI2 IO_MUX pins -> Nexys A7 Pmod JB):
 *   GPIO10 CS#   -> JB4     GPIO11 MOSI -> JB10    GPIO12 SCLK -> JB3
 *   GPIO13 MISO  <- JB9     GPIO9  ATTN <- JB2     GND -- JB5/JB11
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Pins and clock (override with -D build flags if needed). */
#ifndef FPGA_LINK_PIN_CS
#define FPGA_LINK_PIN_CS        10
#endif
#ifndef FPGA_LINK_PIN_MOSI
#define FPGA_LINK_PIN_MOSI      11
#endif
#ifndef FPGA_LINK_PIN_SCLK
#define FPGA_LINK_PIN_SCLK      12
#endif
#ifndef FPGA_LINK_PIN_MISO
#define FPGA_LINK_PIN_MISO      13
#endif
#ifndef FPGA_LINK_PIN_ATTN
#define FPGA_LINK_PIN_ATTN      9
#endif
#ifndef FPGA_LINK_SPI_HZ
#define FPGA_LINK_SPI_HZ        (10 * 1000 * 1000)  /* 20 MHz max */
#endif

/* Largest payload per SPI transaction (the FPGA RX FIFO is 4096 bytes). */
#define FPGA_LINK_MAX_PAYLOAD   4096

/* FLAGS bits in the header. */
#define FPGA_FLAG_TX_PENDING    0x01    /* FPGA has bytes queued for us */
#define FPGA_FLAG_RX_EMPTY      0x02    /* FPGA has read everything we sent */
#define FPGA_FLAG_OVERRUN       0x04    /* FPGA dropped data (should never happen) */
#define FPGA_FLAG_ATTN          0x08    /* state of the ATTN pin */

/** Header returned by the FPGA at the start of every transaction. */
typedef struct {
    uint8_t  sync;          /* 0xA5 when the link works */
    uint8_t  flags;         /* FPGA_FLAG_* in [3:0], protocol version in [7:4] */
    uint16_t rx_free;       /* bytes the FPGA can accept */
    uint16_t tx_avail;      /* bytes the FPGA has queued for us */
    uint16_t user;          /* status word set by the MicroBlaze software */
} fpga_hdr_t;

/** Link statistics (for diagnostics). */
typedef struct {
    uint32_t transactions;
    uint32_t bytes_written;
    uint32_t bytes_read;
    uint32_t bad_sync;      /* headers without the 0xA5 sync byte */
    uint32_t write_stalls;  /* polls made while waiting for RX_FREE */
} fpga_link_stats_t;

/**
 * Set up SPI2 and the ATTN input. Does not talk to the FPGA.
 *
 * @param attn_cb Optional callback run from the GPIO ISR on the rising edge
 *                of ATTN (e.g. to give a semaphore). Must be ISR-safe.
 */
esp_err_t fpga_link_init(void (*attn_cb)(void *arg), void *attn_arg);

/** Header-only transaction: refresh and return the FPGA status. */
esp_err_t fpga_link_poll(fpga_hdr_t *hdr);

/** Most recent header (no SPI traffic). */
fpga_hdr_t fpga_link_last_hdr(void);

/** Send a 32-bit mailbox word (header only, no payload). */
esp_err_t fpga_link_mailbox(uint32_t word);

/**
 * Send @p len bytes, splitting them into transactions no larger than the
 * FPGA's free RX space. Waits (polling) while the FPGA is full.
 *
 * @param timeout_ms Give up after this long with no free space (0 = forever).
 * @return ESP_OK, ESP_ERR_TIMEOUT (some bytes may have been sent), or an
 *         SPI / ESP_ERR_INVALID_RESPONSE error.
 */
esp_err_t fpga_link_write(const void *data, size_t len, uint32_t timeout_ms);

/**
 * Read whatever the FPGA has queued, up to @p max bytes, in one transaction.
 *
 * @param got Bytes actually stored in @p buf (0 if the FPGA had nothing).
 */
esp_err_t fpga_link_read(void *buf, size_t max, size_t *got);

/** True while the FPGA drives ATTN high. */
bool fpga_link_attn(void);

/**
 * Wait until (user & mask) == value in the header, polling every
 * @p interval_ms. Returns ESP_ERR_TIMEOUT after @p timeout_ms (0 = forever).
 */
esp_err_t fpga_link_wait_user(uint16_t mask, uint16_t value,
                              uint32_t interval_ms, uint32_t timeout_ms);

/** Copy the statistics counters. */
fpga_link_stats_t fpga_link_stats(void);

/**
 * Raw MISO header bytes of the most recent transaction whose sync byte was
 * wrong (all zero if there has been none). For diagnosing wiring / timing:
 * FF.. = MISO floating, 00.. = MISO stuck low or wrong pin, A5 shifted by a
 * bit (52, 4A/4B, D2/D3) = sampling edge / timing problem.
 */
void fpga_link_last_bad_header(uint8_t raw[8]);

/** Change the SPI clock (e.g. 1000000 to rule out timing problems). */
esp_err_t fpga_link_set_clock(int hz);

/** Current SPI clock in Hz (as set by the hardware divider). */
int fpga_link_get_clock(void);

/** Standard CRC-32 (zlib / Ethernet), chainable: start with crc = 0. */
uint32_t fpga_crc32(uint32_t crc, const void *data, size_t len);

#ifdef __cplusplus
}
#endif
