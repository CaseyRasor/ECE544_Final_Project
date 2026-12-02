/**
 * @file    test_mbwb_espspi.c
 * @brief   Self-test and link application for the MBWB ESP32 SPI link.
 *
 * @date    20-Nov-2026
 * @version 1.0
 *
 * @detail
 * Part 1 - self-test (no ESP32 traffic needed). The FPGA cannot loop SPI back
 * to itself (the ESP32 drives the clock), so this checks everything the
 * MicroBlaze side can see:
 *   1. ID and FIFO sizes
 *   2. user status word
 *   3. TX queue level and flush
 *   4. attention line (manual and automatic)
 *   5. empty RX side and clean error flags
 * The user status word stays 0 ("not ready") during the self-test, so ESP32
 * firmware that waits for TEST_ESPSPI_STATUS_READY leaves the FIFOs alone.
 *
 * Part 2 - link mode. Sets the READY bit in the user status word, turns on
 * automatic ATTN (high while replies are waiting), and serves two kinds of
 * traffic from the ESP32:
 *
 *   - Text: every line the ESP32 WRITEs is printed on the USB-UART terminal
 *     and answered with "FPGA got <n> bytes: <line>\r\n". The end of a WRITE
 *     transaction also ends a line, so firmware that sends no newline works.
 *
 *   - Bulk test: the ESP32 writes mailbox word 0x01LLLLLL (command 0x01,
 *     L = byte count, up to 16 MB), polls until the user status word in the
 *     header has the BULK bit (0x0002) set, then WRITEs L bytes of any data
 *     (e.g. a 320 x 320 RGB565 image = 204800 bytes), sizing each WRITE by
 *     the RX_FREE it was last given. Waiting for BULK guarantees the FPGA
 *     never mistakes bulk bytes for text. The FPGA reads them in chunks,
 *     computes the CRC-32 and answers "BULK <n> bytes crc32=<hex>\r\n". The
 *     CRC is the standard (zlib / Ethernet) CRC-32, the same value as
 *     esp_rom_crc32_le(0, data, len) on the ESP32. The ESP32 can time the
 *     transfer to measure link throughput.
 *
 * The ESP32 reads replies whenever ATTN is high (or TX_AVAIL in any header
 * is non-zero) using a READ transaction of TX_AVAIL bytes.
 *
 * Wiring (Pmod JB, see the constraints file):
 *   JB4  ESP_CS_N <- ESP32 GPIO10      JB10 ESP_MOSI <- ESP32 GPIO11
 *   JB3  ESP_SCLK <- ESP32 GPIO12      JB9  ESP_MISO -> ESP32 GPIO13
 *   JB1  ESP_ATTN -> ESP32 ATTN GPIO   GND  -- ESP32 GND  (JB2 is quad IO3 since v2.0)
 *   (power the ESP32 from its own USB)
 * SPI mode 0, MSB first, 10 MHz to start (20 MHz max).
 */
/* SPDX-License-Identifier: MIT */

#include "MBWB_ESPSPI.h"
#include "MBWB_HW.h"

#include "sleep.h"
#include "xil_printf.h"
#include "xil_types.h"
#include "xstatus.h"
#include "xinterrupt_wrap.h"
#include "xparameters.h"

#include <stdbool.h>

/* -------------------------------------------------------------------------- */
/*  Test configuration                                                        */
/* -------------------------------------------------------------------------- */

#define TEST_ESPSPI_LINE_MAX          256U
#define TEST_ESPSPI_BULK_CHUNK        4096U
#define TEST_ESPSPI_BULK_TIMEOUT_US   2000000U    /* 2 s with no data = give up */

/* User status word bits (sent to the ESP32 in every SPI header). */
#define TEST_ESPSPI_STATUS_READY      0x0001U     /* FPGA app is in link mode */
#define TEST_ESPSPI_STATUS_BULK       0x0002U     /* bulk transfer in progress */

/* Mailbox commands: [31:24] command, [23:0] argument. */
#define TEST_ESPSPI_MBOX_CMD(Word)    ((Word) >> 24)
#define TEST_ESPSPI_MBOX_ARG(Word)    ((Word) & 0x00FFFFFFU)
#define TEST_ESPSPI_MBOX_BULK         0x01U       /* argument = byte count */

