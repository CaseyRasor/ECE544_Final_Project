/**
 * @file    MBWB_ESPSPI.c
 * @brief   Driver for the MBWB ESP32 SPI link (wb_esp_spi Wishbone peripheral).
 *
 * @date    20-Nov-2026
 * @version 1.0
 *
 * @detail
 * See MBWB_ESPSPI.h for the API description. Structure follows the UART
 * driver (MBWB_ESP.c).
 *
 * Interrupt-mode design notes:
 *
 *   - The software ring buffer has a single producer (the interrupt handler)
 *     and a single consumer (the read functions). The head and tail indices
 *     are free-running 32-bit counters, each written by only one side, so no
 *     locking is needed for the data path.
 *
 *   - The interrupt input is rising-edge sensitive, and the peripheral's IRQ
 *     is the OR of several conditions. The handler therefore clears all of
 *     them before returning: it empties the RX FIFO (or pauses RX_IRQ_EN if
 *     the ring is full) and write-one-clears XFER_DONE and MBOX. It then
 *     re-checks, because a new transaction can end while the handler runs.
 *
 *   - CTRL is written from both the handler (pause) and the application, so
 *     application-side CTRL updates run with interrupts disabled.
 *
 *   - Transmit checks TX FIFO space before every write. The hardware would
 *     otherwise hold the bus ACK until space frees up, which could stall the
 *     CPU (and every interrupt) for as long as the ESP32 does not read.
 *
 * How the final application uses it: image and video uploads are bulk
 * transfers, read in polled mode with the 32-bit word / pixel-pair registers
 * (readWords, readPixels, readPixels888) or consumed directly by the hardware
 * JPEG decoder and downscaler.  The byte-stream functions (read, write,
 * readExact) and the mailbox carry the small text commands and replies.
 */
/* SPDX-License-Identifier: MIT */

#include "MBWB_ESPSPI.h"

#include "mb_interface.h"
#include "sleep.h"

#include <stddef.h>

/* -------------------------------------------------------------------------- */
/*  Private definitions                                                       */
/* -------------------------------------------------------------------------- */

#define ESPSPI_MSR_IE           0x00000002U     /* MicroBlaze MSR interrupt enable */
#define ESPSPI_RING_MASK        (MBWB_ESPSPI_RX_RING_SIZE - 1U)  /* ring size is a power of 2 */
#define ESPSPI_POLL_STEP_US     10U             /* sleep between polls in the wait loops */

/* CTRL bits that the RX-interrupt mode owns. */
#define ESPSPI_RX_INTR_BITS     (MBWB_ESPSPI_CTRL_RX_IRQ_EN_MASK   | \
                                 MBWB_ESPSPI_CTRL_XFER_IRQ_EN_MASK | \
                                 MBWB_ESPSPI_CTRL_MBOX_IRQ_EN_MASK)

/* -------------------------------------------------------------------------- */
/*  Private state                                                             */
/* -------------------------------------------------------------------------- */

static UINTPTR EspBase;             /* peripheral base address */
static u32     CtrlShadow;          /* persistent CTRL bits (never the flush bits) */
static u32     RxFifoSize;          /* hardware FIFO depths in bytes, read from FIFOSZ */
static u32     TxFifoSize;

/* Interrupt-mode receive state (volatile: shared with the handler). */
static volatile bool RxIntrMode;    /* true: the handler moves RX bytes into RxRing */
static volatile bool RxIrqPaused;   /* RX interrupt switched off because RxRing filled */
static volatile u32  RxHead;        /* written only by the interrupt handler */
static volatile u32  RxTail;        /* written only by the read functions    */
static volatile u32  IntrCount;     /* handler invocations (diagnostics) */
static u8            RxRing[MBWB_ESPSPI_RX_RING_SIZE];

/* Last 32-bit mailbox word written by the ESP32, and whether it is unread. */
static volatile bool MailboxNew;
static volatile u32  MailboxValue;

/* Optional application callback, run at the end of the interrupt handler. */
static MBWB_ESPSPI_Callback EventCallback;
static void                *EventCallbackRef;

/* -------------------------------------------------------------------------- */
/*  Private helpers                                                           */
/* -------------------------------------------------------------------------- */

/* Register accessors (RegIndex is a word index, MBWB_ESPSPI_*_REG). */
static inline u32 ESPSPI_readReg(u32 RegIndex)
{
    return MBWB_L_readReg(EspBase, RegIndex);
}

static inline void ESPSPI_writeReg(u32 RegIndex, u32 Data)
{
    MBWB_L_writeReg(EspBase, RegIndex, Data);
}

