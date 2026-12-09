/**
 * @file    test_cam_driver.c
 * @brief   Host unit test for MBWB_CAM.c + MBWB_CAM_OV5640.c
 *
 * @detail
 * The driver sources are compiled unchanged for the PC; Xil_In32/Xil_Out32
 * and usleep() (stubs/) go to a model of the wb_camera registers with an
 * OV5640 behind its SCCB port.  The model keeps time, so the test checks the
 * power-up sequence (XCLK running while RESETB is low, 20 ms before the first
 * SCCB access), that PWDN is never driven (the board may have R7 fitted),
 * every register the setup writes, the line timing at every zoom level,
 * polarity detection, live view start/stop and capture handling.
 *
 * Build and run: run_drv_test.bat
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "MBWB_CAM.h"
#include "xstatus.h"

/* ------------------------------------------------------------------------- */
/*  Model                                                                    */
/* ------------------------------------------------------------------------- */

#define CAM_BASE   0x80060000U
#define LCD_BASE   0x80030000U

static double now_us;                 /* model time */
static int    errors;

#define CHECK(c, ...) do { if (!(c)) { printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); errors++; } } while (0)

/* wb_camera registers */
static u32 m_ctrl = 0x4, m_size = (320U << 16) | 320U, m_sccbcfg = (249U << 16) | 0x78U;
static u32 m_xclkdiv = 1, m_lcdthr = 256, m_tpcfg, m_live, m_capture, m_sticky;
static u32 m_sccb_result;
static double m_cap_done_at = -1;
static u32 m_cap_err;                 /* error bits the next capture ends with */

/* camera */
static int    cam_present = 1;
static int    cam_href_inverted;      /* the sensor's HREF is active low */
static u8     cam_regs[65536];
static u8     cam_written[65536];
static u32    cam_nwrites;
static u16    cam_first_writes[4];
static double cam_reset_low_since = -1;   /* RESETB low with XCLK running since */
static double cam_reset_release = -1;
static int    cam_sccb_too_early, cam_reset_too_short;
static int    pwdn_driven;
static double cam_stream_start = -1;
static u32    cam_frames_base;

/* LCD */
static double lcd_busy_until;
static u32    lcd_win[4];
static int    lcd_live_while_busy;

void model_usleep(unsigned long us) { now_us += (double)us; }

static int cam_powered(void)
{
    return cam_present && (m_ctrl & 1U) && !(m_ctrl & 4U) && !(m_ctrl & 2U);
}

/* Pixel rate (HTS counts at it) and internal PCLK, MBWB_CAM_OV5640.c v1.1 */
#define PIX_MHZ   102.083333
#define IPCLK_MHZ 371.0         /* DVP PCLK x divider, measured on the board */

static double cam_frame_us(void)
{
    u32 hts = ((u32)cam_regs[0x380c] << 8) | cam_regs[0x380d];
    u32 vts = ((u32)cam_regs[0x380e] << 8) | cam_regs[0x380f];
    if (hts == 0 || vts == 0) return 40000.0;
    return (double)hts * vts / (PIX_MHZ / ((cam_regs[0x3035] >> 4) ? (cam_regs[0x3035] >> 4) : 1));
}

static int cam_streaming(void) { return cam_powered() && cam_regs[0x3008] == 0x02 && cam_stream_start >= 0; }

static u32 cam_frames(void)
{
    if (!cam_streaming()) return cam_frames_base;
    return cam_frames_base + (u32)((now_us - cam_stream_start) / cam_frame_us());
}

static void cam_reset_regs(void)
{
    memset(cam_regs, 0, sizeof cam_regs);
    cam_regs[0x300A] = 0x56;
    cam_regs[0x300B] = 0x40;
    cam_regs[0x3008] = 0x42;
    cam_stream_start = -1;
}