/*
 * The ESP link shares the AXI interrupt controller with the timers; use the
 * BSP-generated interrupt-parent encoding (same approach as the MBWB demos).
 */
#if defined(XPAR_XTMRCTR_1_INTERRUPT_PARENT)
#define TEST_ESPSPI_INTERRUPT_PARENT  XPAR_XTMRCTR_1_INTERRUPT_PARENT
#elif defined(XPAR_XTMRCTR_0_INTERRUPT_PARENT)
#define TEST_ESPSPI_INTERRUPT_PARENT  XPAR_XTMRCTR_0_INTERRUPT_PARENT
#else
#error "Cannot find the interrupt-controller parent in xparameters.h"
#endif

/* -------------------------------------------------------------------------- */
/*  Private data and helper prototypes                                        */
/* -------------------------------------------------------------------------- */

static u32 TestsRun;
static u32 TestsFailed;
static u32 Crc32Table[256];

static u8  BulkBuf[TEST_ESPSPI_BULK_CHUNK];

/* Set by the interrupt callback: a WRITE transaction ended. */
static volatile bool XferEnded;

static void TEST_ESPSPI_check(bool Passed, const char *What);
static void TEST_ESPSPI_selfTest(void);
static void TEST_ESPSPI_linkMode(void);
static void TEST_ESPSPI_crcInit(void);
static u32  TEST_ESPSPI_crcUpdate(u32 Crc, const u8 *Data, u32 Length);
static void TEST_ESPSPI_writeDec(u32 Value);
static void TEST_ESPSPI_writeHex(u32 Value);

/* -------------------------------------------------------------------------- */
/*  Main application                                                          */
/* -------------------------------------------------------------------------- */

int main(void)
{
    int Status;

    xil_printf("\r\n");
    xil_printf("MBWB ESP32 SPI link test\r\n");
    xil_printf("--------------------------------------------------\r\n");
    xil_printf("Initializing the ESP SPI driver at 0x%08lx...\r\n",
               (unsigned long)MBWB_ESPSPI_BASEADDR);

    Status = MBWB_ESPSPI_initialize(MBWB_ESPSPI_BASEADDR);

    if (Status != XST_SUCCESS)
    {
        xil_printf("ERROR: ESP SPI peripheral not found (ID register mismatch)\r\n");
        xil_printf("       Is the SPI bitstream loaded? (the UART version has ID ES32)\r\n");
        return XST_FAILURE;
    }

    xil_printf("FIFOs: RX %u bytes, TX %u bytes\r\n",
               (unsigned)MBWB_ESPSPI_getRxFifoSize(), (unsigned)MBWB_ESPSPI_getTxFifoSize());

    Status = XSetupInterruptSystem(NULL,
                                   (XInterruptHandler)MBWB_ESPSPI_interruptHandler,
                                   MBWB_ESPSPI_INTERRUPT_ID,
                                   TEST_ESPSPI_INTERRUPT_PARENT,
                                   XINTERRUPT_DEFAULT_PRIORITY);

    if (Status != XST_SUCCESS)
    {
        xil_printf("ERROR: could not connect the ESP interrupt (ID %u)\r\n",
                   (unsigned)MBWB_ESPSPI_INTERRUPT_ID);
        return XST_FAILURE;
    }

    TEST_ESPSPI_crcInit();

    /* ---------------- Part 1: self-test ---------------- */
    xil_printf("\r\nPart 1: self-test (MicroBlaze side only)\r\n");
    TEST_ESPSPI_selfTest();
    xil_printf("\r\nSelf-test: %u checks, %u failed -> %s\r\n",
               (unsigned)TestsRun, (unsigned)TestsFailed,
               (TestsFailed == 0U) ? "PASSED" : "FAILED");

    /* ---------------- Part 2: talk to the ESP32 ---------------- */
    TEST_ESPSPI_linkMode();     /* does not return */

    return XST_SUCCESS;
}

/* -------------------------------------------------------------------------- */
/*  Helpers                                                                   */
/* -------------------------------------------------------------------------- */

