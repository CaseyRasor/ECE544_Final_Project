/**
 * @file    MBWB_ESPSPI.h
 * @brief   Public API for the MBWB ESP32 SPI link driver.
 *
 * @date    20-Nov-2026
 * @version 1.0
 *
 * @detail
 * This driver controls the wb_esp_spi Wishbone peripheral (Wishbone region 4):
 * an SPI slave with 4 KB RX / 1 KB TX hardware FIFOs, used to talk to an
 * ESP32 acting as a Wi-Fi co-processor. The ESP32 is the SPI master, so it
 * decides when data moves; the FPGA side only fills and empties the FIFOs.
 *
 * What the ESP32 sees (full protocol in hdl/esp32_spi/wb_esp_spi.sv): every
 * SPI transaction starts with an 8-byte header exchange. The ESP32 sends a
 * command byte (WRITE / READ / MAILBOX) and an optional 32-bit mailbox word.
 * The FPGA answers with a sync byte, flags, the free space in its RX FIFO,
 * the number of bytes waiting in its TX FIFO, and a 16-bit "user status"
 * word set by MBWB_ESPSPI_setUserStatus(). The ESP32 uses the free-space
 * count for flow control, so it never overruns the RX FIFO.
 *
 * Data path (same model as the UART driver, MBWB_ESP):
 *
 *   - Bytes the ESP32 WRITEs land in the RX FIFO; read them with
 *     MBWB_ESPSPI_read() and friends.
 *   - Bytes queued with MBWB_ESPSPI_write() wait in the TX FIFO until the
 *     ESP32 READs them. The ESP32 cannot know data is waiting unless it
 *     polls, so either set the user status word or turn on the attention
 *     line (MBWB_ESPSPI_setAttention / MBWB_ESPSPI_setAttentionAuto).
 *   - The 32-bit mailbox is a side channel the ESP32 can write without
 *     touching the byte stream (e.g. "image of N bytes follows").
 *
 * Two receive modes:
 *
 *   - Polled (default): the read functions read the hardware RX FIFO
 *     directly. Best for bulk transfers such as images, read straight into
 *     the destination buffer.
 *
 *   - Interrupt-driven: after MBWB_ESPSPI_enableRxInterrupt(true), the
 *     interrupt handler moves received bytes into a software ring buffer and
 *     the read functions take bytes from that ring. Connect
 *     MBWB_ESPSPI_interruptHandler() to MBWB_ESPSPI_INTERRUPT_ID (wb_irq2).
 *     The interrupt fires when the RX FIFO reaches the threshold and at the
 *     end of every WRITE transaction (so short messages are not left
 *     waiting), and when the ESP32 writes the mailbox.
 *
 *     The interrupt input is rising-edge sensitive, so the handler always
 *     clears every interrupt condition before returning. If the ring fills,
 *     the handler pauses the RX interrupt and leaves data in the hardware
 *     FIFO; the ESP32 then sees less free space and waits. The read functions
 *     resume it once the application has made room. No bytes are dropped by
 *     the driver.
 *
 * Calls are not thread-safe. Under FreeRTOS, use the link from a single task
 * (the interrupt handler may run alongside it), or protect it with a mutex.
 *
 * Build-time options (define before including, or with -D compiler flags):
 *
 *   - MBWB_ESPSPI_RX_RING_SIZE (default 4096, must be a power of two): size
 *     of the software receive buffer used in interrupt mode.
 */
/* SPDX-License-Identifier: MIT */

#ifndef MBWB_ESPSPI_H
#define MBWB_ESPSPI_H

#include "MBWB_HW.h"
#include "MBWB_L.h"
#include "xil_types.h"
#include "xstatus.h"

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------- */
/*  Build-time configuration                                                  */
/* -------------------------------------------------------------------------- */

#ifndef MBWB_ESPSPI_RX_RING_SIZE
#define MBWB_ESPSPI_RX_RING_SIZE        4096U
#endif

#if (MBWB_ESPSPI_RX_RING_SIZE & (MBWB_ESPSPI_RX_RING_SIZE - 1U)) != 0U
#error "MBWB_ESPSPI_RX_RING_SIZE must be a power of two"
#endif

/* -------------------------------------------------------------------------- */
/*  Constants                                                                 */
/* -------------------------------------------------------------------------- */

/* Default RX interrupt threshold (see MBWB_ESPSPI_setRxInterruptThreshold()). */
#define MBWB_ESPSPI_DEFAULT_RX_THRESHOLD   256U    /* bytes */

