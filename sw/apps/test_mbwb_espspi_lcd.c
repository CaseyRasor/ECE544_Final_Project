/**
 * @file    test_mbwb_espspi_lcd.c
 * @brief   ESP32 SPI link + LCD demo: messages from the ESP32 are echoed back
 *          and shown, centered, on the ST7796S LCD.
 *
 * @date    20-Nov-2026
 * @version 1.0
 *
 * @detail
 * Combines test_mbwb_espspi.c (link mode only) with the LCD driver:
 *
 *   - Text: every line the ESP32 WRITEs is printed on the USB-UART terminal,
 *     answered with "FPGA got <n> bytes: <line>\r\n", and drawn on the LCD.
 *     The message is word-wrapped and centered horizontally and vertically,
 *     using the largest text size (x1 .. x4) at which it fits.
 *
 *   - Bulk test: unchanged from test_mbwb_espspi.c (mailbox 0x01LLLLLL, wait
 *     for the BULK bit, then L bytes; the FPGA replies with the CRC-32). The
 *     result is also shown on the LCD.
 *
 * The protocol (user status bits, mailbox command, replies) is identical to
 * test_mbwb_espspi.c, so the same ESP32 firmware (PlatformIO/ESP32_bridge)
 * works with both apps.
 *
 * Screen layout (landscape, 480 x 320):
 *   - header bar:  link title and state
 *   - middle:      the latest message, centered
 *   - footer bar:  message number and length
 *
 * The screen orientation is TEST_LCD_ROTATION below. If the text is upside
 * down, switch between MBWB_LCD_ROTATION_LANDSCAPE (1) and
 * MBWB_LCD_ROTATION_LANDSCAPE_FLIPPED (3).
 *
 * Wiring: LCD on Pmod JA, ESP32 on Pmod JB (see the constraints file).
 */
/* SPDX-License-Identifier: MIT */

#include "MBWB_ESPSPI.h"
#include "MBWB_HW.h"
#include "MBWB_LCD.h"

#include "sleep.h"
#include "xil_printf.h"
#include "xil_types.h"
#include "xstatus.h"
#include "xinterrupt_wrap.h"
#include "xparameters.h"

#include <stdbool.h>

/* -------------------------------------------------------------------------- */
/*  Configuration                                                             */
/* -------------------------------------------------------------------------- */

#define TEST_LCD_ROTATION             MBWB_LCD_ROTATION_LANDSCAPE   /* LCD on JC, turned 180 (2026-12-04) */

/* Screen layout */
#define TEST_LCD_BAR_HEIGHT           28        /* header and footer bars */
#define TEST_LCD_MARGIN               8         /* left/right text margin */
#define TEST_LCD_LINE_GAP             4         /* pixels between text lines */
#define TEST_LCD_MAX_SCALE            4U
#define TEST_LCD_MAX_LINES            20U
#define TEST_LCD_MAX_COLS             64U

/* Colors */
#define TEST_LCD_BG                   MBWB_LCD_BLACK
#define TEST_LCD_TEXT                 MBWB_LCD_WHITE
#define TEST_LCD_BAR_BG               MBWB_LCD_NAVY
#define TEST_LCD_BAR_TEXT             MBWB_LCD_WHITE
#define TEST_LCD_INFO                 MBWB_LCD_YELLOW
#define TEST_LCD_GOOD                 MBWB_LCD_GREEN
#define TEST_LCD_BAD                  MBWB_LCD_RED

/* ESP32 link (must match test_mbwb_espspi.c and the ESP32 firmware) */
#define TEST_ESPSPI_LINE_MAX          256U
#define TEST_ESPSPI_BULK_CHUNK        4096U
#define TEST_ESPSPI_BULK_TIMEOUT_US   2000000U
#define TEST_ESPSPI_STATUS_READY      0x0001U
#define TEST_ESPSPI_STATUS_BULK       0x0002U
#define TEST_ESPSPI_MBOX_CMD(Word)    ((Word) >> 24)
#define TEST_ESPSPI_MBOX_ARG(Word)    ((Word) & 0x00FFFFFFU)
#define TEST_ESPSPI_MBOX_BULK         0x01U