static void TEST_ESPSPI_check(bool Passed, const char *What)
{
    TestsRun++;

    if (!Passed)
    {
        TestsFailed++;
    }

    xil_printf("  [%s] %s\r\n", Passed ? "PASS" : "FAIL", What);
}

/* Standard reflected CRC-32 (polynomial 0xEDB88320), table driven. */
static void TEST_ESPSPI_crcInit(void)
{
    u32 I;
    u32 K;

    for (I = 0U; I < 256U; I++)
    {
        u32 C = I;

        for (K = 0U; K < 8U; K++)
        {
            C = ((C & 1U) != 0U) ? (0xEDB88320U ^ (C >> 1)) : (C >> 1);
        }

        Crc32Table[I] = C;
    }
}

/* Running CRC: start with Crc = 0, feed every chunk, use the result as is. */
static u32 TEST_ESPSPI_crcUpdate(u32 Crc, const u8 *Data, u32 Length)
{
    u32 I;

    Crc = ~Crc;

    for (I = 0U; I < Length; I++)
    {
        Crc = Crc32Table[(Crc ^ Data[I]) & 0xFFU] ^ (Crc >> 8);
    }

    return ~Crc;
}

/* Queue a decimal / hex number for the ESP32. */
static void TEST_ESPSPI_writeDec(u32 Value)
{
    char Digits[11];
    u32  Pos = sizeof(Digits);

    do
    {
        Digits[--Pos] = (char)('0' + (Value % 10U));
        Value /= 10U;
    } while ((Value != 0U) && (Pos > 0U));

    MBWB_ESPSPI_write((const u8 *)&Digits[Pos], sizeof(Digits) - Pos);
}

static void TEST_ESPSPI_writeHex(u32 Value)
{
    static const char Hex[] = "0123456789abcdef";
    char Digits[8];
    u32  I;

    for (I = 0U; I < 8U; I++)
    {
        Digits[I] = Hex[(Value >> (28U - (4U * I))) & 0xFU];
    }

    MBWB_ESPSPI_write((const u8 *)Digits, sizeof(Digits));
}

/* -------------------------------------------------------------------------- */
/*  Part 1: self-test                                                         */
/* -------------------------------------------------------------------------- */

static void TEST_ESPSPI_selfTest(void)
{
    u8  Pattern[100];
    u32 I;

    /* 1. ID and FIFO sizes (initialize() already checked the ID) */
    TEST_ESPSPI_check(MBWB_ESPSPI_getRxFifoSize() == 4096U, "RX FIFO is 4096 bytes");
    TEST_ESPSPI_check(MBWB_ESPSPI_getTxFifoSize() == 1024U, "TX FIFO is 1024 bytes");

    /* 2. user status word */
    MBWB_ESPSPI_setUserStatus(0xA55AU);
    TEST_ESPSPI_check(MBWB_ESPSPI_getUserStatus() == 0xA55AU, "user status word read back");
    MBWB_ESPSPI_setUserStatus(0U);

    /* 3. TX queue level and flush (the ESP32 must not READ during this) */
    for (I = 0U; I < sizeof(Pattern); I++)
    {
        Pattern[I] = (u8)I;
    }
    MBWB_ESPSPI_write(Pattern, sizeof(Pattern));
    TEST_ESPSPI_check(MBWB_ESPSPI_txPending() == sizeof(Pattern), "100 bytes queued for the ESP32");
    TEST_ESPSPI_check(MBWB_ESPSPI_txFree() == (MBWB_ESPSPI_getTxFifoSize() + 1U - sizeof(Pattern)),
                      "TX free space");
    MBWB_ESPSPI_flushTx();
    TEST_ESPSPI_check(MBWB_ESPSPI_txPending() == 0U, "TX flush empties the queue");

    /* 4. attention line */
    MBWB_ESPSPI_setAttention(true);
    TEST_ESPSPI_check((MBWB_ESPSPI_getStatus() & MBWB_ESPSPI_STATUS_ATTN_MASK) != 0U,
                      "ATTN high when set");
    MBWB_ESPSPI_setAttention(false);
    TEST_ESPSPI_check((MBWB_ESPSPI_getStatus() & MBWB_ESPSPI_STATUS_ATTN_MASK) == 0U,
                      "ATTN low when cleared");
    MBWB_ESPSPI_setAttentionAuto(true);
    TEST_ESPSPI_check((MBWB_ESPSPI_getStatus() & MBWB_ESPSPI_STATUS_ATTN_MASK) == 0U,
                      "auto ATTN low with nothing queued");
    MBWB_ESPSPI_writeByte(0x42U);
    TEST_ESPSPI_check((MBWB_ESPSPI_getStatus() & MBWB_ESPSPI_STATUS_ATTN_MASK) != 0U,
                      "auto ATTN high with data queued");
    MBWB_ESPSPI_flushTx();
    TEST_ESPSPI_check((MBWB_ESPSPI_getStatus() & MBWB_ESPSPI_STATUS_ATTN_MASK) == 0U,
                      "auto ATTN low after flush");
    MBWB_ESPSPI_setAttentionAuto(false);

    /* 5. RX side and error flags */
    MBWB_ESPSPI_flushRx();
    TEST_ESPSPI_check(MBWB_ESPSPI_rxAvailable() == 0U, "RX empty");
    TEST_ESPSPI_check(MBWB_ESPSPI_readByte() == -1, "readByte() with nothing received");
    TEST_ESPSPI_check(MBWB_ESPSPI_getErrors() == 0U, "no error flags");

    xil_printf("  SPI transactions seen so far: %u\r\n",
               (unsigned)MBWB_ESPSPI_getTransferCount());
}

