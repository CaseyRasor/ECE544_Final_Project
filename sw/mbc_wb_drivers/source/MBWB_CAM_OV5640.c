/**
 * @file    MBWB_CAM_OV5640.c
 * @brief   OV5640 setup for wb_camera: 320x320 RGB565 (high byte first), ~25 fps.
 *
 * @date    03-Dec-2026
 * @version 1.0
 *
 * @detail
 * Register values come from three places:
 *   - Waveshare's OV5640 Camera Board (B) example (ov5640cfg.h,
 *     ov5640_init_reg_tbl + the subsampling part of ov5640_rgb565_reg_tbl):
 *     analog settings, lens correction, AWB, gamma, colour matrix, sharpening
 *   - the OV5640 datasheet / application note: window, scaler, DVP, flash
 *   - the Linux ov5640 driver: clock tree, output format codes, banding filter
 *
 * Clocks (XCLK = 25 MHz from the FPGA):
 *   PLL: prediv 3 (0x3037), multiplier 98 (0x3036), system divider 2 (0x3035),
 *   root divider 2, 8-bit DVP bit divider 2 (0x3034 = 0x18)
 *     -> internal PCLK  = 25/3*98/2/2/2 = 102.1 MHz
 *     -> pixel rate      = 51.04 MHz (HTS counts at this rate)
 *   DVP PCLK = internal PCLK / 0x3824 (manual divider, 0x460C bit 1):
 *     10 -> 10.2 MHz, 640 bytes per line in 63 us.
 *
 * Image path:  sensor window (C+64) x (C+16)  -> 2x subsampling (0x3814/15 =
 *   0x31) -> ISP input C/2 x C/2 after the 16/4 pixel offsets (0x3810/0x3812,
 *   both sides) -> ISP scaler -> 320 x 320 (0x3808..0x380B).
 *   C (sensor pixels per side) is the zoom: 1936 (full height, level 0) ..
 *   640 (level 4, 1:1, no scaling).
 *
 * Line timing: the LCD at 50 MHz needs ~109 us per 320-pixel line.  The
 * live view goes straight to the LCD FIFO, so the camera's output lines must
 * not come faster than that, or every frame is cut short.  The output line
 * period is (C/2)/320 sensor rows, so HTS is set per zoom level so that
 * output lines are line_us apart (default 116 us); VTS = C/2 + 8 + 64 rows of
 * blanking.  That gives 22-25 fps at every zoom level.
 */
/* SPDX-License-Identifier: MIT */

#include "MBWB_CAM.h"
#include "sleep.h"
#include "xstatus.h"

#define OV_PIXEL_RATE_HZ   51041667U    /* see the clock note above */
#define OV_VTS_MARGIN      64U          /* blank rows per frame */
#define OV_DEFAULT_LINE_US 116U

static const u16 OV_zoom_side[MBWB_CAM_ZOOM_LEVELS] = { 1936U, 1536U, 1216U, 960U, 640U };

static u32 OV_line_us = OV_DEFAULT_LINE_US;
static u32 OV_zoom    = 1U;

/* ------------------------------------------------------------------------- */
/*  Register tables                                                          */
/* ------------------------------------------------------------------------- */

/* Waveshare ov5640_init_reg_tbl (its 24 MHz PLL values are replaced later by
 * OV_clock_tbl, and its last "wake up" write is left out: the sensor stays in
 * standby until everything is set). */