/* Bytes waiting in the hardware RX FIFO (low half of LEVEL). */
static inline u32 ESPSPI_rxLevel(void)
{
    return ESPSPI_readReg(MBWB_ESPSPI_LEVEL_REG) & MBWB_ESPSPI_RX_FIELD_MASK;
}

/* Bytes the ESP32 has not read yet (TX FIFO plus the one-byte output stage). */
static inline u32 ESPSPI_txLevel(void)
{
    return ESPSPI_readReg(MBWB_ESPSPI_LEVEL_REG) >> MBWB_ESPSPI_TX_FIELD_SHIFT;
}

/* Disable interrupts, returning the previous MSR so the state can be restored. */
static inline u32 ESPSPI_enterCritical(void)
{
    u32 Msr = mfmsr();
    microblaze_disable_interrupts();
    return Msr;
}

static inline void ESPSPI_exitCritical(u32 Msr)
{
    if ((Msr & ESPSPI_MSR_IE) != 0U)
    {
        microblaze_enable_interrupts();
    }
}

/* Set/clear persistent CTRL bits and write CTRL (plus one-shot bits). */
static void ESPSPI_updateCtrl(u32 SetMask, u32 ClearMask, u32 PulseMask)
{
    u32 Msr = ESPSPI_enterCritical();

    CtrlShadow = (CtrlShadow & ~ClearMask) | SetMask;
    ESPSPI_writeReg(MBWB_ESPSPI_CTRL_REG, CtrlShadow | PulseMask);

    ESPSPI_exitCritical(Msr);
}

/* Number of bytes in the software ring. */
/* (Unsigned subtraction of the free-running counters is correct across
 * 32-bit wrap-around.) */
static inline u32 ESPSPI_ringCount(void)
{
    return RxHead - RxTail;
}

/* Resume a paused RX interrupt once the application has drained half the ring. */
static void ESPSPI_maybeResumeRxIrq(void)
{
    /* Resuming only at half-empty (hysteresis) avoids an interrupt per byte
     * when the ring is nearly full. */
    if (RxIrqPaused &&
        ((MBWB_ESPSPI_RX_RING_SIZE - ESPSPI_ringCount()) >= (MBWB_ESPSPI_RX_RING_SIZE / 2U)))
    {
        u32 Msr = ESPSPI_enterCritical();

        /* Re-check inside the critical section: the flags may have changed. */
        if (RxIrqPaused && RxIntrMode)
        {
            RxIrqPaused = false;
            CtrlShadow |= MBWB_ESPSPI_CTRL_RX_IRQ_EN_MASK;
            ESPSPI_writeReg(MBWB_ESPSPI_CTRL_REG, CtrlShadow);
        }

        ESPSPI_exitCritical(Msr);
    }
}

/* Copy bytes out of the software ring. */
/* Consumer side of the single-producer / single-consumer ring: snapshot the
 * head once, copy, then publish the new tail with a single store. */
static u32 ESPSPI_ringRead(u8 *Buffer, u32 MaxLength)
{
    u32 Head = RxHead;
    u32 Tail = RxTail;
    u32 Count = 0U;

    while ((Tail != Head) && (Count < MaxLength))
    {
        Buffer[Count] = RxRing[Tail & ESPSPI_RING_MASK];
        Tail++;
        Count++;
    }

    RxTail = Tail;

    if (Count != 0U)
    {
        ESPSPI_maybeResumeRxIrq();
    }

    return Count;
}

/* Copy bytes straight out of the hardware RX FIFO (polled mode only). */
static u32 ESPSPI_hwRead(u8 *Buffer, u32 MaxLength)
{
    u32 Count = 0U;

    while (Count < MaxLength)
    {
        u32 Level = ESPSPI_rxLevel();

        if (Level == 0U)
        {
            break;
        }

        /* Bulk: one bus read pops 4 bytes, first byte in bits [7:0]. */
        while ((Level >= 4U) && ((MaxLength - Count) >= 4U))
        {
            u32 Word = ESPSPI_readReg(MBWB_ESPSPI_RXDATA32_REG);

            Buffer[Count]      = (u8)Word;
            Buffer[Count + 1U] = (u8)(Word >> 8);
            Buffer[Count + 2U] = (u8)(Word >> 16);
            Buffer[Count + 3U] = (u8)(Word >> 24);
            Count += 4U;
            Level -= 4U;
        }

        /* Tail: the remaining 1-3 bytes one at a time. */
        while ((Level > 0U) && (Count < MaxLength))
        {
            Buffer[Count] = (u8)ESPSPI_readReg(MBWB_ESPSPI_RXDATA_REG);
            Count++;
            Level--;
        }
    }

    return Count;
}

