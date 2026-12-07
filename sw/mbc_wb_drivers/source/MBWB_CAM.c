/**
 * @file    MBWB_CAM.c
 * @brief   wb_camera peripheral driver (see MBWB_CAM.h and hdl/camera/wb_camera.sv).
 *
 * @date    03-Dec-2026
 * @version 1.0
 */
/* SPDX-License-Identifier: MIT */

#include "MBWB_CAM.h"
#include "MBWB_L.h"
#include "MBWB_LCD.h"
#include "sleep.h"
#include "xstatus.h"

static UINTPTR CAM_Base = MBWB_CAM_BASEADDR;
static u32     CAM_W = MBWB_CAM_IMG_W, CAM_H = MBWB_CAM_IMG_H;

static inline u32  CAM_read(u32 Reg)            { return MBWB_L_readReg(CAM_Base, Reg); }
static inline void CAM_write(u32 Reg, u32 Val)  { MBWB_L_writeReg(CAM_Base, Reg, Val); }

/* LCD transmit FIFO status (wb_lcd), read directly: the LCD driver keeps its
 * base address private, and the camera only needs the level. */
#define CAM_LCD_STATUS_ADDR   (MBWB_LCD_BASEADDR + 0x04U)
#define CAM_LCD_BUSY_MASK     0x00000001U

/***** MBWB_CAM_initialize() *****/
int MBWB_CAM_initialize(UINTPTR BaseAddress)
{
    CAM_Base = BaseAddress;
    if (CAM_read(MBWB_CAM_ID_REG) != MBWB_CAM_ID_VALUE)
        return XST_FAILURE;

    CAM_write(MBWB_CAM_LIVE_REG, 0U);
    CAM_write(MBWB_CAM_CAPTURE_REG, 0U);
    CAM_write(MBWB_CAM_CTRL_REG, MBWB_CAM_CTRL_RESET_MASK);     /* camera in reset, XCLK off */
    CAM_write(MBWB_CAM_XCLKDIV_REG, 1U);                        /* 25 MHz */
    CAM_write(MBWB_CAM_SCCBCFG_REG, (249U << 16) | 0x78U);      /* 100 kHz, OV5640 */
    MBWB_CAM_setFrameSize(MBWB_CAM_IMG_W, MBWB_CAM_IMG_H);
    CAM_write(MBWB_CAM_LCDTHR_REG, 256U);
    while (CAM_read(MBWB_CAM_PIXLEVEL_REG) & 0xFFFFU)           /* empty the pixel FIFO */
        (void)CAM_read(MBWB_CAM_PIXDATA_REG);
    MBWB_CAM_clearStatus(MBWB_CAM_STATUS_W1C_MASK);
    return XST_SUCCESS;
}

u32  MBWB_CAM_getCtrl(void)          { return CAM_read(MBWB_CAM_CTRL_REG); }
void MBWB_CAM_setCtrl(u32 Ctrl)      { CAM_write(MBWB_CAM_CTRL_REG, Ctrl); }
void MBWB_CAM_modifyCtrl(u32 Clear, u32 Set)
{
    CAM_write(MBWB_CAM_CTRL_REG, (CAM_read(MBWB_CAM_CTRL_REG) & ~Clear) | Set);
}
u32  MBWB_CAM_getStatus(void)        { return CAM_read(MBWB_CAM_STATUS_REG); }
void MBWB_CAM_clearStatus(u32 Mask)  { CAM_write(MBWB_CAM_STATUS_REG, Mask & MBWB_CAM_STATUS_W1C_MASK); }

void MBWB_CAM_setXclkDivider(u32 Div) { CAM_write(MBWB_CAM_XCLKDIV_REG, Div & 0xFFU); }

void MBWB_CAM_setFrameSize(u32 Width, u32 Height)
{
    CAM_W = Width;
    CAM_H = Height;
    CAM_write(MBWB_CAM_SIZE_REG, ((Height & 0xFFFU) << 16) | (Width & 0xFFFU));
}

void MBWB_CAM_getInfo(MBWB_CAM_Info *Info)
{
    u32 v;
    if (Info == NULL) return;
    Info->pclk_khz     = CAM_read(MBWB_CAM_PCLKFREQ_REG) & 0xFFFFU;
    Info->frame_clocks = CAM_read(MBWB_CAM_FTIME_REG);
    Info->line_clocks  = CAM_read(MBWB_CAM_LTIME_REG) & 0xFFFFFFU;
    Info->href_clocks  = CAM_read(MBWB_CAM_HTIME_REG) & 0xFFFFFFU;
    v = CAM_read(MBWB_CAM_LASTSIZE_REG);
    Info->last_w       = v & 0xFFFU;
    Info->last_h       = (v >> 16) & 0xFFFU;
    v = CAM_read(MBWB_CAM_FRAMES_REG);
    Info->frames       = v & 0xFFFFU;
    Info->lcd_frames   = v >> 16;
    v = CAM_read(MBWB_CAM_DROPS_REG);
    Info->lcd_cut      = v & 0xFFFFU;
    Info->lcd_skipped  = v >> 16;
    Info->status       = CAM_read(MBWB_CAM_STATUS_REG);
}