static void ctrl_write(u32 v)
{
    u32 old = m_ctrl;
    if (v & 2U) pwdn_driven = 1;
    m_ctrl = v & 0xFF7U;
    /* RESETB low while XCLK runs */
    if ((m_ctrl & 4U) && (m_ctrl & 1U)) {
        if (cam_reset_low_since < 0) cam_reset_low_since = now_us;
    } else if (!(m_ctrl & 4U) && (old & 4U)) {
        /* release */
        if (cam_reset_low_since < 0 || now_us - cam_reset_low_since < 1000.0) cam_reset_too_short = 1;
        cam_reset_release = now_us;
        cam_reset_low_since = -1;
        cam_reset_regs();
    } else if (!(m_ctrl & 1U)) {
        cam_reset_low_since = -1;
    }
}

/* fault injection: the next cam_drop_n writes to cam_drop_reg are
 * acknowledged but do not take (a glitched SCCB transfer) */
static u16 cam_drop_reg;
static int cam_drop_n;

static void sccb_cmd(u32 v)
{
    int read = (v >> 31) & 1;
    u16 reg  = (u16)(v >> 8);
    u8  dat  = (u8)v;
    int ack  = cam_powered() && (m_sccbcfg & 0xFF) == 0x78;
    double bits = read ? (3 + 2) * 9 + 4 : 4 * 9 + 2;
    double qdiv = (double)(m_sccbcfg >> 16);

    if (ack && now_us - cam_reset_release < 20000.0) cam_sccb_too_early = 1;
    now_us += bits * 4.0 * (qdiv + 1.0) / 100.0;     /* transfer time */
    if (!ack) { m_sccb_result = 0x200U | 0xFFU; return; }
    if (read) {
        m_sccb_result = cam_regs[reg];
        return;
    }
    m_sccb_result = 0;
    if (cam_nwrites < 4) cam_first_writes[cam_nwrites] = reg;
    cam_nwrites++;
    if (reg == 0x3008 && (dat & 0x80)) { cam_reset_regs(); return; }   /* software reset */
    if (cam_drop_n > 0 && reg == cam_drop_reg) { cam_drop_n--; return; }
    cam_regs[reg] = dat;
    cam_written[reg] = 1;
    if (reg == 0x3008) {
        if (dat == 0x02) { cam_frames_base = cam_frames(); cam_stream_start = now_us; }
        else             { cam_frames_base = cam_frames(); cam_stream_start = -1; }
    }
}

u32 model_in32(UINTPTR a)
{
    now_us += 0.1;
    if (a == LCD_BASE + 4U) return (now_us < lcd_busy_until) ? 1U : 0U;
    if (a < CAM_BASE || a >= CAM_BASE + 0x10000U) { printf("  read of %08lx\n", (unsigned long)a); errors++; return 0; }
    switch ((a - CAM_BASE) >> 2) {
    case 0:  return m_ctrl;
    case 1: {
        u32 s = m_sticky;
        if (m_cap_done_at >= 0 && now_us >= m_cap_done_at) s |= 0x10000U | m_cap_err;
        if (cam_streaming()) s |= 0x4U;
        return s;
    }
    case 2:  return m_capture;
    case 3:  return m_size;
    case 4: {
        if (!cam_streaming() || cam_frames() == cam_frames_base) return 0;
        if (((m_ctrl >> 6) & 1U) == (u32)cam_href_inverted) return (320U << 16) | 320U;
        return (321U << 16) | 0x2A8U;                /* the blanking, measured as lines */
    }
    case 5:  return cam_frames() & 0xFFFFU;
    case 6:  return (u32)(cam_frame_us() * 100.0);
    case 7:  return 11600;
    case 8:  return 6300;
    case 9:  return cam_streaming() ? 10208U : 0U;
    case 10: return 0;
    case 11: return 1024U << 16;
    case 12: return m_sccb_result;
    case 13: return m_sccbcfg;
    case 14: return m_xclkdiv;
    case 15: return m_lcdthr;
    case 16: return m_tpcfg;
    case 17: return 0x43414D35U;
    case 18: return 0;
    case 19: return m_live;
    default: return 0;
    }
}