static const MBWB_CAM_RegVal OV_init_tbl[] = {
    {0x3008, 0x42}, {0x3103, 0x03}, {0x3017, 0xff}, {0x3018, 0xff},
    {0x3034, 0x1a}, {0x3037, 0x13}, {0x3108, 0x01},
    {0x3630, 0x36}, {0x3631, 0x0e}, {0x3632, 0xe2}, {0x3633, 0x12},
    {0x3621, 0xe0}, {0x3704, 0xa0}, {0x3703, 0x5a}, {0x3715, 0x78},
    {0x3717, 0x01}, {0x370b, 0x60}, {0x3705, 0x1a}, {0x3905, 0x02},
    {0x3906, 0x10}, {0x3901, 0x0a}, {0x3731, 0x12}, {0x3600, 0x08},
    {0x3601, 0x33}, {0x302d, 0x60}, {0x3620, 0x52}, {0x371b, 0x20},
    {0x471c, 0x50}, {0x3a13, 0x43}, {0x3a18, 0x00}, {0x3a19, 0xf8},
    {0x3635, 0x13}, {0x3636, 0x03}, {0x3634, 0x40}, {0x3622, 0x01},
    /* 50/60 Hz detection */
    {0x3c01, 0x34}, {0x3c04, 0x28}, {0x3c05, 0x98}, {0x3c06, 0x00},
    {0x3c07, 0x08}, {0x3c08, 0x00}, {0x3c09, 0x1c}, {0x3c0a, 0x9c},
    {0x3c0b, 0x40},
    {0x3810, 0x00}, {0x3811, 0x10}, {0x3812, 0x00}, {0x3708, 0x64},
    {0x4001, 0x02}, {0x4005, 0x1a}, {0x3000, 0x00}, {0x3004, 0xff},
    {0x300e, 0x58}, {0x302e, 0x00}, {0x4300, 0x30}, {0x501f, 0x00},
    {0x440e, 0x00}, {0x5000, 0xa7},
    /* AEC target */
    {0x3a0f, 0x30}, {0x3a10, 0x28}, {0x3a1b, 0x30}, {0x3a1e, 0x26},
    {0x3a11, 0x60}, {0x3a1f, 0x14},
    /* lens correction */
    {0x5800, 0x23}, {0x5801, 0x14}, {0x5802, 0x0f}, {0x5803, 0x0f},
    {0x5804, 0x12}, {0x5805, 0x26}, {0x5806, 0x0c}, {0x5807, 0x08},
    {0x5808, 0x05}, {0x5809, 0x05}, {0x580a, 0x08}, {0x580b, 0x0d},
    {0x580c, 0x08}, {0x580d, 0x03}, {0x580e, 0x00}, {0x580f, 0x00},
    {0x5810, 0x03}, {0x5811, 0x09}, {0x5812, 0x07}, {0x5813, 0x03},
    {0x5814, 0x00}, {0x5815, 0x01}, {0x5816, 0x03}, {0x5817, 0x08},
    {0x5818, 0x0d}, {0x5819, 0x08}, {0x581a, 0x05}, {0x581b, 0x06},
    {0x581c, 0x08}, {0x581d, 0x0e}, {0x581e, 0x29}, {0x581f, 0x17},
    {0x5820, 0x11}, {0x5821, 0x11}, {0x5822, 0x15}, {0x5823, 0x28},
    {0x5824, 0x46}, {0x5825, 0x26}, {0x5826, 0x08}, {0x5827, 0x26},
    {0x5828, 0x64}, {0x5829, 0x26}, {0x582a, 0x24}, {0x582b, 0x22},
    {0x582c, 0x24}, {0x582d, 0x24}, {0x582e, 0x06}, {0x582f, 0x22},
    {0x5830, 0x40}, {0x5831, 0x42}, {0x5832, 0x24}, {0x5833, 0x26},
    {0x5834, 0x24}, {0x5835, 0x22}, {0x5836, 0x22}, {0x5837, 0x26},
    {0x5838, 0x44}, {0x5839, 0x24}, {0x583a, 0x26}, {0x583b, 0x28},
    {0x583c, 0x42}, {0x583d, 0xce},
    /* AWB */
    {0x5180, 0xff}, {0x5181, 0xf2}, {0x5182, 0x00}, {0x5183, 0x14},
    {0x5184, 0x25}, {0x5185, 0x24}, {0x5186, 0x09}, {0x5187, 0x09},
    {0x5188, 0x09}, {0x5189, 0x75}, {0x518a, 0x54}, {0x518b, 0xe0},
    {0x518c, 0xb2}, {0x518d, 0x42}, {0x518e, 0x3d}, {0x518f, 0x56},
    {0x5190, 0x46}, {0x5191, 0xf8}, {0x5192, 0x04}, {0x5193, 0x70},
    {0x5194, 0xf0}, {0x5195, 0xf0}, {0x5196, 0x03}, {0x5197, 0x01},
    {0x5198, 0x04}, {0x5199, 0x12}, {0x519a, 0x04}, {0x519b, 0x00},
    {0x519c, 0x06}, {0x519d, 0x82}, {0x519e, 0x38},
    /* gamma */
    {0x5480, 0x01}, {0x5481, 0x08}, {0x5482, 0x14}, {0x5483, 0x28},
    {0x5484, 0x51}, {0x5485, 0x65}, {0x5486, 0x71}, {0x5487, 0x7d},
    {0x5488, 0x87}, {0x5489, 0x91}, {0x548a, 0x9a}, {0x548b, 0xaa},
    {0x548c, 0xb8}, {0x548d, 0xcd}, {0x548e, 0xdd}, {0x548f, 0xea},
    {0x5490, 0x1d},
    /* colour matrix */
    {0x5381, 0x1e}, {0x5382, 0x5b}, {0x5383, 0x08}, {0x5384, 0x0a},
    {0x5385, 0x7e}, {0x5386, 0x88}, {0x5387, 0x7c}, {0x5388, 0x6c},
    {0x5389, 0x10}, {0x538a, 0x01}, {0x538b, 0x98},
    /* UV adjust */
    {0x5580, 0x06}, {0x5583, 0x40}, {0x5584, 0x10}, {0x5589, 0x10},
    {0x558a, 0x00}, {0x558b, 0xf8}, {0x501d, 0x40},
    /* CIP */
    {0x5300, 0x08}, {0x5301, 0x30}, {0x5302, 0x10}, {0x5303, 0x00},
    {0x5304, 0x08}, {0x5305, 0x30}, {0x5306, 0x08}, {0x5307, 0x16},
    {0x5309, 0x08}, {0x530a, 0x30}, {0x530b, 0x04}, {0x530c, 0x06},
    {0x5025, 0x00},
};