bool MBWB_CAM_waitFrames(u32 N, u32 TimeoutMs)
{
    u32 start = CAM_read(MBWB_CAM_FRAMES_REG) & 0xFFFFU;
    for (u32 t = 0; t <= TimeoutMs * 10U; t++) {
        u32 now = CAM_read(MBWB_CAM_FRAMES_REG) & 0xFFFFU;
        if (((now - start) & 0xFFFFU) >= N) return true;
        usleep(100);
    }
    return false;
}

/* -------------------------------------------------------------------------- */
/*  SCCB                                                                      */
/* -------------------------------------------------------------------------- */

void MBWB_CAM_setSccbClock(u32 Hz)
{
    /* SCL = 100 MHz / (4 * (div + 1)) */
    u32 div = (Hz == 0U) ? 249U : (25000000U + Hz - 1U) / Hz - 1U;
    if (div > 0xFFFFU) div = 0xFFFFU;
    CAM_write(MBWB_CAM_SCCBCFG_REG, (div << 16) | (CAM_read(MBWB_CAM_SCCBCFG_REG) & 0xFFU));
}

/* Start one access and wait for it (a few hundred us at 100 kHz). */
static u32 CAM_sccb(u32 Cmd)
{
    u32 r;
    while (CAM_read(MBWB_CAM_SCCB_REG) & MBWB_CAM_SCCB_BUSY_MASK) { }
    CAM_write(MBWB_CAM_SCCB_REG, Cmd);
    do {
        r = CAM_read(MBWB_CAM_SCCB_REG);
    } while (r & MBWB_CAM_SCCB_BUSY_MASK);
    return r;
}

int MBWB_CAM_sccbWrite(u16 Reg, u8 Value)
{
    u32 r = CAM_sccb(((u32)Reg << MBWB_CAM_SCCB_REG_SHIFT) | Value);
    return (r & MBWB_CAM_SCCB_NACK_MASK) ? XST_FAILURE : XST_SUCCESS;
}

int MBWB_CAM_sccbRead(u16 Reg, u8 *Value)
{
    u32 r = CAM_sccb(MBWB_CAM_SCCB_READ_MASK | ((u32)Reg << MBWB_CAM_SCCB_REG_SHIFT));
    if (Value != NULL) *Value = (u8)(r & MBWB_CAM_SCCB_DATA_MASK);
    return (r & MBWB_CAM_SCCB_NACK_MASK) ? XST_FAILURE : XST_SUCCESS;
}

u32 MBWB_CAM_sccbWriteTable(const MBWB_CAM_RegVal *Table, u32 Count)
{
    u32 bad = 0;
    for (u32 i = 0; i < Count; i++)
        if (MBWB_CAM_sccbWrite(Table[i].reg, Table[i].val) != XST_SUCCESS) bad++;
    return bad;
}

/* -------------------------------------------------------------------------- */
/*  Live view                                                                 */
/* -------------------------------------------------------------------------- */

static void CAM_waitLcdIdle(void)
{
    /* at most one frame of pixels (~70 ms at 25 MHz SPI) */
    for (u32 t = 0; t < 2000U; t++) {
        if ((Xil_In32(CAM_LCD_STATUS_ADDR) & CAM_LCD_BUSY_MASK) == 0U) return;
        usleep(100);
    }
}

void MBWB_CAM_liveStart(u32 X, u32 Y)
{
    CAM_write(MBWB_CAM_LIVE_REG, 0U);
    MBWB_LCD_setWindow(X, Y, X + CAM_W - 1U, Y + CAM_H - 1U);
    CAM_waitLcdIdle();
    CAM_write(MBWB_CAM_LIVE_REG, 1U);
}

void MBWB_CAM_liveStop(void)
{
    CAM_write(MBWB_CAM_LIVE_REG, 0U);
    /* an LCD capture still running also writes the LCD: let it finish */
    for (u32 t = 0; t < 1000U; t++) {
        u32 s = CAM_read(MBWB_CAM_STATUS_REG);
        if ((s & MBWB_CAM_STATUS_LCD_FRAME_MASK) == 0U) break;
        usleep(100);
    }
    CAM_waitLcdIdle();
}