void model_out32(UINTPTR a, u32 v)
{
    now_us += 0.1;
    if (a < CAM_BASE || a >= CAM_BASE + 0x10000U) { printf("  write of %08lx\n", (unsigned long)a); errors++; return; }
    switch ((a - CAM_BASE) >> 2) {
    case 0:  ctrl_write(v); break;
    case 1:  m_sticky &= ~(v & 0x1F0000U); if (v & 0x10000U) m_cap_done_at = -1; break;
    case 2:  m_capture = v & 7U; m_cap_done_at = v ? now_us + 2.0 * cam_frame_us() : -1; break;
    case 3:  m_size = v & 0x0FFF0FFFU; break;
    case 12: sccb_cmd(v); break;
    case 13: m_sccbcfg = v; break;
    case 14: m_xclkdiv = v & 0xFF; break;
    case 15: m_lcdthr = v & 0xFFFF; break;
    case 16: m_tpcfg = v; break;
    case 19:
        m_live = v & 1U;
        if (m_live && now_us < lcd_busy_until) lcd_live_while_busy = 1;
        break;
    default: printf("  write to read-only register %lx\n", (unsigned long)(a - CAM_BASE)); errors++;
    }
}

/* LCD driver stand-in: CASET/RASET/RAMWR take ~10 us on the SPI bus */
void MBWB_LCD_setWindow(u32 X0, u32 Y0, u32 X1, u32 Y1)
{
    lcd_win[0] = X0; lcd_win[1] = Y0; lcd_win[2] = X1; lcd_win[3] = Y1;
    lcd_busy_until = now_us + 10.0;
}

/* ------------------------------------------------------------------------- */
/*  Tests                                                                    */
/* ------------------------------------------------------------------------- */

static u32 r16(u16 reg) { return ((u32)cam_regs[reg] << 8) | cam_regs[reg + 1]; }