/* RGB565 output, 2x subsampling, ISP scaler (from Waveshare's RGB565 table,
 * without its 1280x800 window/PLL; RGB565 big endian as in Linux). */
static const MBWB_CAM_RegVal OV_format_tbl[] = {
    {0x4300, 0x61},             /* RGB565, {r[4:0],g[5:3]} first */
    {0x501f, 0x01},             /* ISP RGB */
    {0x3c07, 0x07},
    {0x3814, 0x31}, {0x3815, 0x31},     /* 2x subsampling */
    {0x3618, 0x00}, {0x3612, 0x29}, {0x3709, 0x52}, {0x370c, 0x03},
    {0x4004, 0x02},             /* BLC lines */
    {0x3002, 0x1c}, {0x3006, 0xc3},     /* JPEG off */
    {0x4713, 0x03}, {0x4407, 0x04}, {0x460b, 0x37},
    {0x5001, 0xa3},             /* SDE, scaler, colour matrix, AWB */
    {0x3503, 0x00},             /* AEC/AGC auto */
    {0x3808, 0x01}, {0x3809, 0x40},     /* DVPHO 320 */
    {0x380a, 0x01}, {0x380b, 0x40},     /* DVPVO 320 */
    {0x3810, 0x00}, {0x3811, 0x10},     /* H offset 16 */
    {0x3812, 0x00}, {0x3813, 0x04},     /* V offset 4 */
};