#if defined(XPAR_XTMRCTR_1_INTERRUPT_PARENT)
#define TEST_ESPSPI_INTERRUPT_PARENT  XPAR_XTMRCTR_1_INTERRUPT_PARENT
#elif defined(XPAR_XTMRCTR_0_INTERRUPT_PARENT)
#define TEST_ESPSPI_INTERRUPT_PARENT  XPAR_XTMRCTR_0_INTERRUPT_PARENT
#else
#error "Cannot find the interrupt-controller parent in xparameters.h"
#endif

/* -------------------------------------------------------------------------- */
/*  Private data and prototypes                                               */
/* -------------------------------------------------------------------------- */

static u32  Crc32Table[256];
static u8   BulkBuf[TEST_ESPSPI_BULK_CHUNK];
static u32  MessageCount;

/* Set by the interrupt callback: a WRITE transaction ended. */
static volatile bool XferEnded;

/* Word-wrapped message lines for the LCD */
static char WrapLines[TEST_LCD_MAX_LINES][TEST_LCD_MAX_COLS + 1U];

static void TEST_crcInit(void);
static u32  TEST_crcUpdate(u32 Crc, const u8 *Data, u32 Length);
static void TEST_writeDec(u32 Value);
static void TEST_writeHex(u32 Value);
static void TEST_formatDec(char *Out, u32 Value);
static void TEST_formatHex(char *Out, u32 Value);

static void LCD_drawHeader(const char *State, u16 StateColor);
static void LCD_drawFooter(const char *Text);
static void LCD_showMessage(const char *Text, u32 Length, u16 Color);
static void LCD_showText(const char *Text, u16 Color);

static void TEST_linkMode(void);

/* -------------------------------------------------------------------------- */
/*  Main application                                                          */
/* -------------------------------------------------------------------------- */

int main(void)
{
    int Status;

    xil_printf("\r\n");
    xil_printf("MBWB ESP32 SPI link + LCD demo\r\n");
    xil_printf("--------------------------------------------------\r\n");

    /* ---- LCD ---- */
    Status = MBWB_LCD_initialize(MBWB_LCD_BASEADDR);
    if (Status != XST_SUCCESS)
    {
        xil_printf("ERROR: LCD peripheral not found (ID register mismatch)\r\n");
        return XST_FAILURE;
    }

    MBWB_LCD_setRotation(TEST_LCD_ROTATION);
    MBWB_LCD_fillScreen(TEST_LCD_BG);
    LCD_drawHeader("starting", TEST_LCD_INFO);
    LCD_drawFooter("");
    xil_printf("LCD: %u x %u, rotation %u\r\n", (unsigned)MBWB_LCD_getWidth(),
               (unsigned)MBWB_LCD_getHeight(), (unsigned)MBWB_LCD_getRotation());

    /* ---- ESP32 link ---- */
    Status = MBWB_ESPSPI_initialize(MBWB_ESPSPI_BASEADDR);
    if (Status != XST_SUCCESS)
    {
        xil_printf("ERROR: ESP SPI peripheral not found (ID register mismatch)\r\n");
        LCD_drawHeader("ESP link missing", TEST_LCD_BAD);
        LCD_showText("ESP SPI peripheral not found - is the SPI bitstream loaded?",
                     TEST_LCD_BAD);
        return XST_FAILURE;
    }

    Status = XSetupInterruptSystem(NULL,
                                   (XInterruptHandler)MBWB_ESPSPI_interruptHandler,
                                   MBWB_ESPSPI_INTERRUPT_ID,
                                   TEST_ESPSPI_INTERRUPT_PARENT,
                                   XINTERRUPT_DEFAULT_PRIORITY);
    if (Status != XST_SUCCESS)
    {
        xil_printf("ERROR: could not connect the ESP interrupt (ID %u)\r\n",
                   (unsigned)MBWB_ESPSPI_INTERRUPT_ID);
        LCD_drawHeader("interrupt setup failed", TEST_LCD_BAD);
        return XST_FAILURE;
    }

    TEST_crcInit();
    TEST_linkMode();        /* does not return */

    return XST_SUCCESS;
}