bool MBWB_CAM_liveIsOn(void) { return (CAM_read(MBWB_CAM_LIVE_REG) & 1U) != 0U; }

void MBWB_CAM_setLcdThreshold(u32 Entries) { CAM_write(MBWB_CAM_LCDTHR_REG, Entries & 0xFFFFU); }

/* -------------------------------------------------------------------------- */
/*  Capture                                                                   */
/* -------------------------------------------------------------------------- */

void MBWB_CAM_setDownscalerOwner(bool Camera)
{
    MBWB_CAM_modifyCtrl(MBWB_CAM_CTRL_DS_OWN_MASK, Camera ? MBWB_CAM_CTRL_DS_OWN_MASK : 0U);
}

static u32 CAM_sinks;

void MBWB_CAM_capture(u32 Sinks)
{
    CAM_sinks = Sinks & 7U;
    MBWB_CAM_clearStatus(MBWB_CAM_STATUS_W1C_MASK);
    CAM_write(MBWB_CAM_CAPTURE_REG, CAM_sinks);
}

void MBWB_CAM_captureCancel(void) { CAM_write(MBWB_CAM_CAPTURE_REG, 0U); }

int MBWB_CAM_waitCapture(u32 TimeoutMs, u32 *Status)
{
    u32 s = 0;
    for (u32 t = 0; t <= TimeoutMs * 10U; t++) {
        s = CAM_read(MBWB_CAM_STATUS_REG);
        if (s & MBWB_CAM_STATUS_CAP_DONE_MASK) break;
        usleep(100);
    }
    if (Status != NULL) *Status = s;
    if ((s & MBWB_CAM_STATUS_CAP_DONE_MASK) == 0U) return XST_FAILURE;
    if (s & (MBWB_CAM_STATUS_SIZE_ERR_MASK | MBWB_CAM_STATUS_FIFO_OVF_MASK)) return XST_FAILURE;
    if ((CAM_sinks & MBWB_CAM_CAPTURE_LCD_MASK) && (s & MBWB_CAM_STATUS_LCD_OVF_MASK)) return XST_FAILURE;
    return XST_SUCCESS;
}

u32 MBWB_CAM_pixelLevel(void) { return CAM_read(MBWB_CAM_PIXLEVEL_REG) & 0xFFFFU; }

u32 MBWB_CAM_readPixels(u32 *Dst, u32 MaxWords)
{
    u32 n = MBWB_CAM_pixelLevel();
    if (n > MaxWords) n = MaxWords;
    for (u32 i = 0; i < n; i++)
        Dst[i] = CAM_read(MBWB_CAM_PIXDATA_REG);
    return n;
}

/* -------------------------------------------------------------------------- */
/*  Hardware JPEG encoder                                                     */
/* -------------------------------------------------------------------------- */

/* Annex K tables, natural order (quantisation) and BITS/HUFFVAL (Huffman) */
static const u8 JPG_LUMA_Q[64] = {
    16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55,
    14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22, 29, 51, 87, 80, 62,
    18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92,
    49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99};
static const u8 JPG_CHROMA_Q[64] = {
    17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99};