/* 25 MHz XCLK -> 102 MHz internal PCLK, 8-bit DVP, manual PCLK divider. */
static const MBWB_CAM_RegVal OV_clock_tbl[] = {
    {0x3034, 0x18},             /* 8-bit mode */
    {0x3035, 0x21},             /* system divider 2 */
    {0x3036, 98},               /* PLL multiplier */
    {0x3037, 0x13},             /* root divider 2, prediv 3 */
    {0x3108, 0x01},
    {0x460c, 0x22},             /* DVP PCLK from 0x3824 */
    {0x4740, 0x21},             /* polarity as Waveshare (the FPGA detects HREF) */
};

#define TBL_LEN(t)  ((u32)(sizeof(t) / sizeof((t)[0])))

/* ------------------------------------------------------------------------- */

static u32 OV_errors;

static void OV_wr(u16 Reg, u8 Val)
{
    if (MBWB_CAM_sccbWrite(Reg, Val) != XST_SUCCESS) OV_errors++;
}

static void OV_wr16(u16 Reg, u32 Val)
{
    OV_wr(Reg, (u8)(Val >> 8));
    OV_wr((u16)(Reg + 1U), (u8)Val);
}

void MBWB_CAM_ov5640Defaults(MBWB_CAM_Ov5640Config *Config)
{
    Config->zoom      = 1U;
    Config->pclk_div  = 10U;
    Config->line_us   = OV_DEFAULT_LINE_US;
    Config->flip      = true;       /* as Waveshare's examples (0x3820 = 0x46) */
    Config->mirror    = false;
    Config->test_bars = false;
}

void MBWB_CAM_ov5640PowerUp(void)
{
    /* XCLK on, PWDN low, RESETB low, then release after 5 ms */
    MBWB_CAM_modifyCtrl(MBWB_CAM_CTRL_PWDN_MASK, MBWB_CAM_CTRL_XCLK_EN_MASK | MBWB_CAM_CTRL_RESET_MASK);
    usleep(5000);
    MBWB_CAM_modifyCtrl(MBWB_CAM_CTRL_RESET_MASK, 0U);
    usleep(20000);
}

int MBWB_CAM_ov5640ReadId(u16 *Id)
{
    u8 hi = 0, lo = 0;
    int s1 = MBWB_CAM_sccbRead(0x300A, &hi);
    int s2 = MBWB_CAM_sccbRead(0x300B, &lo);
    u16 id = (u16)(((u16)hi << 8) | lo);
    if (Id != NULL) *Id = id;
    return (s1 == XST_SUCCESS && s2 == XST_SUCCESS && id == MBWB_CAM_OV5640_ID) ? XST_SUCCESS : XST_FAILURE;
}

u32 MBWB_CAM_ov5640ZoomSide(u32 Level)
{
    if (Level >= MBWB_CAM_ZOOM_LEVELS) Level = MBWB_CAM_ZOOM_LEVELS - 1U;
    return OV_zoom_side[Level];
}

/* HTS for zoom level `zoom`: 320 output lines take 320 * line_us. */
static u32 OV_hts(u32 zoom, u32 line_us)
{
    u32 rows = OV_zoom_side[zoom] / 2U;         /* ISP input lines */
    return (u32)(((u64)line_us * 320U * (OV_PIXEL_RATE_HZ / 1000U)) / ((u64)rows * 1000U));
}

u32 MBWB_CAM_ov5640MaxZoom(u32 LineUs)
{
    u32 z = MBWB_CAM_ZOOM_LEVELS - 1U;
    while (z > 0U && OV_hts(z, LineUs) > 8191U) z--;
    return z;
}