/* Latch a new mailbox word (caller has seen STATUS.MBOX set). */
static void ESPSPI_takeMailbox(void)
{
    ESPSPI_writeReg(MBWB_ESPSPI_STATUS_REG, MBWB_ESPSPI_STATUS_MBOX_MASK);
    MailboxValue = ESPSPI_readReg(MBWB_ESPSPI_MAILBOX_REG);
    MailboxNew   = true;
}

/* -------------------------------------------------------------------------- */
/*  Initialization and status                                                 */
/* -------------------------------------------------------------------------- */

/***** MBWB_ESPSPI_initialize() - Verify the peripheral and reset the link. *****/
int MBWB_ESPSPI_initialize(UINTPTR BaseAddress)
{
    u32 FifoSizes;

    EspBase = BaseAddress;

    if (ESPSPI_readReg(MBWB_ESPSPI_ID_REG) != MBWB_ESPSPI_ID_VALUE)
    {
        return XST_DEVICE_NOT_FOUND;
    }

    /* Everything off, both FIFOs emptied, all flags cleared. */
    CtrlShadow       = 0U;
    RxIntrMode       = false;
    RxIrqPaused      = false;
    RxHead           = 0U;
    RxTail           = 0U;
    IntrCount        = 0U;
    MailboxNew       = false;
    MailboxValue     = 0U;
    EventCallback    = NULL;
    EventCallbackRef = NULL;

    ESPSPI_writeReg(MBWB_ESPSPI_CTRL_REG,
                    MBWB_ESPSPI_CTRL_RX_FLUSH_MASK | MBWB_ESPSPI_CTRL_TX_FLUSH_MASK);
    ESPSPI_writeReg(MBWB_ESPSPI_STATUS_REG, MBWB_ESPSPI_STATUS_W1C_MASK);
    ESPSPI_writeReg(MBWB_ESPSPI_USER_REG, 0U);
    ESPSPI_writeReg(MBWB_ESPSPI_TXTHRESH_REG, 0U);

    /* FIFO depths are hardware parameters; read them rather than assume. */
    FifoSizes  = ESPSPI_readReg(MBWB_ESPSPI_FIFOSZ_REG);
    RxFifoSize = FifoSizes & MBWB_ESPSPI_RX_FIELD_MASK;
    TxFifoSize = FifoSizes >> MBWB_ESPSPI_TX_FIELD_SHIFT;

    MBWB_ESPSPI_setRxInterruptThreshold(MBWB_ESPSPI_DEFAULT_RX_THRESHOLD);

    return XST_SUCCESS;
}

/***** MBWB_ESPSPI_getStatus() *****/
u32 MBWB_ESPSPI_getStatus(void)
{
    return ESPSPI_readReg(MBWB_ESPSPI_STATUS_REG);
}

/***** MBWB_ESPSPI_getErrors() *****/
u32 MBWB_ESPSPI_getErrors(void)
{
    return ESPSPI_readReg(MBWB_ESPSPI_STATUS_REG) & MBWB_ESPSPI_ERR_ALL;
}

/***** MBWB_ESPSPI_clearErrors() - Error bits are write-one-to-clear. *****/
void MBWB_ESPSPI_clearErrors(u32 Mask)
{
    ESPSPI_writeReg(MBWB_ESPSPI_STATUS_REG, Mask & MBWB_ESPSPI_ERR_ALL);
}

u32 MBWB_ESPSPI_getRxFifoSize(void)
{
    return RxFifoSize;
}

u32 MBWB_ESPSPI_getTxFifoSize(void)
{
    return TxFifoSize;
}

/***** MBWB_ESPSPI_isBusy() *****/
bool MBWB_ESPSPI_isBusy(void)
{
    return (ESPSPI_readReg(MBWB_ESPSPI_STATUS_REG) & MBWB_ESPSPI_STATUS_CS_ACTIVE_MASK) != 0U;
}

/***** MBWB_ESPSPI_getTransferCount() *****/
u32 MBWB_ESPSPI_getTransferCount(void)
{
    return ESPSPI_readReg(MBWB_ESPSPI_XFERCNT_REG) & 0xFFFFU;
}

/***** MBWB_ESPSPI_getLastWriteLength() *****/
u32 MBWB_ESPSPI_getLastWriteLength(void)
{
    return ESPSPI_readReg(MBWB_ESPSPI_LASTLEN_REG);
}

/* -------------------------------------------------------------------------- */
/*  Signalling the ESP32                                                      */
/* -------------------------------------------------------------------------- */