/* Error flags returned by MBWB_ESPSPI_getErrors(). */
#define MBWB_ESPSPI_ERR_OVERRUN     MBWB_ESPSPI_STATUS_OVERRUN_MASK   /* ESP32 ignored RX_FREE */
#define MBWB_ESPSPI_ERR_FRAG        MBWB_ESPSPI_STATUS_FRAG_MASK      /* CS# rose mid-byte */
#define MBWB_ESPSPI_ERR_UNDERRUN    MBWB_ESPSPI_STATUS_UNDERRUN_MASK  /* driver bug */
#define MBWB_ESPSPI_ERR_ALL         MBWB_ESPSPI_STATUS_ERROR_MASK

/* Event bits passed to the callback. */
#define MBWB_ESPSPI_EVENT_RX        0x01U   /* bytes were moved into the ring */
#define MBWB_ESPSPI_EVENT_XFER      0x02U   /* a WRITE transaction ended */
#define MBWB_ESPSPI_EVENT_MAILBOX   0x04U   /* the ESP32 wrote the mailbox */

/**
 * Optional callback run by the interrupt handler (e.g. to give a semaphore).
 * @p Events is a mask of MBWB_ESPSPI_EVENT_* bits.
 */
typedef void (*MBWB_ESPSPI_Callback)(void *CallbackRef, u32 Events);

/* -------------------------------------------------------------------------- */
/*  Initialization and status                                                 */
/* -------------------------------------------------------------------------- */

/**
 * @brief Initialize the ESP32 SPI link.
 *
 * Verifies the peripheral ID, empties both FIFOs, clears all flags, sets the
 * user status word to 0, and turns the attention line and interrupts off.
 *
 * @param BaseAddress Peripheral base address (normally MBWB_ESPSPI_BASEADDR).
 *
 * @return XST_SUCCESS, or XST_DEVICE_NOT_FOUND if the ID register does not
 *         match (e.g. the bitstream still has the UART version).
 */
int MBWB_ESPSPI_initialize(UINTPTR BaseAddress);

/** @brief Read the raw ESPSPI_STATUS register (MBWB_ESPSPI_STATUS_* masks). */
u32 MBWB_ESPSPI_getStatus(void);

/** @brief Get the sticky error flags (MBWB_ESPSPI_ERR_* masks). */
u32 MBWB_ESPSPI_getErrors(void);

/** @brief Clear the error flags given in @p Mask (MBWB_ESPSPI_ERR_ALL for all). */
void MBWB_ESPSPI_clearErrors(u32 Mask);

/** @brief Get the hardware RX / TX FIFO depths in bytes. */
u32 MBWB_ESPSPI_getRxFifoSize(void);
u32 MBWB_ESPSPI_getTxFifoSize(void);

/** @brief True while the ESP32 holds CS# low. */
bool MBWB_ESPSPI_isBusy(void);

/** @brief Number of SPI transactions completed (16 bits, wraps). */
u32 MBWB_ESPSPI_getTransferCount(void);

/** @brief Payload bytes in the most recent WRITE transaction. */
u32 MBWB_ESPSPI_getLastWriteLength(void);

/* -------------------------------------------------------------------------- */
/*  Signalling the ESP32                                                      */
/* -------------------------------------------------------------------------- */

/**
 * @brief Set the 16-bit status word sent to the ESP32 in every header.
 *
 * Its meaning is up to the application (e.g. "ready for an image", "CNN
 * busy", result class).
 */
void MBWB_ESPSPI_setUserStatus(u16 Status);

/** @brief Get the current user status word. */
u16 MBWB_ESPSPI_getUserStatus(void);

/** @brief Drive the ESP_ATTN line high (true) or low (false). */
void MBWB_ESPSPI_setAttention(bool Assert);

/**
 * @brief Drive ESP_ATTN high automatically while TX data is waiting.
 *
 * Combined (OR) with MBWB_ESPSPI_setAttention().
 */
void MBWB_ESPSPI_setAttentionAuto(bool Enable);

/* -------------------------------------------------------------------------- */
/*  Mailbox (ESP32 -> FPGA side channel)                                      */
/* -------------------------------------------------------------------------- */

/**
 * @brief Take the latest mailbox word, if the ESP32 has written a new one.
 *
 * @return true and the word in @p Value if there was a new one since the
 *         last call; false otherwise. Only the most recent word is kept.
 */
bool MBWB_ESPSPI_getMailbox(u32 *Value);

/* -------------------------------------------------------------------------- */
/*  Transmit (FPGA -> ESP32)                                                  */
/* -------------------------------------------------------------------------- */

/** @brief Number of bytes that can be queued without waiting. */
u32 MBWB_ESPSPI_txFree(void);