/* line_lo..line_hi: output line period (us), fps_lo..fps_hi: frame rate */
static void check_timing(u32 zoom, double line_lo, double line_hi, double fps_lo, double fps_hi)
{
    static const u32 side[4] = { 1920, 1280, 640, 320 };
    u32 c = side[zoom];
    u32 full = zoom >= 1;
    u32 sub = full ? 1 : 2, sd = cam_regs[0x3035] >> 4;
    u32 hs = r16(0x3800), vs = r16(0x3802), he = r16(0x3804), ve = r16(0x3806);
    u32 hts = r16(0x380c), vts = r16(0x380e);
    u32 isp_w = (he - hs + 1) / sub - 2 * r16(0x3810);
    u32 isp_h = (ve - vs + 1) / sub - 2 * r16(0x3812);
    double row_us  = hts / (PIX_MHZ / sd);
    double line_us = row_us * isp_h / 320.0;
    double fps     = 1e6 / (row_us * vts);

    printf("  zoom %u: window %u..%u x %u..%u, ISP in %ux%u, HTS %u VTS %u, "
           "sysdiv %u, out line %.1f us, %.1f fps, bands %u/%u\n",
           zoom, hs, he, vs, ve, isp_w, isp_h, hts, vts, sd, line_us, fps,
           cam_regs[0x3a0e], cam_regs[0x3a0d]);
    CHECK(isp_w == c / sub && isp_h == c / sub, "ISP input %ux%u, expected %u square", isp_w, isp_h, c / sub);
    CHECK(full ? (cam_regs[0x3814] == 0x11 && cam_regs[0x3815] == 0x11 && cam_regs[0x3618] == 0x04 &&
                  cam_regs[0x3709] == 0x12 && cam_regs[0x4004] == 0x06)
               : (cam_regs[0x3814] == 0x31 && cam_regs[0x3815] == 0x31 && cam_regs[0x3618] == 0x00 &&
                  cam_regs[0x3709] == 0x52 && cam_regs[0x4004] == 0x02),
          "mode registers for zoom %u (0x3814 %02x)", zoom, cam_regs[0x3814]);
    CHECK(sd >= 1 && sd <= 4 && (cam_regs[0x3035] & 0x0F) == 1, "system divider 0x3035 = %02x", cam_regs[0x3035]);
    CHECK(he <= 2623 && ve <= 1951 && (hs & 1) == 0 && (vs & 1) == 0, "window outside the sensor");
    CHECK((he - hs + 1) / sub + 280 <= hts, "HTS %u too short for a %u-pixel row", hts, (he - hs + 1) / sub);
    CHECK(vts >= (ve - vs + 1) / sub + 24, "VTS %u too short (Linux minimum vblank 24)", vts);
    CHECK(hts >= 1896 && hts <= 8191, "HTS %u outside 1896..8191", hts);
    CHECK(line_us >= line_lo && line_us <= line_hi, "output line period %.1f us, expected %.1f..%.1f",
          line_us, line_lo, line_hi);
    CHECK(fps >= fps_lo && fps <= fps_hi, "%.1f fps, expected %.1f..%.1f", fps, fps_lo, fps_hi);
    /* 640 bytes per output line must leave within one sensor ROW (<= 90 %):
     * measured on the board (14.3 MHz broke zoom 1 at 116 us lines).  Only
     * checked for the 116 us mode: 53 us lines need a PCLK-clocked receiver. */
    if (line_lo > 100.0)
        CHECK(640.0 / (IPCLK_MHZ / cam_regs[0x3824] / sd) < row_us * 0.9, "PCLK %.1f MHz too slow for a %.1f us row",
              IPCLK_MHZ / cam_regs[0x3824] / sd, row_us);
    else
        printf("    (needs PCLK >= %.1f MHz)\n", 640.0 / (row_us * 0.9));
    CHECK(r16(0x3a02) < vts && r16(0x3a14) < vts && r16(0x3a02) > vts / 2, "max exposure %u (VTS %u)", r16(0x3a02), vts);
    CHECK(abs((int)r16(0x3a08) - (int)(row_us > 0 ? 10000.0 / row_us : 0)) <= 1, "B50 step %u", r16(0x3a08));
    CHECK(abs((int)r16(0x3a0a) - (int)(8333.3 / row_us)) <= 1, "B60 step %u", r16(0x3a0a));
    CHECK(cam_regs[0x3a0e] >= 1 && cam_regs[0x3a0e] * r16(0x3a08) <= vts, "max 50 Hz bands");
}