/*
 * Three ways for the FPGA to signal the ESP32 (which is the SPI master and so
 * starts every transfer):
 *   - USER status: a 16-bit value returned in the 8-byte header at the start
 *     of every SPI transaction (the application uses it to report its state);
 *   - ESP_ATTN: a dedicated output pin the ESP32 watches, driven by software
 *     (setAttention) OR-ed with "TX data is waiting" when ATTN_AUTO is on.
 */
/***** MBWB_ESPSPI_setUserStatus() *****/
void MBWB_ESPSPI_setUserStatus(u16 Status)
{
    ESPSPI_writeReg(MBWB_ESPSPI_USER_REG, (u32)Status);
}

/***** MBWB_ESPSPI_getUserStatus() *****/
u16 MBWB_ESPSPI_getUserStatus(void)
{
    return (u16)ESPSPI_readReg(MBWB_ESPSPI_USER_REG);
}

/***** MBWB_ESPSPI_setAttention() *****/
void MBWB_ESPSPI_setAttention(bool Assert)
{
    if (Assert)
    {
        ESPSPI_updateCtrl(MBWB_ESPSPI_CTRL_ATTN_MASK, 0U, 0U);
    }
    else
    {
        ESPSPI_updateCtrl(0U, MBWB_ESPSPI_CTRL_ATTN_MASK, 0U);
    }
}

/***** MBWB_ESPSPI_setAttentionAuto() *****/
void MBWB_ESPSPI_setAttentionAuto(bool Enable)
{
    if (Enable)
    {
        ESPSPI_updateCtrl(MBWB_ESPSPI_CTRL_ATTN_AUTO_MASK, 0U, 0U);
    }
    else
    {
        ESPSPI_updateCtrl(0U, MBWB_ESPSPI_CTRL_ATTN_AUTO_MASK, 0U);
    }
}

/* -------------------------------------------------------------------------- */
/*  Mailbox                                                                   */
/* -------------------------------------------------------------------------- */

/***** MBWB_ESPSPI_getMailbox() *****/
/* Returns true (and the word) once per new mailbox write from the ESP32.  In
 * interrupt mode the handler has already latched it; in polled mode it is
 * latched here.  Runs with interrupts off so the flag and value stay paired. */
bool MBWB_ESPSPI_getMailbox(u32 *Value)
{
    bool Got = false;
    u32  Msr = ESPSPI_enterCritical();

    /* In polled mode nothing else clears STATUS.MBOX, so check it here. */
    if (!RxIntrMode &&
        ((ESPSPI_readReg(MBWB_ESPSPI_STATUS_REG) & MBWB_ESPSPI_STATUS_MBOX_MASK) != 0U))
    {
        ESPSPI_takeMailbox();
    }

    if (MailboxNew)
    {
        *Value     = MailboxValue;
        MailboxNew = false;
        Got        = true;
    }

    ESPSPI_exitCritical(Msr);
    return Got;
}

/* -------------------------------------------------------------------------- */
/*  Transmit                                                                  */
/* -------------------------------------------------------------------------- */

/***** MBWB_ESPSPI_txFree() *****/
u32 MBWB_ESPSPI_txFree(void)
{
    /* LEVEL counts the output stage too, so the usable space is one more. */
    u32 Level = ESPSPI_txLevel();
    u32 Space = TxFifoSize + 1U;

    return (Level < Space) ? (Space - Level) : 0U;
}

/***** MBWB_ESPSPI_txPending() *****/
u32 MBWB_ESPSPI_txPending(void)
{
    return ESPSPI_txLevel();
}

/***** MBWB_ESPSPI_waitTxEmpty() *****/
bool MBWB_ESPSPI_waitTxEmpty(u32 TimeoutUs)
{
    u32 Waited = 0U;

    while (ESPSPI_txLevel() != 0U)
    {
        if ((TimeoutUs != 0U) && (Waited >= TimeoutUs))
        {
            return false;
        }

        usleep(ESPSPI_POLL_STEP_US);
        Waited += ESPSPI_POLL_STEP_US;
    }

    return true;
}