/* Window, HTS/VTS, exposure limits and banding filter for zoom level OV_zoom. */
static void OV_timing(void)
{
    u32 c    = OV_zoom_side[OV_zoom];
    u32 ww   = c + 64U, wh = c + 16U;           /* sensor window */
    u32 hs   = ((2624U - ww) / 2U) & ~1U;
    u32 vs   = ((1952U - wh) / 2U) & ~1U;
    u32 hts  = OV_hts(OV_zoom, OV_line_us);
    u32 vts  = wh / 2U + OV_VTS_MARGIN;
    u32 b50, b60;

    if (hts < 1896U) hts = 1896U;               /* the sensor's minimum for this mode */
    if (hts > 8191U) hts = 8191U;

    OV_wr16(0x3800, hs);
    OV_wr16(0x3802, vs);
    OV_wr16(0x3804, hs + ww - 1U);
    OV_wr16(0x3806, vs + wh - 1U);
    OV_wr16(0x380c, hts);
    OV_wr16(0x380e, vts);

    /* longest exposure: the frame minus a few rows */
    OV_wr16(0x3a02, vts - 16U);                 /* 60 Hz */
    OV_wr16(0x3a14, vts - 16U);                 /* 50 Hz */

    /* banding filter: rows per 1/100 s and per 1/120 s (as Linux ov5640.c) */
    b50 = OV_PIXEL_RATE_HZ / 100U / hts;
    b60 = OV_PIXEL_RATE_HZ / 120U / hts;
    if (b50 == 0U) b50 = 1U;
    if (b60 == 0U) b60 = 1U;
    OV_wr16(0x3a08, b50);
    OV_wr16(0x3a0a, b60);
    OV_wr(0x3a0e, (u8)((vts - 4U) / b50));
    OV_wr(0x3a0d, (u8)((vts - 4U) / b60));
}

int MBWB_CAM_ov5640SetZoom(u32 Level)
{
    OV_errors = 0;
    if (Level >= MBWB_CAM_ZOOM_LEVELS) Level = MBWB_CAM_ZOOM_LEVELS - 1U;
    OV_zoom = Level;
    /* group hold: the new window starts with a whole frame */
    OV_wr(0x3212, 0x03);
    OV_timing();
    OV_wr(0x3212, 0x13);
    OV_wr(0x3212, 0xa3);
    return OV_errors ? XST_FAILURE : XST_SUCCESS;
}

int MBWB_CAM_ov5640SetLineTime(u32 LineUs)
{
    OV_line_us = (LineUs != 0U) ? LineUs : OV_DEFAULT_LINE_US;
    return MBWB_CAM_ov5640SetZoom(OV_zoom);
}

int MBWB_CAM_ov5640SetPclkDivider(u32 Div)
{
    if (Div < 1U) Div = 1U;
    if (Div > 31U) Div = 31U;
    return MBWB_CAM_sccbWrite(0x3824, (u8)Div);
}

int MBWB_CAM_ov5640SetFlipMirror(bool Flip, bool Mirror)
{
    OV_errors = 0;
    OV_wr(0x3820, (u8)(0x40U | (Flip ? 0x06U : 0U)));
    OV_wr(0x3821, (u8)(Mirror ? 0x06U : 0U));
    return OV_errors ? XST_FAILURE : XST_SUCCESS;
}

int MBWB_CAM_ov5640ColorBars(bool On)
{
    return MBWB_CAM_sccbWrite(0x503D, On ? 0x80U : 0x00U);
}

int MBWB_CAM_ov5640Flash(bool On)
{
    /* Waveshare OV5640_Flash_Lamp(): STROBE pad as an output driven from 0x3019 */
    OV_errors = 0;
    OV_wr(0x3016, 0x02);
    OV_wr(0x301C, 0x02);
    OV_wr(0x3019, On ? 0x02U : 0x00U);
    return OV_errors ? XST_FAILURE : XST_SUCCESS;
}

int MBWB_CAM_ov5640Stream(bool On)
{
    return MBWB_CAM_sccbWrite(0x3008, On ? 0x02U : 0x42U);
}

