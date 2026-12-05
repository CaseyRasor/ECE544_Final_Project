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
/*  Test pattern                                                              */
/* -------------------------------------------------------------------------- */

void MBWB_CAM_testPattern(bool On, u32 PclkDiv, u32 HBlank, u32 VBlank)
{
    CAM_write(MBWB_CAM_TPCFG_REG, ((VBlank & 0xFFU) << 24) | ((HBlank & 0xFFFU) << 8) |
                                  (PclkDiv & 0xFFU));
    MBWB_CAM_modifyCtrl(MBWB_CAM_CTRL_TEST_MASK, On ? MBWB_CAM_CTRL_TEST_MASK : 0U);
}