/** @brief Number of queued bytes the ESP32 has not read yet. */
u32 MBWB_ESPSPI_txPending(void);

/**
 * @brief Wait up to @p TimeoutUs microseconds for the ESP32 to read every
 *        queued byte (0 = wait forever).
 *
 * @return true if the TX queue emptied, false on timeout.
 */
bool MBWB_ESPSPI_waitTxEmpty(u32 TimeoutUs);

/**
 * @brief Queue as many bytes as fit right now, without waiting.
 *
 * @return Number of bytes queued (0 .. Length).
 */
u32 MBWB_ESPSPI_tryWrite(const u8 *Data, u32 Length);

/**
 * @brief Queue @p Length bytes, waiting for space as needed.
 *
 * Returns once all bytes are queued (not necessarily read by the ESP32).
 * Waits forever if the ESP32 never reads; use MBWB_ESPSPI_tryWrite() if
 * that is not acceptable.
 */
void MBWB_ESPSPI_write(const u8 *Data, u32 Length);

/** @brief Queue one byte, waiting for space if necessary. */
void MBWB_ESPSPI_writeByte(u8 Byte);

/** @brief Queue a NUL-terminated string (the NUL is not sent). */
void MBWB_ESPSPI_writeString(const char *String);

/** @brief Discard everything the ESP32 has not started reading. */
void MBWB_ESPSPI_flushTx(void);

/* -------------------------------------------------------------------------- */
/*  Receive (ESP32 -> FPGA)                                                   */
/* -------------------------------------------------------------------------- */

/** @brief Number of received bytes ready to read. */
u32 MBWB_ESPSPI_rxAvailable(void);

/**
 * @brief Read up to @p MaxLength received bytes without waiting.
 *
 * @return Number of bytes copied to @p Buffer (0 if none are available).
 */
u32 MBWB_ESPSPI_read(u8 *Buffer, u32 MaxLength);

/**
 * @brief Read up to @p MaxWords whole 32-bit words without waiting.
 *
 * Fast path for bulk data whose length is a multiple of 4: one bus read per
 * four bytes and no unpacking.  The first byte received is in bits [7:0] of
 * each word (the same order MBWB_ESPSPI_read() stores bytes in memory).  A
 * partial word (fewer than 4 bytes in the FIFO) is left in the FIFO.
 *
 * Polled RX mode only; with RX interrupts enabled it returns 0.
 *
 * @return Number of words copied to @p Words.
 */
u32 MBWB_ESPSPI_readWords(u32 *Words, u32 MaxWords);

/**
 * @brief MBWB_ESPSPI_readWords() for RGB565 pixels sent high byte first
 *        (wb_esp_spi v2.0, ESP_RXPIX32).
 *
 * The hardware swaps the two bytes of each half-word, so each word holds two
 * ready-to-use RGB565 pixels, the first in bits [15:0]: stored to memory, the
 * words are the pixels in order.  Polled RX mode only.
 *
 * @return Number of words (pixel pairs) copied to @p Words.
 */
u32 MBWB_ESPSPI_readPixels(u32 *Words, u32 MaxWords);

/**
 * @brief MBWB_ESPSPI_readPixels() for RGB888 pixels (wb_esp_spi v2.1, ESP_RXPIX888).
 *
 * Each word takes six bytes (two pixels, R G B) from the FIFO and holds them
 * converted to RGB565 (top 5/6/5 bits), the first pixel in bits [15:0]: the
 * same layout MBWB_ESPSPI_readPixels() returns for RGB565.  Polled RX mode only.
 *
 * @return Number of words (pixel pairs, 6 bytes each) copied to @p Words.
 */
u32 MBWB_ESPSPI_readPixels888(u32 *Words, u32 MaxWords);

/**
 * @brief Restart the hardware CRC-32 of received payload bytes (v2.0).
 *
 * Every payload byte that enters the RX FIFO afterwards is included.
 */
void MBWB_ESPSPI_crcRestart(void);

/** @brief zlib CRC-32 of the payload bytes since MBWB_ESPSPI_crcRestart(). */
u32 MBWB_ESPSPI_getCrc(void);

/**
 * @brief Start (or stop) the hardware image downscaler (v2.0).
 *
 * With @p Enable, the next 320x320 image's payload bytes (RGB565, or RGB888
 * with @p Depth24) are box-averaged to 128x128 RGB888 and written straight
 * into the CNN's input memory, 12288 words in order.  Restarts at row 0.
 */
void MBWB_ESPSPI_downscaleStart(bool Enable, bool Depth24);

/** @brief CNN input words the downscaler has written since its start (12288 = done). */
u32 MBWB_ESPSPI_getDownscaleCount(void);