/***** MBWB_ESPSPI_tryWrite() - Queue what fits now; 4 bytes per bus write. *****/
u32 MBWB_ESPSPI_tryWrite(const u8 *Data, u32 Length)
{
    /*
     * txFree() can be one higher than the FIFO alone while the output stage is
     * being refilled; never count on that extra byte, so a write never has to
     * wait for the hardware.
     */
    u32 Free  = MBWB_ESPSPI_txFree();
    u32 Count = 0U;

    Free = (Free > 0U) ? (Free - 1U) : 0U;

    while ((Count < Length) && (Free > 0U))
    {
        /* Pack 4 bytes per TXDATA32 write (first byte in [7:0]) while both
         * data and space allow; otherwise fall back to single bytes. */
        if (((Length - Count) >= 4U) && (Free >= 4U))
        {
            u32 Word = (u32)Data[Count]
                     | ((u32)Data[Count + 1U] << 8)
                     | ((u32)Data[Count + 2U] << 16)
                     | ((u32)Data[Count + 3U] << 24);

            ESPSPI_writeReg(MBWB_ESPSPI_TXDATA32_REG, Word);
            Count += 4U;
            Free  -= 4U;
        }
        else
        {
            ESPSPI_writeReg(MBWB_ESPSPI_TXDATA_REG, (u32)Data[Count]);
            Count++;
            Free--;
        }
    }

    return Count;
}

/***** MBWB_ESPSPI_write() - Queue everything, waiting for space as needed. *****/
/* Busy-waits until the ESP32 has read enough to make room; there is no
 * timeout, so only use it when the ESP32 is known to be reading. */
void MBWB_ESPSPI_write(const u8 *Data, u32 Length)
{
    while (Length > 0U)
    {
        u32 Sent = MBWB_ESPSPI_tryWrite(Data, Length);

        Data   += Sent;
        Length -= Sent;
    }
}

/***** MBWB_ESPSPI_writeByte() *****/
void MBWB_ESPSPI_writeByte(u8 Byte)
{
    MBWB_ESPSPI_write(&Byte, 1U);
}

/***** MBWB_ESPSPI_writeString() *****/
void MBWB_ESPSPI_writeString(const char *String)
{
    u32 Length = 0U;

    while (String[Length] != '\0')
    {
        Length++;
    }

    MBWB_ESPSPI_write((const u8 *)String, Length);
}

/***** MBWB_ESPSPI_flushTx() *****/
void MBWB_ESPSPI_flushTx(void)
{
    ESPSPI_updateCtrl(0U, 0U, MBWB_ESPSPI_CTRL_TX_FLUSH_MASK);
}

/* -------------------------------------------------------------------------- */
/*  Receive                                                                   */
/* -------------------------------------------------------------------------- */

/***** MBWB_ESPSPI_rxAvailable() *****/
/* In interrupt mode all received bytes are (or will be) in the ring; in
 * polled mode the hardware FIFO counts too. */
u32 MBWB_ESPSPI_rxAvailable(void)
{
    u32 Count = ESPSPI_ringCount();

    if (!RxIntrMode)
    {
        Count += ESPSPI_rxLevel();
    }

    return Count;
}

/***** MBWB_ESPSPI_read() - Ring first (left over from interrupt mode), then FIFO. *****/
u32 MBWB_ESPSPI_read(u8 *Buffer, u32 MaxLength)
{
    u32 Count = ESPSPI_ringRead(Buffer, MaxLength);

    if (!RxIntrMode && (Count < MaxLength))
    {
        Count += ESPSPI_hwRead(&Buffer[Count], MaxLength - Count);
    }

    return Count;
}

/***** MBWB_ESPSPI_readWords() - Whole 32-bit words straight from the FIFO. *****/
/*
 * The three bulk readers below share one shape: polled mode only (in
 * interrupt mode the handler owns the FIFO), read as many whole units as are
 * waiting, and return without blocking when the FIFO runs dry.  They differ
 * in the data register they pop and therefore in the unit size:
 *   readWords      RXDATA32   4 raw bytes per word
 *   readPixels     RXPIX32    4 bytes = two RGB565 pixels, byte-swapped by
 *                             the hardware into the CPU's order
 *   readPixels888  RXPIX888   6 bytes = two RGB888 pixels, converted to two
 *                             RGB565 pixels in one word by the hardware
 */
u32 MBWB_ESPSPI_readWords(u32 *Words, u32 MaxWords)
{
    u32 Count = 0U;

    if (RxIntrMode || (Words == NULL))
    {
        return 0U;
    }

    while (Count < MaxWords)
    {
        u32 Avail = ESPSPI_rxLevel() >> 2;

        if (Avail == 0U)
        {
            break;
        }
        if (Avail > (MaxWords - Count))
        {
            Avail = MaxWords - Count;
        }
        while (Avail-- != 0U)
        {
            Words[Count++] = ESPSPI_readReg(MBWB_ESPSPI_RXDATA32_REG);
        }
    }

    return Count;
}