/* -------------------------------------------------------------------------- */
/*  Small helpers                                                             */
/* -------------------------------------------------------------------------- */

static u32 TEST_strlen(const char *S)
{
    u32 N = 0U;

    while (S[N] != '\0')
    {
        N++;
    }
    return N;
}

/* Standard reflected CRC-32 (zlib / Ethernet), table driven. */
static void TEST_crcInit(void)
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

static u32 TEST_crcUpdate(u32 Crc, const u8 *Data, u32 Length)
{
    u32 I;

    Crc = ~Crc;
    for (I = 0U; I < Length; I++)
    {
        Crc = Crc32Table[(Crc ^ Data[I]) & 0xFFU] ^ (Crc >> 8);
    }
    return ~Crc;
}

/* Decimal / hex text into Out (Out needs 11 / 9 bytes). */
static void TEST_formatDec(char *Out, u32 Value)
{
    char Digits[10];
    u32  N = 0U;
    u32  I;

    do
    {
        Digits[N++] = (char)('0' + (Value % 10U));
        Value /= 10U;
    } while (Value != 0U);

    for (I = 0U; I < N; I++)
    {
        Out[I] = Digits[N - 1U - I];
    }
    Out[N] = '\0';
}

static void TEST_formatHex(char *Out, u32 Value)
{
    static const char Hex[] = "0123456789abcdef";
    u32 I;

    for (I = 0U; I < 8U; I++)
    {
        Out[I] = Hex[(Value >> (28U - (4U * I))) & 0xFU];
    }
    Out[8] = '\0';
}

/* Queue a decimal / hex number for the ESP32. */
static void TEST_writeDec(u32 Value)
{
    char Text[11];

    TEST_formatDec(Text, Value);
    MBWB_ESPSPI_writeString(Text);
}

static void TEST_writeHex(u32 Value)
{
    char Text[9];

    TEST_formatHex(Text, Value);
    MBWB_ESPSPI_writeString(Text);
}

/* Append Src to Dst (Dst has room for Size bytes including the NUL). */
static void TEST_append(char *Dst, u32 Size, const char *Src)
{
    u32 N = TEST_strlen(Dst);

    while ((*Src != '\0') && (N + 1U < Size))
    {
        Dst[N++] = *Src++;
    }
    Dst[N] = '\0';
}

/* -------------------------------------------------------------------------- */
/*  LCD drawing                                                               */
/* -------------------------------------------------------------------------- */

/* Draw a string centered horizontally in a bar. */
static void LCD_drawBar(s32 Y, const char *Text, u16 Fg, u16 Bg)
{
    s32 Width  = (s32)MBWB_LCD_getWidth();
    s32 TextW  = (s32)(TEST_strlen(Text) * MBWB_LCD_FONT_WIDTH);
    s32 TextY  = Y + ((TEST_LCD_BAR_HEIGHT - (s32)MBWB_LCD_FONT_HEIGHT) / 2);

    MBWB_LCD_fillRect(0, Y, Width, TEST_LCD_BAR_HEIGHT, Bg);
    MBWB_LCD_drawString((Width - TextW) / 2, TextY, Text, Fg, Bg, 1U);
}