/** @brief The bitstream has the hardware JPEG decoder (wb_esp_spi v2.2, DSCTRL.JPEG_AVAIL). */
bool MBWB_ESPSPI_jpegAvailable(void);

/**
 * @brief Hand the next @p Length RX FIFO bytes to the hardware JPEG decoder (v2.2).
 *
 * Read the stream's own header from the RX FIFO first: from this call on, the
 * hardware (not the CPU) empties the RX FIFO, up to @p Length bytes.  The
 * decoded 320x320 RGB565 image goes to the downscaler / CNN input with
 * @p Downscale, and to the 2 KB pixel FIFO with @p PixOut: while JPEG mode is
 * on, MBWB_ESPSPI_readPixels() / readWords() / read() and the RX level read
 * that pixel FIFO, so raw RGB565 code reads decoded pixels unchanged.  Also
 * restarts the downscaler.  Call MBWB_ESPSPI_jpegStop() when
 * MBWB_ESPSPI_jpegFinished() reports the end, to read the RX FIFO again.
 */
void MBWB_ESPSPI_jpegStart(u32 Length, bool Downscale, bool PixOut);

/** @brief Leave JPEG mode and stop the downscaler (DSCTRL = 0). */
void MBWB_ESPSPI_jpegStop(void);

/** @brief JPEG bytes the hardware has given to the decoder since jpegStart(). */
u32 MBWB_ESPSPI_jpegCount(void);

/** @brief The DSCTRL register: MBWB_ESPSPI_DSCTRL_JDONE_MASK, _JERROR_MASK, _DONE_MASK, ... */
u32 MBWB_ESPSPI_getDownscaleControl(void);

/** @brief Width [15:0] and height [31:16] from the JPEG's frame header (0 until read). */
u32 MBWB_ESPSPI_jpegSize(void);

/**
 * @brief Read exactly @p Length bytes, waiting as needed.
 *
 * Meant for bulk data such as an image. @p TimeoutUs limits the time with no
 * new data (0 = wait forever), so a stalled transfer does not hang the
 * caller.
 *
 * @return Number of bytes read (== Length unless the timeout expired).
 */
u32 MBWB_ESPSPI_readExact(u8 *Buffer, u32 Length, u32 TimeoutUs);

/**
 * @brief Read one byte without waiting.
 *
 * @return The byte (0..255), or -1 if none is available.
 */
int MBWB_ESPSPI_readByte(void);

/** @brief Discard all received data (hardware FIFO and software ring). */
void MBWB_ESPSPI_flushRx(void);

/* -------------------------------------------------------------------------- */
/*  Interrupt-driven receive                                                  */
/* -------------------------------------------------------------------------- */

/**
 * @brief Interrupt when this many bytes are waiting in the hardware FIFO
 *        (1 .. FIFO size / 2). The end of each WRITE transaction also
 *        interrupts, whatever the count.
 */
void MBWB_ESPSPI_setRxInterruptThreshold(u32 Threshold);

/**
 * @brief Switch between polled and interrupt-driven receive.
 *
 * Connect MBWB_ESPSPI_interruptHandler() to the interrupt controller before
 * enabling. Enables the RX-threshold, end-of-write, and mailbox interrupts.
 */
void MBWB_ESPSPI_enableRxInterrupt(bool Enable);

/**
 * @brief Register a callback run from the interrupt handler. Pass NULL to
 *        remove it.
 */
void MBWB_ESPSPI_setCallback(MBWB_ESPSPI_Callback Callback, void *CallbackRef);

/**
 * @brief Interrupt handler for MBWB_ESPSPI_INTERRUPT_ID.
 *
 * @param CallbackRef Unused (pass NULL when connecting).
 */
void MBWB_ESPSPI_interruptHandler(void *CallbackRef);

/**
 * @brief Interrupt on the mailbox only, with receive left polled.
 *
 * Sets or clears CTRL.MBOX_IRQ_EN without switching to interrupt-driven
 * receive: the RX FIFO stays the application's to read. The IRQ line
 * (MBWB_ESPSPI_INTERRUPT_ID) is high while STATUS.MBOX is set, so the
 * application's own handler must call MBWB_ESPSPI_getMailbox(), which takes
 * the word and clears STATUS.MBOX. Do not use together with
 * MBWB_ESPSPI_enableRxInterrupt().
 */
void MBWB_ESPSPI_enableMailboxInterrupt(bool Enable);

/** @brief Number of times the interrupt handler has run (for diagnostics). */
u32 MBWB_ESPSPI_getInterruptCount(void);

#ifdef __cplusplus
}
#endif

#endif /* MBWB_ESPSPI_H */