int main(void)
{
    MBWB_CAM_Ov5640Config cfg;
    MBWB_CAM_Info info;
    u32 st;
    u16 id;

    cam_reset_regs();

    printf("1. initialize\n");
    CHECK(MBWB_CAM_initialize(CAM_BASE) == XST_SUCCESS, "initialize failed");
    CHECK(m_ctrl == 0x4U, "CTRL after initialize %x", m_ctrl);

    printf("2. ov5640Init (defaults)\n");
    MBWB_CAM_ov5640Defaults(&cfg);
    double t0 = now_us;
    CHECK(MBWB_CAM_ov5640Init(&cfg) == XST_SUCCESS, "ov5640Init failed");
    printf("  took %.0f ms of SCCB/sleep time, %u register writes\n", (now_us - t0) / 1000.0, cam_nwrites);
    CHECK(!cam_reset_too_short, "RESETB not held >= 1 ms with XCLK running");
    CHECK(!cam_sccb_too_early, "SCCB access < 20 ms after RESETB release");
    CHECK(!pwdn_driven, "PWDN driven high (shorted if R7 is fitted)");
    CHECK(cam_first_writes[0] == 0x3103 && cam_first_writes[1] == 0x3008, "setup does not start with 0x3103, 0x3008");
    CHECK(cam_regs[0x3008] == 0x02 && cam_streaming(), "not streaming at the end");
    CHECK(cam_regs[0x4300] == 0x61 && cam_regs[0x501f] == 0x01, "format %02x %02x", cam_regs[0x4300], cam_regs[0x501f]);
    CHECK(r16(0x3808) == 320 && r16(0x380a) == 320, "output size %ux%u", r16(0x3808), r16(0x380a));
    CHECK(cam_regs[0x5001] == 0xa3, "ISP scaler not on (0x5001 = %02x)", cam_regs[0x5001]);
    CHECK(cam_regs[0x3034] == 0x18 && cam_regs[0x3035] == 0x11 && cam_regs[0x3036] == 98 &&
          cam_regs[0x3037] == 0x13 && cam_regs[0x3108] == 0x01, "PLL registers");
    CHECK(cam_regs[0x460c] == 0x22 && cam_regs[0x3824] == 14, "PCLK divider");
    CHECK(cam_regs[0x3820] == 0x46 && cam_regs[0x3821] == 0x00, "flip/mirror %02x %02x", cam_regs[0x3820], cam_regs[0x3821]);
    CHECK(cam_regs[0x503d] == 0x00, "colour bars on");
    CHECK(cam_regs[0x3503] == 0x00, "AEC/AGC not auto");
    CHECK(m_size == ((320U << 16) | 320U), "peripheral SIZE %x", m_size);
    CHECK((m_ctrl & 0xFE0U) == 0, "sampling options not default: CTRL %x", m_ctrl);
    check_timing(1, 112.0, 125.0, 24.0, 27.0);

    printf("3. zoom levels, 116 us lines (LCD at 50 MHz)\n");
    CHECK(MBWB_CAM_ov5640MaxZoom(116) == 3 && MBWB_CAM_ov5640MaxZoom(53) == 3 && MBWB_CAM_ov5640MaxZoom(232) == 3,
          "max zoom %u %u %u", MBWB_CAM_ov5640MaxZoom(116), MBWB_CAM_ov5640MaxZoom(53), MBWB_CAM_ov5640MaxZoom(232));
    for (u32 z = 0; z <= MBWB_CAM_ov5640MaxZoom(116); z++) {
        CHECK(MBWB_CAM_ov5640SetZoom(z) == XST_SUCCESS, "SetZoom(%u) failed", z);
        CHECK(cam_regs[0x3008] == 0x02 && cam_streaming(), "not streaming after SetZoom(%u)", z);
        check_timing(z, 112.0, 125.0, 24.0, 27.0);
    }
    /* a write that does not take: SetZoom writes the set again */
    MBWB_CAM_ov5640SetZoom(0);
    cam_drop_reg = 0x380d; cam_drop_n = 1;
    CHECK(MBWB_CAM_ov5640SetZoom(2) == XST_SUCCESS, "SetZoom did not retry a lost write");
    CHECK(cam_drop_n == 0 && cam_streaming(), "retry: drop %d, streaming %d", cam_drop_n, cam_streaming());
    check_timing(2, 112.0, 125.0, 24.0, 27.0);
    /* ... and gives up (still streaming) when it keeps failing */
    cam_drop_reg = 0x3805; cam_drop_n = 100;
    CHECK(MBWB_CAM_ov5640SetZoom(3) == XST_FAILURE, "SetZoom missed a register that never took");
    CHECK(cam_streaming(), "not streaming after a failed SetZoom");
    cam_drop_n = 0;
    /* in standby it stays in standby */
    MBWB_CAM_ov5640Stream(false);
    CHECK(MBWB_CAM_ov5640SetZoom(1) == XST_SUCCESS && cam_regs[0x3008] == 0x42, "SetZoom woke the sensor");
    MBWB_CAM_ov5640Stream(true);
    CHECK(MBWB_CAM_ov5640SetZoom(9) == XST_SUCCESS && r16(0x3804) - r16(0x3800) + 1 == 320 + 32, "zoom clamp");
    /* levels 0-2 keep v1.2's 102 MHz clock at 116 us lines; 1:1 needs divider 2 */
    for (u32 z = 0; z < MBWB_CAM_ZOOM_LEVELS; z++) {
        MBWB_CAM_ov5640SetZoom(z);
        CHECK(cam_regs[0x3035] == (z == 3 ? 0x21 : 0x11), "zoom %u: 0x3035 = %02x", z, cam_regs[0x3035]);
    }
    /* and back from the full-resolution mode to the subsampled one */
    MBWB_CAM_ov5640SetZoom(1);
    check_timing(1, 112.0, 125.0, 24.0, 27.0);
    printf("  232 us lines (LCD at 25 MHz):\n");
    MBWB_CAM_ov5640SetLineTime(232);
    for (u32 z = 0; z < MBWB_CAM_ZOOM_LEVELS; z++) {
        CHECK(MBWB_CAM_ov5640SetZoom(z) == XST_SUCCESS, "SetZoom(%u) at 232 us failed", z);
        check_timing(z, 224.0, 250.0, 12.0, 13.6);
    }
    printf("  53 us lines (LCD at 100 MHz needs 51.2 us):\n");
    MBWB_CAM_ov5640SetLineTime(53);
    for (u32 z = 0; z < MBWB_CAM_ZOOM_LEVELS; z++) {
        MBWB_CAM_ov5640SetZoom(z);
        /* levels 0 and 1 are held back by the minimum HTS (1896): ~56 and ~74 us lines */
        check_timing(z, 52.5, z == 1 ? 75.0 : z == 0 ? 57.0 : 54.0, z == 1 ? 40.0 : 50.0, 61.0);
    }
    MBWB_CAM_ov5640SetLineTime(116);
    MBWB_CAM_ov5640SetZoom(1);
    check_timing(1, 112.0, 125.0, 24.0, 27.0);

    printf("4. options\n");
    MBWB_CAM_ov5640SetFlipMirror(false, true);
    CHECK(cam_regs[0x3820] == 0x40 && cam_regs[0x3821] == 0x06, "flip/mirror %02x %02x", cam_regs[0x3820], cam_regs[0x3821]);
    MBWB_CAM_ov5640ColorBars(true);
    CHECK(cam_regs[0x503d] == 0x80, "colour bars");
    MBWB_CAM_ov5640Flash(true);
    CHECK(cam_regs[0x3016] == 0x02 && cam_regs[0x301c] == 0x02 && cam_regs[0x3019] == 0x02, "flash on");
    MBWB_CAM_ov5640Flash(false);
    CHECK(cam_regs[0x3019] == 0x00, "flash off");
    MBWB_CAM_ov5640SetPclkDivider(40);
    CHECK(cam_regs[0x3824] == 31, "PCLK divider clamp");
    MBWB_CAM_ov5640SetPclkDivider(14);
    MBWB_CAM_setSccbClock(400000);
    CHECK((m_sccbcfg >> 16) == 62 && (m_sccbcfg & 0xFF) == 0x78, "SCCBCFG %x for 400 kHz", m_sccbcfg);
    MBWB_CAM_setSccbClock(100000);
    CHECK((m_sccbcfg >> 16) == 249, "SCCBCFG %x for 100 kHz", m_sccbcfg);
    CHECK(MBWB_CAM_ov5640ReadId(&id) == XST_SUCCESS && id == 0x5640, "chip ID %04x", id);

    printf("5. polarity detection\n");
    CHECK(MBWB_CAM_detectPolarity() == XST_SUCCESS && !(m_ctrl & 0x40U), "HREF high not detected");
    cam_href_inverted = 1;
    CHECK(MBWB_CAM_detectPolarity() == XST_SUCCESS && (m_ctrl & 0x40U), "HREF low not detected");
    MBWB_CAM_getInfo(&info);
    CHECK(info.last_w == 320 && info.last_h == 320 && info.pclk_khz == 10208, "info %u x %u, %u kHz",
          info.last_w, info.last_h, info.pclk_khz);
    printf("  %u frames, frame %.1f ms\n", info.frames, info.frame_clocks / 100000.0);

    printf("6. live view and capture\n");
    MBWB_CAM_liveStart(0, 80);
    CHECK(lcd_win[0] == 0 && lcd_win[1] == 80 && lcd_win[2] == 319 && lcd_win[3] == 399, "LCD window %u,%u..%u,%u",
          lcd_win[0], lcd_win[1], lcd_win[2], lcd_win[3]);
    CHECK(m_live == 1 && !lcd_live_while_busy, "live view started before the LCD was idle");
    CHECK(MBWB_CAM_liveIsOn(), "liveIsOn");
    MBWB_CAM_setDownscalerOwner(true);
    CHECK(m_ctrl & 0x10U, "DS_OWN");
    MBWB_CAM_capture(MBWB_CAM_CAPTURE_DS_MASK | MBWB_CAM_CAPTURE_LCD_MASK);
    CHECK(m_capture == 6, "CAPTURE %x", m_capture);
    CHECK(MBWB_CAM_waitCapture(200, &st) == XST_SUCCESS && (st & 0x10000U), "capture: status %x", st);
    m_cap_err = 0x20000U;                     /* LCD overflow: matters only with the LCD as a sink */
    MBWB_CAM_capture(MBWB_CAM_CAPTURE_DS_MASK);
    CHECK(MBWB_CAM_waitCapture(200, &st) == XST_SUCCESS, "DS capture failed on an LCD overflow");
    MBWB_CAM_capture(MBWB_CAM_CAPTURE_DS_MASK | MBWB_CAM_CAPTURE_LCD_MASK);
    CHECK(MBWB_CAM_waitCapture(200, &st) == XST_FAILURE, "LCD overflow not reported");
    m_cap_err = 0x80000U;
    MBWB_CAM_capture(MBWB_CAM_CAPTURE_DS_MASK);
    CHECK(MBWB_CAM_waitCapture(200, &st) == XST_FAILURE, "size error not reported");
    m_cap_err = 0;
    MBWB_CAM_capture(MBWB_CAM_CAPTURE_DS_MASK);
    m_cap_done_at = 1e30;                     /* never finishes */
    CHECK(MBWB_CAM_waitCapture(100, &st) == XST_FAILURE, "timeout not reported");
    MBWB_CAM_captureCancel();
    CHECK(m_capture == 0, "cancel");
    MBWB_CAM_liveStop();
    CHECK(m_live == 0, "liveStop");

    printf("7. no camera\n");
    cam_present = 0;
    CHECK(MBWB_CAM_ov5640ReadId(&id) == XST_FAILURE, "ReadId without a camera");
    m_ctrl = 0x4;
    t0 = now_us;
    CHECK(MBWB_CAM_ov5640Init(NULL) == XST_FAILURE, "Init without a camera");
    CHECK(now_us - t0 < 100000.0, "Init without a camera took %.0f ms", (now_us - t0) / 1000.0);
    CHECK(MBWB_CAM_waitFrames(1, 50) == false, "frames without a camera");
    CHECK(MBWB_CAM_detectPolarity() == XST_FAILURE, "polarity without a camera");
    CHECK(!pwdn_driven, "PWDN driven high");

    printf("8. test pattern\n");
    MBWB_CAM_testPattern(true, 3, 760, 20);
    CHECK(m_tpcfg == ((20U << 24) | (760U << 8) | 3U) && (m_ctrl & 0x800U), "TPCFG %x CTRL %x", m_tpcfg, m_ctrl);
    MBWB_CAM_testPattern(false, 3, 760, 20);
    CHECK(!(m_ctrl & 0x800U), "test pattern off");

    if (errors == 0) printf("*** DRIVER TEST PASSED ***\n");
    else             printf("*** DRIVER TEST FAILED: %d errors ***\n", errors);
    return errors != 0;
}