/***** MBWB_ESPSPI_readPixels() - Pixel pairs, bytes swapped by the hardware. *****/
u32 MBWB_ESPSPI_readPixels(u32 *Words, u32 MaxWords)
{
    u32 Count = 0U;

    if (RxIntrMode || (Words == NULL))
    {
        return 0U;
    }

    while (Count < MaxWords)
    {
        u32 Avail = ESPSPI_rxLevel() >> 2;

        if (Avail == 0U)
        {
            break;
        }
        if (Avail > (MaxWords - Count))
        {
            Avail = MaxWords - Count;
        }
        while (Avail-- != 0U)
        {
            Words[Count++] = ESPSPI_readReg(MBWB_ESPSPI_RXPIX32_REG);
        }
    }

    return Count;
}

/***** MBWB_ESPSPI_readPixels888() - RGB888 pairs converted to RGB565 by the hardware. *****/
u32 MBWB_ESPSPI_readPixels888(u32 *Words, u32 MaxWords)
{
    u32 Count = 0U;

    if (RxIntrMode || (Words == NULL))
    {
        return 0U;
    }

    while (Count < MaxWords)
    {
        u32 Avail = ESPSPI_rxLevel() / 6U;      /* 6 bytes per pixel pair */

        if (Avail == 0U)
        {
            break;
        }
        if (Avail > (MaxWords - Count))
        {
            Avail = MaxWords - Count;
        }
        while (Avail-- != 0U)
        {
            Words[Count++] = ESPSPI_readReg(MBWB_ESPSPI_RXPIX888_REG);
        }
    }

    return Count;
}

/***** Hardware CRC-32 and downscaler (wb_esp_spi v2.0) *****/
/*
 * The peripheral computes a CRC-32 over every byte it receives, so the
 * application can check an upload against the CRC the ESP32 sends without
 * touching the data in software.  Writing RXCRC restarts the CRC.
 */
void MBWB_ESPSPI_crcRestart(void)
{
    ESPSPI_writeReg(MBWB_ESPSPI_RXCRC_REG, 0U);
}

u32 MBWB_ESPSPI_getCrc(void)
{
    return ESPSPI_readReg(MBWB_ESPSPI_RXCRC_REG);
}

/* Route the incoming raw image (RGB565, or RGB888 with Depth24) through the
 * 320x320 -> 128x128 downscaler into the CNN's input memory as it arrives.
 * getDownscaleCount() reports progress. */
void MBWB_ESPSPI_downscaleStart(bool Enable, bool Depth24)
{
    ESPSPI_writeReg(MBWB_ESPSPI_DSCTRL_REG,
                    (Enable ? MBWB_ESPSPI_DSCTRL_EN_MASK : 0U) |
                    (Depth24 ? MBWB_ESPSPI_DSCTRL_DEPTH24_MASK : 0U));
}

u32 MBWB_ESPSPI_getDownscaleCount(void)
{
    return ESPSPI_readReg(MBWB_ESPSPI_DSCOUNT_REG) & MBWB_ESPSPI_DSCOUNT_MASK;
}

/***** Hardware JPEG decoder (wb_esp_spi v2.2) *****/
/* JAVAIL reports whether the bitstream includes the decoder. */
bool MBWB_ESPSPI_jpegAvailable(void)
{
    return (ESPSPI_readReg(MBWB_ESPSPI_DSCTRL_REG) & MBWB_ESPSPI_DSCTRL_JAVAIL_MASK) != 0U;
}

/*
 * Arm the decoder for a JPEG file of Length bytes arriving over SPI.  The
 * received bytes go into the decoder instead of the RX FIFO.  Its output can go
 * to the downscaler / CNN input (Downscale) and/or to a 2 KB pixel FIFO as
 * RGB565 pixels for the CPU to draw (PixOut).  While JPEG mode is on, the
 * normal read functions and the RX level read that pixel FIFO, so the raw
 * RGB565 code path reads decoded pixels unchanged.
 */
void MBWB_ESPSPI_jpegStart(u32 Length, bool Downscale, bool PixOut)
{
    /* Length first: the DSCTRL write starts the decoder. */
    ESPSPI_writeReg(MBWB_ESPSPI_JPEGLEN_REG, Length & MBWB_ESPSPI_JPEGLEN_MASK);
    ESPSPI_writeReg(MBWB_ESPSPI_DSCTRL_REG,
                    MBWB_ESPSPI_DSCTRL_JPEG_MASK |
                    (Downscale ? MBWB_ESPSPI_DSCTRL_EN_MASK : 0U) |
                    (PixOut ? MBWB_ESPSPI_DSCTRL_PIXOUT_MASK : 0U));
}

void MBWB_ESPSPI_jpegStop(void)
{
    ESPSPI_writeReg(MBWB_ESPSPI_DSCTRL_REG, 0U);
}