int MBWB_CAM_ov5640Init(const MBWB_CAM_Ov5640Config *Config)
{
    MBWB_CAM_Ov5640Config def;
    u16 id;

    if (Config == NULL) {
        MBWB_CAM_ov5640Defaults(&def);
        Config = &def;
    }

    if ((MBWB_CAM_getCtrl() & MBWB_CAM_CTRL_XCLK_EN_MASK) == 0U ||
        (MBWB_CAM_getCtrl() & MBWB_CAM_CTRL_RESET_MASK) != 0U)
        MBWB_CAM_ov5640PowerUp();

    if (MBWB_CAM_ov5640ReadId(&id) != XST_SUCCESS)
        return XST_FAILURE;

    OV_errors = 0;
    OV_wr(0x3103, 0x11);                /* clock from the pad during the reset */
    OV_wr(0x3008, 0x82);                /* software reset */
    usleep(10000);

    OV_errors += MBWB_CAM_sccbWriteTable(OV_init_tbl, TBL_LEN(OV_init_tbl));
    OV_errors += MBWB_CAM_sccbWriteTable(OV_format_tbl, TBL_LEN(OV_format_tbl));
    OV_errors += MBWB_CAM_sccbWriteTable(OV_clock_tbl, TBL_LEN(OV_clock_tbl));
    OV_wr(0x3824, (u8)((Config->pclk_div < 1U) ? 1U : (Config->pclk_div > 31U) ? 31U : Config->pclk_div));

    OV_line_us = (Config->line_us != 0U) ? Config->line_us : OV_DEFAULT_LINE_US;
    OV_zoom    = (Config->zoom < MBWB_CAM_ZOOM_LEVELS) ? Config->zoom : MBWB_CAM_ZOOM_LEVELS - 1U;
    OV_timing();
    OV_wr(0x3820, (u8)(0x40U | (Config->flip ? 0x06U : 0U)));
    OV_wr(0x3821, (u8)(Config->mirror ? 0x06U : 0U));
    OV_wr(0x503D, Config->test_bars ? 0x80U : 0x00U);

    /* the peripheral: 320x320, default sampling (rising PCLK, HREF high) */
    MBWB_CAM_setFrameSize(MBWB_CAM_IMG_W, MBWB_CAM_IMG_H);
    MBWB_CAM_modifyCtrl(MBWB_CAM_CTRL_VSYNC_POL_MASK | MBWB_CAM_CTRL_HREF_POL_MASK |
                        MBWB_CAM_CTRL_PCLK_POL_MASK | MBWB_CAM_CTRL_DLY_MASK |
                        MBWB_CAM_CTRL_SWAP_MASK | MBWB_CAM_CTRL_TEST_MASK, 0U);

    OV_wr(0x3008, 0x02);                /* wake: start streaming */
    return OV_errors ? XST_FAILURE : XST_SUCCESS;
}

int MBWB_CAM_detectPolarity(void)
{
    /* try HREF high / low, and both VSYNC edges */
    static const u32 tries[4] = {
        0U,
        MBWB_CAM_CTRL_HREF_POL_MASK,
        MBWB_CAM_CTRL_VSYNC_POL_MASK,
        MBWB_CAM_CTRL_VSYNC_POL_MASK | MBWB_CAM_CTRL_HREF_POL_MASK,
    };
    for (u32 i = 0; i < 4U; i++) {
        MBWB_CAM_Info info;
        MBWB_CAM_modifyCtrl(MBWB_CAM_CTRL_VSYNC_POL_MASK | MBWB_CAM_CTRL_HREF_POL_MASK, tries[i]);
        if (!MBWB_CAM_waitFrames(3U, 300U))
            return XST_FAILURE;                     /* no frames at all */
        MBWB_CAM_getInfo(&info);
        if (info.last_w == MBWB_CAM_IMG_W && info.last_h == MBWB_CAM_IMG_H)
            return XST_SUCCESS;
    }
    MBWB_CAM_modifyCtrl(MBWB_CAM_CTRL_VSYNC_POL_MASK | MBWB_CAM_CTRL_HREF_POL_MASK, 0U);
    return XST_FAILURE;
}