/* -------------------------------------------------------------------------- */
/*  Part 2: link mode                                                         */
/* -------------------------------------------------------------------------- */

static void TEST_ESPSPI_onEvent(void *CallbackRef, u32 Events)
{
    (void)CallbackRef;

    if ((Events & MBWB_ESPSPI_EVENT_XFER) != 0U)
    {
        XferEnded = true;
    }
}

static void TEST_ESPSPI_handleLine(const u8 *Line, u32 Length)
{
    static u32 LineCount = 0U;
    u32 I;

    LineCount++;
    xil_printf("[ESP32 -> FPGA] #%u (%u bytes): ", (unsigned)LineCount, (unsigned)Length);

    for (I = 0U; I < Length; I++)
    {
        if ((Line[I] >= 0x20U) && (Line[I] < 0x7FU))
        {
            xil_printf("%c", Line[I]);
        }
        else
        {
            xil_printf("<%02x>", (unsigned)Line[I]);
        }
    }

    xil_printf("\r\n");

    MBWB_ESPSPI_writeString("FPGA got ");
    TEST_ESPSPI_writeDec(Length);
    MBWB_ESPSPI_writeString(" bytes: ");
    MBWB_ESPSPI_write(Line, Length);
    MBWB_ESPSPI_writeString("\r\n");
}

/* Receive Length bulk bytes in chunks, CRC them, and report. */
static void TEST_ESPSPI_bulk(u32 Length)
{
    u32 Crc  = 0U;
    u32 Done = 0U;
    u32 Errors;

    xil_printf("[bulk] receiving %u bytes...\r\n", (unsigned)Length);
    MBWB_ESPSPI_setUserStatus(TEST_ESPSPI_STATUS_READY | TEST_ESPSPI_STATUS_BULK);

    while (Done < Length)
    {
        u32 Want = Length - Done;
        u32 Got;

        if (Want > TEST_ESPSPI_BULK_CHUNK)
        {
            Want = TEST_ESPSPI_BULK_CHUNK;
        }

        Got = MBWB_ESPSPI_readExact(BulkBuf, Want, TEST_ESPSPI_BULK_TIMEOUT_US);
        Crc = TEST_ESPSPI_crcUpdate(Crc, BulkBuf, Got);
        Done += Got;

        if (Got < Want)
        {
            xil_printf("[bulk] timed out after %u of %u bytes\r\n",
                       (unsigned)Done, (unsigned)Length);
            break;
        }
    }

    Errors = MBWB_ESPSPI_getErrors();

    xil_printf("[bulk] %u bytes, crc32=0x%08x%s\r\n", (unsigned)Done, (unsigned)Crc,
               (Errors & MBWB_ESPSPI_ERR_OVERRUN) ? " (RX OVERRUN - data lost)" : "");

    MBWB_ESPSPI_writeString("BULK ");
    TEST_ESPSPI_writeDec(Done);
    MBWB_ESPSPI_writeString(" bytes crc32=");
    TEST_ESPSPI_writeHex(Crc);
    MBWB_ESPSPI_writeString("\r\n");

    MBWB_ESPSPI_setUserStatus(TEST_ESPSPI_STATUS_READY);
}