/* Status helpers: bytes given to the decoder since jpegStart(), the raw
 * DSCTRL register (JDONE / JERROR / ...), and the width [15:0] / height
 * [31:16] from the JPEG's frame header (0 until the header has been read). */
u32 MBWB_ESPSPI_jpegCount(void)
{
    return ESPSPI_readReg(MBWB_ESPSPI_JPEGCNT_REG) & MBWB_ESPSPI_JPEGLEN_MASK;
}

u32 MBWB_ESPSPI_getDownscaleControl(void)
{
    return ESPSPI_readReg(MBWB_ESPSPI_DSCTRL_REG);
}

u32 MBWB_ESPSPI_jpegSize(void)
{
    return ESPSPI_readReg(MBWB_ESPSPI_JPEGSIZE_REG);
}

/***** MBWB_ESPSPI_readExact() - Wait for Length bytes or an idle timeout. *****/
/* The timeout counts idle time only: it restarts whenever data arrives, so a
 * long transfer that keeps moving never times out.  TimeoutUs = 0 waits
 * forever.  Returns the number of bytes actually read. */
u32 MBWB_ESPSPI_readExact(u8 *Buffer, u32 Length, u32 TimeoutUs)
{
    u32 Count = 0U;
    u32 Idle  = 0U;

    while (Count < Length)
    {
        u32 Got = MBWB_ESPSPI_read(&Buffer[Count], Length - Count);

        if (Got != 0U)
        {
            Count += Got;
            Idle   = 0U;
            continue;
        }

        if ((TimeoutUs != 0U) && (Idle >= TimeoutUs))
        {
            break;
        }

        usleep(ESPSPI_POLL_STEP_US);
        Idle += ESPSPI_POLL_STEP_US;
    }

    return Count;
}

/***** MBWB_ESPSPI_readByte() *****/
int MBWB_ESPSPI_readByte(void)
{
    u8 Byte;

    if (MBWB_ESPSPI_read(&Byte, 1U) == 1U)
    {
        return (int)Byte;
    }

    return -1;
}

/***** MBWB_ESPSPI_flushRx() *****/
/* Discard everything received: pulse the hardware RX flush and empty the
 * software ring, atomically with respect to the interrupt handler. */
void MBWB_ESPSPI_flushRx(void)
{
    u32 Msr = ESPSPI_enterCritical();

    ESPSPI_writeReg(MBWB_ESPSPI_CTRL_REG, CtrlShadow | MBWB_ESPSPI_CTRL_RX_FLUSH_MASK);
    RxTail = RxHead;

    ESPSPI_exitCritical(Msr);

    ESPSPI_maybeResumeRxIrq();
}

/* -------------------------------------------------------------------------- */
/*  Interrupt-driven receive                                                  */
/* -------------------------------------------------------------------------- */

/***** MBWB_ESPSPI_setRxInterruptThreshold() *****/
void MBWB_ESPSPI_setRxInterruptThreshold(u32 Threshold)
{
    /*
     * Keep the threshold well below the FIFO size: the ESP32 stops sending
     * when the FIFO is full, so a threshold that can never be reached would
     * leave data waiting for the end-of-write interrupt.
     */
    u32 MaxThreshold = (RxFifoSize != 0U) ? (RxFifoSize / 2U) : 1U;

    if (Threshold == 0U)
    {
        Threshold = 1U;
    }
    if (Threshold > MaxThreshold)
    {
        Threshold = MaxThreshold;
    }

    ESPSPI_writeReg(MBWB_ESPSPI_RXTHRESH_REG, Threshold);
}

/***** MBWB_ESPSPI_enableRxInterrupt() *****/
void MBWB_ESPSPI_enableRxInterrupt(bool Enable)
{
    u32 Msr = ESPSPI_enterCritical();

    RxIntrMode  = Enable;
    RxIrqPaused = false;

    if (Enable)
    {
        /* Stale end-of-write flags would interrupt at once; drop them. */
        ESPSPI_writeReg(MBWB_ESPSPI_STATUS_REG, MBWB_ESPSPI_STATUS_XFER_DONE_MASK);
        CtrlShadow |= ESPSPI_RX_INTR_BITS;
    }
    else
    {
        CtrlShadow &= ~ESPSPI_RX_INTR_BITS;
    }

    ESPSPI_writeReg(MBWB_ESPSPI_CTRL_REG, CtrlShadow);

    ESPSPI_exitCritical(Msr);
}