static const u8 JPG_ZIGZAG[64] = {      /* zigzag index -> natural index */
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
static const u8 JPG_DC_LUMA_BITS[16]   = {0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0};
static const u8 JPG_DC_CHROMA_BITS[16] = {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0};
static const u8 JPG_DC_VALS[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
static const u8 JPG_AC_LUMA_BITS[16]   = {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d};
static const u8 JPG_AC_LUMA_VALS[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
    0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
    0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
    0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
    0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa};
static const u8 JPG_AC_CHROMA_BITS[16] = {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77};
static const u8 JPG_AC_CHROMA_VALS[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71,
    0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0,
    0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
    0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
    0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
    0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5,
    0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
    0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
    0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa};

bool MBWB_CAM_jpegAvailable(void) { return (CAM_read(MBWB_CAM_JPG_LEVEL_REG) >> 16) != 0U; }

static u8 *JPG_put(u8 *p, const u8 *src, u32 n)
{
    for (u32 i = 0; i < n; i++) *p++ = src[i];
    return p;
}

static u8 *JPG_dht(u8 *p, u8 Class, const u8 *Bits, const u8 *Vals, u32 NVals)
{
    const u32 len = 2U + 1U + 16U + NVals;
    *p++ = 0xFF; *p++ = 0xC4; *p++ = (u8)(len >> 8); *p++ = (u8)len; *p++ = Class;
    p = JPG_put(p, Bits, 16U);
    return JPG_put(p, Vals, NVals);
}

void MBWB_CAM_jpegSetup(u32 Quality, u8 *Header)
{
    if (Quality < 1U) Quality = 1U;
    if (Quality > 100U) Quality = 100U;
    const u32 scale = (Quality < 50U) ? 5000U / Quality : 200U - 2U * Quality;
    u8 *p = Header;
    *p++ = 0xFF; *p++ = 0xD8;                               /* SOI */
    for (u32 t = 0; t < 2U; t++) {
        const u8 *base = t ? JPG_CHROMA_Q : JPG_LUMA_Q;
        *p++ = 0xFF; *p++ = 0xDB; *p++ = 0x00; *p++ = 0x43; *p++ = (u8)t;   /* DQT */
        for (u32 k = 0; k < 64U; k++) {
            u32 q = ((u32)base[JPG_ZIGZAG[k]] * scale + 50U) / 100U;
            if (q < 1U) q = 1U;
            if (q > 255U) q = 255U;
            *p++ = (u8)q;
            u32 rcp = (65536U + q / 2U) / q;                /* the encoder multiplies by 65536 / Q */
            if (rcp > 65535U) rcp = 65535U;
            CAM_write(MBWB_CAM_JPG_QTAB_REG, ((t * 64U + k) << 16) | rcp);
        }
    }
    static const u8 sof[] = {0xFF, 0xC0, 0x00, 17, 8, 320U >> 8, 320U & 255U, 320U >> 8, 320U & 255U, 3,
                             1, 0x21, 0, 2, 0x11, 1, 3, 0x11, 1};  /* Y 2x1, Cb/Cr 1x1 */
    p = JPG_put(p, sof, sizeof(sof));
    p = JPG_dht(p, 0x00, JPG_DC_LUMA_BITS, JPG_DC_VALS, 12U);
    p = JPG_dht(p, 0x10, JPG_AC_LUMA_BITS, JPG_AC_LUMA_VALS, 162U);
    p = JPG_dht(p, 0x01, JPG_DC_CHROMA_BITS, JPG_DC_VALS, 12U);
    p = JPG_dht(p, 0x11, JPG_AC_CHROMA_BITS, JPG_AC_CHROMA_VALS, 162U);
    static const u8 sos[] = {0xFF, 0xDA, 0x00, 12, 3, 1, 0x00, 2, 0x11, 3, 0x11, 0, 63, 0};
    (void)JPG_put(p, sos, sizeof(sos));
}

void MBWB_CAM_jpegStart(bool Continuous)
{
    CAM_write(MBWB_CAM_JPG_CTRL_REG, Continuous ? MBWB_CAM_JPG_CTRL_CONT_MASK : MBWB_CAM_JPG_CTRL_ONE_MASK);
}
void MBWB_CAM_jpegStop(void)  { CAM_write(MBWB_CAM_JPG_CTRL_REG, 0U); }
void MBWB_CAM_jpegReset(void)
{
    CAM_write(MBWB_CAM_JPG_CTRL_REG, MBWB_CAM_JPG_CTRL_RESET_MASK);
    CAM_write(MBWB_CAM_JPG_STATUS_REG, MBWB_CAM_JPG_STATUS_DONE_MASK | MBWB_CAM_JPG_STATUS_BAD_MASK |
                                       MBWB_CAM_JPG_STATUS_LOVF_MASK);
}
u32 MBWB_CAM_jpegStatus(void) { return CAM_read(MBWB_CAM_JPG_STATUS_REG); }
u32 MBWB_CAM_jpegLevel(void)  { return CAM_read(MBWB_CAM_JPG_LEVEL_REG) & 0xFFFFU; }
u32 MBWB_CAM_jpegPopLen(void) { return CAM_read(MBWB_CAM_JPG_LEN_REG); }

u32 MBWB_CAM_jpegRead(u32 *Dst, u32 MaxWords)
{
    u32 n = MBWB_CAM_jpegLevel();
    if (n > MaxWords) n = MaxWords;
    for (u32 i = 0; i < n; i++)
        Dst[i] = CAM_read(MBWB_CAM_JPG_DATA_REG);
    return n;
}

/* -------------------------------------------------------------------------- */
/*  Test pattern                                                              */
/* -------------------------------------------------------------------------- */

void MBWB_CAM_testPattern(bool On, u32 PclkDiv, u32 HBlank, u32 VBlank)
{
    CAM_write(MBWB_CAM_TPCFG_REG, ((VBlank & 0xFFU) << 24) | ((HBlank & 0xFFFU) << 8) |
                                  (PclkDiv & 0xFFU));
    MBWB_CAM_modifyCtrl(MBWB_CAM_CTRL_TEST_MASK, On ? MBWB_CAM_CTRL_TEST_MASK : 0U);
}