/* Header: "ESP32 -> FPGA link: <state>" with the state in its own color. */
static void LCD_drawHeader(const char *State, u16 StateColor)
{
    static const char Title[] = "ESP32 -> FPGA link: ";
    s32 Width  = (s32)MBWB_LCD_getWidth();
    s32 TitleW = (s32)((sizeof(Title) - 1U) * MBWB_LCD_FONT_WIDTH);
    s32 StateW = (s32)(TEST_strlen(State) * MBWB_LCD_FONT_WIDTH);
    s32 X      = (Width - TitleW - StateW) / 2;
    s32 TextY  = (TEST_LCD_BAR_HEIGHT - (s32)MBWB_LCD_FONT_HEIGHT) / 2;

    MBWB_LCD_fillRect(0, 0, Width, TEST_LCD_BAR_HEIGHT, TEST_LCD_BAR_BG);
    MBWB_LCD_drawString(X, TextY, Title, TEST_LCD_BAR_TEXT, TEST_LCD_BAR_BG, 1U);
    MBWB_LCD_drawString(X + TitleW, TextY, State, StateColor, TEST_LCD_BAR_BG, 1U);
}

static void LCD_drawFooter(const char *Text)
{
    LCD_drawBar((s32)MBWB_LCD_getHeight() - TEST_LCD_BAR_HEIGHT, Text,
                TEST_LCD_BAR_TEXT, TEST_LCD_BAR_BG);
}

/*
 * Word-wrap Text into WrapLines at MaxCols columns. Words longer than a line
 * are split. Non-printable characters become '?'.
 *
 * @return number of lines, or MaxLines + 1 if the text does not fit.
 */
static u32 LCD_wrap(const char *Text, u32 Length, u32 MaxCols, u32 MaxLines)
{
    u32 Lines = 0U;
    u32 Pos   = 0U;

    if (MaxCols > TEST_LCD_MAX_COLS)
    {
        MaxCols = TEST_LCD_MAX_COLS;
    }
    if (MaxLines > TEST_LCD_MAX_LINES)
    {
        MaxLines = TEST_LCD_MAX_LINES;
    }

    /* skip leading spaces */
    while ((Pos < Length) && (Text[Pos] == ' '))
    {
        Pos++;
    }

    while (Pos < Length)
    {
        u32 LineStart = Pos;
        u32 LineEnd;
        u32 Cols = 0U;
        u32 I;

        if (Lines == MaxLines)
        {
            return MaxLines + 1U;           /* does not fit */
        }

        /* Take as many characters as fit, then back up to the last space. */
        LineEnd = LineStart;
        while ((LineEnd < Length) && (Cols < MaxCols))
        {
            LineEnd++;
            Cols++;
        }

        if (LineEnd < Length && Text[LineEnd] != ' ')
        {
            u32 Back = LineEnd;

            while ((Back > LineStart) && (Text[Back - 1U] != ' '))
            {
                Back--;
            }
            if (Back > LineStart)
            {
                LineEnd = Back;             /* break after the last space */
            }
        }

        /* Copy, dropping trailing spaces. */
        Cols = 0U;
        for (I = LineStart; I < LineEnd; I++)
        {
            char C = Text[I];

            WrapLines[Lines][Cols++] = ((C >= 0x20) && (C < 0x7F)) ? C : '?';
        }
        while ((Cols > 0U) && (WrapLines[Lines][Cols - 1U] == ' '))
        {
            Cols--;
        }
        WrapLines[Lines][Cols] = '\0';
        Lines++;

        /* Next line starts after any spaces. */
        Pos = LineEnd;
        while ((Pos < Length) && (Text[Pos] == ' '))
        {
            Pos++;
        }
    }

    return Lines;
}