static void TEST_ESPSPI_linkMode(void)
{
    static u8 Line[TEST_ESPSPI_LINE_MAX];
    u32 LineLen = 0U;
    u32 Mailbox;
    u32 Errors;
    u8  Chunk[64];

    MBWB_ESPSPI_flushRx();
    MBWB_ESPSPI_flushTx();
    MBWB_ESPSPI_clearErrors(MBWB_ESPSPI_ERR_ALL);
    MBWB_ESPSPI_setCallback(TEST_ESPSPI_onEvent, NULL);
    MBWB_ESPSPI_setRxInterruptThreshold(MBWB_ESPSPI_DEFAULT_RX_THRESHOLD);
    MBWB_ESPSPI_enableRxInterrupt(true);
    MBWB_ESPSPI_setAttentionAuto(true);

    xil_printf("\r\nPart 2: link mode (SPI slave, mode 0)\r\n");
    xil_printf("Text lines from the ESP32 are shown here and echoed back.\r\n");
    xil_printf("Mailbox 0x01LLLLLL starts a bulk test of L bytes (CRC-32 reply).\r\n\r\n");

    MBWB_ESPSPI_writeString("FPGA ready\r\n");
    MBWB_ESPSPI_setUserStatus(TEST_ESPSPI_STATUS_READY);

    for (;;)
    {
        u32 Got;
        u32 I;

        /* Mailbox commands first, so bulk data is not parsed as text. */
        if (MBWB_ESPSPI_getMailbox(&Mailbox))
        {
            if (TEST_ESPSPI_MBOX_CMD(Mailbox) == TEST_ESPSPI_MBOX_BULK)
            {
                if (LineLen > 0U)
                {
                    TEST_ESPSPI_handleLine(Line, LineLen);
                    LineLen = 0U;
                }
                TEST_ESPSPI_bulk(TEST_ESPSPI_MBOX_ARG(Mailbox));
                XferEnded = false;
            }
            else
            {
                xil_printf("[mailbox] 0x%08x\r\n", (unsigned)Mailbox);
            }
        }

        Got = MBWB_ESPSPI_read(Chunk, sizeof(Chunk));

        for (I = 0U; I < Got; I++)
        {
            u8 C = Chunk[I];

            if ((C == '\r') || (C == '\n'))
            {
                if (LineLen > 0U)
                {
                    TEST_ESPSPI_handleLine(Line, LineLen);
                    LineLen = 0U;
                }
            }
            else
            {
                Line[LineLen++] = C;

                if (LineLen == TEST_ESPSPI_LINE_MAX)
                {
                    TEST_ESPSPI_handleLine(Line, LineLen);
                    LineLen = 0U;
                }
            }
        }

        /* End of a WRITE with no newline: treat what we have as a line. */
        if ((Got == 0U) && XferEnded && (MBWB_ESPSPI_rxAvailable() == 0U))
        {
            XferEnded = false;

            if (LineLen > 0U)
            {
                TEST_ESPSPI_handleLine(Line, LineLen);
                LineLen = 0U;
            }
        }

        Errors = MBWB_ESPSPI_getErrors();
        if (Errors != 0U)
        {
            xil_printf("[link error]%s%s - check the ESP32 flow control / SPI timing\r\n",
                       (Errors & MBWB_ESPSPI_ERR_OVERRUN) ? " RX overrun" : "",
                       (Errors & MBWB_ESPSPI_ERR_FRAG)    ? " partial byte" : "");
            MBWB_ESPSPI_clearErrors(Errors);
        }

        if (Got == 0U)
        {
            usleep(1000U);
        }
    }
}