/***** MBWB_ESPSPI_setCallback() *****/
void MBWB_ESPSPI_setCallback(MBWB_ESPSPI_Callback Callback, void *CallbackRef)
{
    u32 Msr = ESPSPI_enterCritical();

    EventCallback    = Callback;
    EventCallbackRef = CallbackRef;

    ESPSPI_exitCritical(Msr);
}

/***** MBWB_ESPSPI_interruptHandler() - Clear every IRQ source, draining RX. *****/
void MBWB_ESPSPI_interruptHandler(void *CallbackRef)
{
    /* Work on local copies of the ring indices; RxHead is published once
     * the bytes are actually in the ring. */
    u32 Head   = RxHead;
    u32 Tail   = RxTail;
    u32 Events = 0U;

    (void)CallbackRef;
    IntrCount++;

    /*
     * Keep servicing until a full pass finds nothing to do.  The INTC input
     * is edge-triggered, so returning while any source is still active would
     * lose that interrupt for good.
     */
    for (;;)
    {
        u32 Status = ESPSPI_readReg(MBWB_ESPSPI_STATUS_REG);
        u32 Level  = ESPSPI_rxLevel();
        u32 Space  = MBWB_ESPSPI_RX_RING_SIZE - (Head - Tail);
        bool Busy  = false;

        /* End of a WRITE transaction: clear first, then drain what it sent. */
        if ((Status & MBWB_ESPSPI_STATUS_XFER_DONE_MASK) != 0U)
        {
            ESPSPI_writeReg(MBWB_ESPSPI_STATUS_REG, MBWB_ESPSPI_STATUS_XFER_DONE_MASK);
            Events |= MBWB_ESPSPI_EVENT_XFER;
            Busy = true;
        }

        if ((Status & MBWB_ESPSPI_STATUS_MBOX_MASK) != 0U)
        {
            ESPSPI_takeMailbox();
            Events |= MBWB_ESPSPI_EVENT_MAILBOX;
            Busy = true;
        }

        if ((Level != 0U) && !RxIrqPaused)
        {
            if (Space == 0U)
            {
                /*
                 * Ring full: stop the RX interrupt (its part of the IRQ line
                 * drops) and leave the rest in the hardware FIFO. The ESP32
                 * sees RX_FREE shrink and waits. The read functions resume it.
                 */
                RxIrqPaused = true;
                CtrlShadow &= ~MBWB_ESPSPI_CTRL_RX_IRQ_EN_MASK;
                ESPSPI_writeReg(MBWB_ESPSPI_CTRL_REG, CtrlShadow);
            }
            else
            {
                while ((Level >= 4U) && (Space >= 4U))
                {
                    u32 Word = ESPSPI_readReg(MBWB_ESPSPI_RXDATA32_REG);

                    RxRing[Head & ESPSPI_RING_MASK] = (u8)Word;
                    RxRing[(Head + 1U) & ESPSPI_RING_MASK] = (u8)(Word >> 8);
                    RxRing[(Head + 2U) & ESPSPI_RING_MASK] = (u8)(Word >> 16);
                    RxRing[(Head + 3U) & ESPSPI_RING_MASK] = (u8)(Word >> 24);
                    Head  += 4U;
                    Level -= 4U;
                    Space -= 4U;
                }

                while ((Level > 0U) && (Space > 0U))
                {
                    RxRing[Head & ESPSPI_RING_MASK] =
                        (u8)ESPSPI_readReg(MBWB_ESPSPI_RXDATA_REG);
                    Head++;
                    Level--;
                    Space--;
                }

                RxHead  = Head;     /* publish after the bytes are in the ring */
                Events |= MBWB_ESPSPI_EVENT_RX;
            }

            Busy = true;
        }

        if (!Busy)
        {
            break;      /* every source is clear: the IRQ line is low again */
        }
    }

    /* Tell the application what happened (once, with all events OR-ed). */
    if ((Events != 0U) && (EventCallback != NULL))
    {
        EventCallback(EventCallbackRef, Events);
    }
}

/***** MBWB_ESPSPI_enableMailboxInterrupt() - Polled receive, mailbox IRQ. *****/
void MBWB_ESPSPI_enableMailboxInterrupt(bool Enable)
{
    if (Enable)
    {
        ESPSPI_updateCtrl(MBWB_ESPSPI_CTRL_MBOX_IRQ_EN_MASK, 0U, 0U);
    }
    else
    {
        ESPSPI_updateCtrl(0U, MBWB_ESPSPI_CTRL_MBOX_IRQ_EN_MASK, 0U);
    }
}

/***** MBWB_ESPSPI_getInterruptCount() *****/
u32 MBWB_ESPSPI_getInterruptCount(void)
{
    return IntrCount;
}