/* Clear the message area and draw Text centered, as large as it fits. */
static void LCD_showMessage(const char *Text, u32 Length, u16 Color)
{
    s32 Width  = (s32)MBWB_LCD_getWidth();
    s32 AreaY  = TEST_LCD_BAR_HEIGHT;
    s32 AreaH  = (s32)MBWB_LCD_getHeight() - (2 * TEST_LCD_BAR_HEIGHT);
    u32 Scale;
    u32 Lines  = 0U;

    MBWB_LCD_fillRect(0, AreaY, Width, AreaH, TEST_LCD_BG);

    /* Largest scale at which the wrapped message fits the area. */
    for (Scale = TEST_LCD_MAX_SCALE; Scale >= 1U; Scale--)
    {
        u32 MaxCols  = (u32)(Width - (2 * TEST_LCD_MARGIN)) / (MBWB_LCD_FONT_WIDTH * Scale);
        u32 LineH    = (MBWB_LCD_FONT_HEIGHT * Scale) + TEST_LCD_LINE_GAP;
        u32 MaxLines = ((u32)AreaH + TEST_LCD_LINE_GAP) / LineH;

        Lines = LCD_wrap(Text, Length, MaxCols, MaxLines);
        if (Lines <= MaxLines)
        {
            break;
        }
        if (Scale == 1U)
        {
            Lines = MaxLines;               /* too long even at x1: show what fits */
            break;
        }
    }

    {
        s32 LineH  = (s32)(MBWB_LCD_FONT_HEIGHT * Scale) + TEST_LCD_LINE_GAP;
        s32 BlockH = ((s32)Lines * LineH) - TEST_LCD_LINE_GAP;
        s32 Y      = AreaY + ((AreaH - BlockH) / 2);
        u32 L;

        for (L = 0U; L < Lines; L++)
        {
            s32 TextW = (s32)(TEST_strlen(WrapLines[L]) * MBWB_LCD_FONT_WIDTH * Scale);

            MBWB_LCD_drawString((Width - TextW) / 2, Y, WrapLines[L], Color, TEST_LCD_BG, Scale);
            Y += LineH;
        }
    }
}

/* Same as LCD_showMessage() for a NUL-terminated string. */
static void LCD_showText(const char *Text, u16 Color)
{
    LCD_showMessage(Text, TEST_strlen(Text), Color);
}

/* -------------------------------------------------------------------------- */
/*  ESP32 link                                                                */
/* -------------------------------------------------------------------------- */

static void TEST_onEvent(void *CallbackRef, u32 Events)
{
    (void)CallbackRef;

    if ((Events & MBWB_ESPSPI_EVENT_XFER) != 0U)
    {
        XferEnded = true;
    }
}

/* A complete line from the ESP32: print it, echo it, and show it. */
static void TEST_handleLine(const u8 *Line, u32 Length)
{
    char Footer[64];
    char Num[11];
    u32  I;

    MessageCount++;
    xil_printf("[ESP32 -> FPGA] #%u (%u bytes): ", (unsigned)MessageCount, (unsigned)Length);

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

    /* Reply first, so the ESP32 is not kept waiting while the LCD draws. */
    MBWB_ESPSPI_writeString("FPGA got ");
    TEST_writeDec(Length);
    MBWB_ESPSPI_writeString(" bytes: ");
    MBWB_ESPSPI_write(Line, Length);
    MBWB_ESPSPI_writeString("\r\n");

    LCD_showMessage((const char *)Line, Length, TEST_LCD_TEXT);

    Footer[0] = '\0';
    TEST_append(Footer, sizeof(Footer), "message #");
    TEST_formatDec(Num, MessageCount);
    TEST_append(Footer, sizeof(Footer), Num);
    TEST_append(Footer, sizeof(Footer), "  (");
    TEST_formatDec(Num, Length);
    TEST_append(Footer, sizeof(Footer), Num);
    TEST_append(Footer, sizeof(Footer), " bytes)");
    LCD_drawFooter(Footer);
}

/* Receive Length bulk bytes in chunks, CRC them, and report. */
static void TEST_bulk(u32 Length)
{
    char Text[64];
    char Num[11];
    u32  Crc  = 0U;
    u32  Done = 0U;
    u32  Errors;

    xil_printf("[bulk] receiving %u bytes...\r\n", (unsigned)Length);
    LCD_showText("Receiving bulk data...", TEST_LCD_INFO);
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
        Crc = TEST_crcUpdate(Crc, BulkBuf, Got);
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
    TEST_writeDec(Done);
    MBWB_ESPSPI_writeString(" bytes crc32=");
    TEST_writeHex(Crc);
    MBWB_ESPSPI_writeString("\r\n");

    MBWB_ESPSPI_setUserStatus(TEST_ESPSPI_STATUS_READY);

    /* "Bulk: 204800 bytes, CRC-32 0x1234abcd" */
    Text[0] = '\0';
    TEST_append(Text, sizeof(Text), "Bulk: ");
    TEST_formatDec(Num, Done);
    TEST_append(Text, sizeof(Text), Num);
    TEST_append(Text, sizeof(Text), " bytes, CRC-32 0x");
    TEST_formatHex(Num, Crc);
    TEST_append(Text, sizeof(Text), Num);
    LCD_showText(Text, (Done == Length) ? TEST_LCD_GOOD : TEST_LCD_BAD);
    LCD_drawFooter((Done == Length) ? "bulk transfer complete" : "bulk transfer timed out");
}

static void TEST_linkMode(void)
{
    static u8 Line[TEST_ESPSPI_LINE_MAX];
    u32  LineLen = 0U;
    u32  Mailbox;
    u32  Errors;
    u8   Chunk[64];
    bool Connected = false;

    MBWB_ESPSPI_flushRx();
    MBWB_ESPSPI_flushTx();
    MBWB_ESPSPI_clearErrors(MBWB_ESPSPI_ERR_ALL);
    MBWB_ESPSPI_setCallback(TEST_onEvent, NULL);
    MBWB_ESPSPI_setRxInterruptThreshold(MBWB_ESPSPI_DEFAULT_RX_THRESHOLD);
    MBWB_ESPSPI_enableRxInterrupt(true);
    MBWB_ESPSPI_setAttentionAuto(true);

    xil_printf("\r\nLink mode (SPI slave, mode 0)\r\n");
    xil_printf("Text lines from the ESP32 are shown here and on the LCD, and echoed back.\r\n");
    xil_printf("Mailbox 0x01LLLLLL starts a bulk test of L bytes (CRC-32 reply).\r\n\r\n");

    LCD_drawHeader("waiting for ESP32", TEST_LCD_INFO);
    LCD_showText("Type a message in the ESP32 serial monitor", TEST_LCD_INFO);

    MBWB_ESPSPI_writeString("FPGA ready\r\n");
    MBWB_ESPSPI_setUserStatus(TEST_ESPSPI_STATUS_READY);

    for (;;)
    {
        u32 Got;
        u32 I;

        /* The first SPI transaction means the ESP32 is talking to us. */
        if (!Connected && (MBWB_ESPSPI_getTransferCount() != 0U))
        {
            Connected = true;
            LCD_drawHeader("connected", TEST_LCD_GOOD);
        }

        /* Mailbox commands first, so bulk data is not parsed as text. */
        if (MBWB_ESPSPI_getMailbox(&Mailbox))
        {
            if (TEST_ESPSPI_MBOX_CMD(Mailbox) == TEST_ESPSPI_MBOX_BULK)
            {
                if (LineLen > 0U)
                {
                    TEST_handleLine(Line, LineLen);
                    LineLen = 0U;
                }
                TEST_bulk(TEST_ESPSPI_MBOX_ARG(Mailbox));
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
                    TEST_handleLine(Line, LineLen);
                    LineLen = 0U;
                }
            }
            else
            {
                Line[LineLen++] = C;

                if (LineLen == TEST_ESPSPI_LINE_MAX)
                {
                    TEST_handleLine(Line, LineLen);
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
                TEST_handleLine(Line, LineLen);
                LineLen = 0U;
            }
        }

        Errors = MBWB_ESPSPI_getErrors();
        if (Errors != 0U)
        {
            xil_printf("[link error]%s%s - check the ESP32 flow control / SPI timing\r\n",
                       (Errors & MBWB_ESPSPI_ERR_OVERRUN) ? " RX overrun" : "",
                       (Errors & MBWB_ESPSPI_ERR_FRAG)    ? " partial byte" : "");
            LCD_drawFooter("link error - see the UART terminal");
            MBWB_ESPSPI_clearErrors(Errors);
        }

        if (Got == 0U)
        {
            usleep(1000U);
        }
    }
}
