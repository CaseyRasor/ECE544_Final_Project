/**
 * @file    app_model.c
 * @brief   Host test of sw/apps/test_mbwb_camera_freertos.c: register model of
 *          the whole Wishbone system + FreeRTOS stand-ins + a scripted session.
 *
 * @detail
 * The app and the real drivers are compiled for the PC (stubs/ and
 * ../drv_test/stubs/ replace the BSP).  Every Xil_In32/Xil_Out32 lands here:
 *   0x41C0_0000  AXI timer 0 (stopwatch counter 1 = model time)
 *   region 0     board I/O: switches and buttons from the script, LEDs
 *   region 1     seven-segment display (written, not checked)
 *   region 3     LCD: CPU writes are counted; any while the camera owns the
 *                LCD (live view or an LCD capture) is an error
 *   region 4     ESP32 link: mailbox requests from the script, replies kept,
 *                downscaler EN / count (12288 words after a DS capture)
 *   region 5     CNN: START needs a loaded input; done 0.8 ms later via the ISR
 *   region 6     wb_camera + an OV5640 register file (as in drv_test)
 * Time advances with each register access, usleep, vTaskDelay and taskYIELD;
 * the script runs from there.  The scenario is the first argument:
 *   camera     OV5640 present: live view, capture, zoom, info, SW0/SW2, leave
 *   nocamera   no sensor: test bars
 *   noperiph   bitstream without wb_camera: SW15 is refused, Wi-Fi still works
 *   stream     (final_application) camera frames to the ESP32, viewer count
 *   jstream    (final_application) the same with the hardware JPEG encoder
 *              (wb_camera v1.1): CAMJPEG files, a bad frame dropped, SW5 raw
 *   cnnview    (final_application) SW4 CNN view, board-test console commands
 * 0x4060_0000 is the console UART Lite: con_send() queues characters for the
 * app's board-test commands (final_application only).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "FreeRTOS.h"
#include "task.h"
#include "xil_types.h"
#include "video_display.h"

static double now_us;
static int    errors;
static char   console[1 << 20];
static size_t console_n;
static char   esp_tx[1 << 16];
static size_t esp_tx_n;

#define CHECK(c, ...) do { if (!(c)) { printf("\n  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); errors++; } } while (0)

static void sim_poll(void);
#ifdef FINAL_APP
void sim_rtos_preempt(void);
static void advance(double us) { now_us += us; sim_poll(); sim_rtos_preempt(); }
#else
static void advance(double us) { now_us += us; sim_poll(); }
#endif

/* ------------------------------------------------------------------ console */
void sim_vprintf(const char *fmt, va_list ap)
{
    char buf[1024];
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    if (n < 0) return;
    fputs(buf, stdout);
    if (console_n + (size_t)n < sizeof console) {
        memcpy(console + console_n, buf, (size_t)n);
        console_n += (size_t)n;
        console[console_n] = '\0';
    }
}
void sim_printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    sim_vprintf(fmt, ap);
    va_end(ap);
}
static int said(const char *t)    { return strstr(console, t) != NULL; }
static int esp_got(const char *t) { return strstr(esp_tx, t) != NULL; }

/* Bytes the app queues for the ESP32: text goes to esp_tx; after a
 * "CAMFRAME <seq> 204800 <class>" line the 204,800 frame bytes are checked
 * instead (RGB565 high byte first; the model's camera pixels count up). */
static u32 rgb_led[2];
static u32 cam_frames_rx, cam_frames_bad, bin_left, bin_count;
/* "CAMJPEG <seq> <bytes> <class> <quality>": SOI, the 605-byte header ending
 * in SOS, the model encoder's scan (bytes counting up, 1500..2399 of them), EOI */
static u32 cam_jpegs_rx, cam_jpegs_bad, jbin_left, jbin_total, jbin_n;
static u32 cam_jpegs_q30, jbin_quality;   /* good frames labelled quality 30 (viewer's choice) */
static u8  jbin_prev;
static int jbin_bad;
static int bin_hi = -1, bin_bad;
static u16 bin_prev;
static char tx_line[96];
static size_t tx_line_n;
static void tx_byte(u8 c)
{
    if (jbin_left) {
        const u32 i = jbin_n++;
        const u32 scan_end = jbin_total - 2U;
        if ((i == 0 && c != 0xFF) || (i == 1 && c != 0xD8)) jbin_bad = 1;
        if ((i == 591 && c != 0xFF) || (i == 592 && c != 0xDA)) jbin_bad = 1;      /* SOS */
        if (i > 605 && i < scan_end && c != (u8)(jbin_prev + 1U)) jbin_bad = 1;
        if ((i == scan_end && c != 0xFF) || (i == scan_end + 1U && c != 0xD9)) jbin_bad = 1;
        jbin_prev = c;
        if (--jbin_left == 0) {
            cam_jpegs_rx++;
            const u32 scan = jbin_total - 607U;
            if (jbin_bad || scan < 1500U || scan >= 2400U) cam_jpegs_bad++;
            else if (jbin_quality == 30U) cam_jpegs_q30++;
        }
        return;
    }
    if (bin_left) {
        if (bin_hi < 0) bin_hi = c;
        else {
            const u16 p = (u16)((bin_hi << 8) | c);
            bin_hi = -1;
            if (bin_count && p != (u16)(bin_prev + 1U)) bin_bad = 1;
            bin_prev = p;
            bin_count++;
        }
        if (--bin_left == 0) { cam_frames_rx++; if (bin_bad || bin_count != 320U * 320U) cam_frames_bad++; }
        return;
    }
    if (esp_tx_n + 1 < sizeof esp_tx) esp_tx[esp_tx_n++] = (char)c;
    if (c == '\n') {
        unsigned seq = 0, bytes = 0;
        tx_line[tx_line_n] = 0;
        unsigned quality = 0;
        char label[16];
        if (sscanf(tx_line, "CAMFRAME %u %u", &seq, &bytes) == 2 && bytes == 204800U) {
            bin_left = bytes; bin_count = 0; bin_bad = 0; bin_hi = -1;
        }
        if (sscanf(tx_line, "CAMJPEG %u %u %15s %u", &seq, &bytes, label, &quality) == 4 && bytes > 607U) {
            /* 70 by default, 30 once the jstream scenario's viewer asks for it */
            jbin_left = jbin_total = bytes; jbin_n = 0; jbin_quality = quality;
            jbin_bad = (quality != 70U && quality != 30U);
        }
        tx_line_n = 0;
    } else if (tx_line_n + 1 < sizeof tx_line) {
        tx_line[tx_line_n++] = (char)c;
    }
}

/* ------------------------------------------------------------------ board I/O */
static u32 sw, btn, leds;
static u32 bio_en, bio_st;             /* IRQ_ENABLE, IRQ_STATUS (W1C) */
#ifdef FINAL_APP
static u32 bio_last;                   /* the inputs at the last look */
#endif
/* the LCD-speed switch: SW13 in final_application (-DFINAL_APP), SW14 in camera_app */
#ifdef FINAL_APP
#define SW_SLOW 0x2000U
#else
#define SW_SLOW 0x4000U
#endif

/* ------------------------------------------------------------------ console UART RX */
#define A_UART 0x40600000U
static char   uart_in[256];
static size_t uart_in_n, uart_in_pos;
static void con_send(const char *t)
{
    while (*t && uart_in_n < sizeof uart_in) uart_in[uart_in_n++] = *t++;
}

/* ------------------------------------------------------------------ LCD */
static u32 lcd_clkdiv = 3, lcd_writes, lcd_bad_writes;
static double lcd_busy_until;

/* ------------------------------------------------------------------ ESP link */
static u32 esp_mbox, esp_mbox_new, esp_user, esp_ds_en, esp_ds_count, esp_ctrl;
static int esp_ds_lag;      /* reads before the last word leaves the downscaler pipeline */

/* ------------------------------------------------------------------ CNN */
static XInterruptHandler cnn_isr;
static u32 cnn_irq_en, cnn_irq_st, cnn_starts, cnn_bad_starts;
static int cnn_loaded;               /* the downscaler wrote the whole input (ABORT clears) */
static double cnn_done_at = -1;
#ifndef FINAL_APP
static u32 notify;
#endif

/* ------------------------------------------------------------------ camera */
static int    periph_present = 1, cam_present = 1;
static u32    m_ctrl = 0x4, m_size, m_sccbcfg = (249U << 16) | 0x78U, m_xclkdiv = 1, m_lcdthr = 256;
static u32    m_tpcfg, m_live, m_capture, m_sticky, m_sccb_result, m_cap_sinks, m_captures, m_last_sinks;
static double frame_us(void);
static double m_cap_done_at = -1, preview_start;
static u32 preview_read, preview_frames;
static bool preview_pending, injected_preview_error;
static u32 preview_level(void)
{
    if (!preview_pending || now_us < preview_start) return 0;
    const double words = (now_us - preview_start) * 51200.0 / frame_us();
    const u32 written = words >= 51200.0 ? 51200U : (u32)words;
    return written - preview_read;
}
static u8     cam_regs[65536];
static double cam_stream_start = -1, cam_reset_release = -1;
static int    pwdn_driven, sccb_early;

static void cam_reset_regs(void)
{
    memset(cam_regs, 0, sizeof cam_regs);
    cam_regs[0x300A] = 0x56; cam_regs[0x300B] = 0x40; cam_regs[0x3008] = 0x42;
    cam_stream_start = -1;
}
static int cam_powered(void) { return cam_present && (m_ctrl & 1U) && !(m_ctrl & 6U); }
static u32 r16(u16 a)        { return ((u32)cam_regs[a] << 8) | cam_regs[a + 1]; }
static double frame_us(void)
{
    if (m_ctrl & 0x800U) return 47000.0;               /* test bars: 340 lines of 112 us */
    u32 hts = r16(0x380c), vts = r16(0x380e);
    return (hts && vts) ? hts * (double)vts / 102.083333 : 40000.0;
}
static int frames_flowing(void)
{
    return (m_ctrl & 0x800U) || (cam_powered() && cam_regs[0x3008] == 0x02);
}
static double frames_since;                              /* frames start flowing */
static u32 frame_count(void)
{
    return frames_flowing() ? (u32)((now_us - frames_since) / frame_us()) : 0U;
}
static void flow_update(int was)
{
    if (!was && frames_flowing()) frames_since = now_us;
}

/* Whole frames the live view sent to the LCD (CAM_FRAMES[31:16]).  lcd_stall
 * models a live path that stopped sending: only a live view restart (LIVE
 * 0 -> 1) gets it going again. */
static u32 lcd_acc, live_from;
static int lcd_stall;
static u32 lcd_frames_now(void)
{
    const u32 fc = frame_count();
    if (!m_live || lcd_stall) return lcd_acc;
    return lcd_acc + ((fc >= live_from) ? fc - live_from : 0U);
}
static void set_live(u32 on)
{
    if (m_live && !on) lcd_acc = lcd_frames_now();
    if (!m_live && on) { live_from = frame_count(); lcd_stall = 0; }
    m_live = on;
}
static void lcd_freeze(void) { lcd_acc = lcd_frames_now(); lcd_stall = 1; }

/* Hardware JPEG encoder (CAM 0x80..0x94), jstream only.  Each frame encoded
 * (CONT, or ONE once) puts 1500..2399 scan bytes counting up into the 1024-word
 * FIFO a frame time after it starts; frame 3 comes out flagged bad. */
static int    jpg_present;
static u32    jm_ctrl, jm_qwrites, jm_frames, jm_sticky;
static u32    jm_dc_rcp;                 /* luma DC entry of the last tables (q70: 6554, q30: 2427) */
static double jm_next = -1;
static u32    jm_fifo[1024], jm_head, jm_n, jm_lq[4], jm_lq_n, jm_overflows;
static void jm_frame(void)
{
    const u32 id = jm_frames++;
    const u32 len = 1500U + (id * 37U) % 900U, words = (len + 3U) / 4U;
    int bad = id == 3U;
    u32 w = 0;
    for (; w < words; w++) {
        if (jm_n >= 1024U) { bad = 1; jm_overflows++; break; }
        u32 v = 0;
        for (u32 b = 0; b < 4U; b++) v |= (u32)(u8)(id * 3U + w * 4U + b) << (8U * b);
        jm_fifo[(jm_head + jm_n++) % 1024U] = v;
    }
    jm_sticky |= 0x10000U | (bad ? 0x20000U : 0U);
    if (jm_lq_n < 4U) jm_lq[jm_lq_n++] = 0x80000000U | (bad ? 0x40000000U : 0U) | (w < words ? w * 4U : len);
    else jm_sticky |= 0x40000U;
}
static void jm_update(void)
{
    if (!(jm_ctrl & 3U) || !frames_flowing()) { jm_next = -1; return; }
    if (jm_next < 0) jm_next = now_us + 1.5 * frame_us();
    while ((jm_ctrl & 3U) && now_us >= jm_next) {
        jm_frame();
        jm_next += frame_us();
        jm_ctrl &= ~2U;
    }
}

/* SCCB fault injection: the next sccb_drop_n writes to sccb_drop_reg are
 * acknowledged but do not take */
static u16 sccb_drop_reg;
static int sccb_drop_n;

/* Capture completion, evaluated lazily */
static void cam_update(void)
{
    if (m_cap_done_at >= 0 && now_us >= m_cap_done_at) {
        m_cap_done_at = -1;
        m_sticky |= 0x10000U;
        if ((m_cap_sinks & 1U) && !injected_preview_error) {
            m_sticky |= 0x40000U;
            injected_preview_error = true;
        }
        if ((m_cap_sinks & 2U) && esp_ds_en && (m_ctrl & 0x10U)) { esp_ds_count = 12287; esp_ds_lag = 3; cnn_loaded = 1; }
        if (m_cap_sinks & 4U) { set_live(0); lcd_busy_until = now_us + 200.0; }
        m_cap_sinks = 0;
    }
}
static int lcd_owned_by_camera(void)
{
    cam_update();
    return m_live || (m_cap_sinks & 4U);
}

static void sccb_cmd(u32 v)
{
    int read = (int)(v >> 31);
    u16 reg = (u16)(v >> 8);
    u8 dat = (u8)v;
    int ack = cam_powered() && (m_sccbcfg & 0xFF) == 0x78;
    if (ack && now_us - cam_reset_release < 20000.0) sccb_early = 1;
    advance((read ? 49 : 38) * 4.0 * ((m_sccbcfg >> 16) + 1) / 100.0);
    if (!ack) { m_sccb_result = 0x2FFU; return; }
    m_sccb_result = read ? cam_regs[reg] : 0U;
    if (read) return;
    int was = frames_flowing();
    if (reg == 0x3008 && (dat & 0x80)) { cam_reset_regs(); return; }
    if (sccb_drop_n > 0 && reg == sccb_drop_reg) { sccb_drop_n--; return; }
    cam_regs[reg] = dat;
    flow_update(was);
}

static void ctrl_write(u32 v)
{
    int was = frames_flowing();
    if (v & 2U) pwdn_driven = 1;
    if ((m_ctrl & 4U) && !(v & 4U)) { cam_reset_release = now_us; cam_reset_regs(); }
    m_ctrl = v & 0xFF7U;
    flow_update(was);
}

/* ------------------------------------------------------------------ registers */
#define A_TIMER 0x41C00000U
#define A_BIO   0x80000000U
#define A_SSEG  0x80010000U
#define A_LCD   0x80030000U
#define A_ESP   0x80040000U
#define A_CNN   0x80050000U
#define A_CAM   0x80060000U

u32 model_in32(UINTPTR a)
{
    advance(0.1);
    if (a == A_UART + 8U) return uart_in_pos < uart_in_n ? 1U : 0U;      /* STAT: RX valid */
    if (a == A_UART) return uart_in_pos < uart_in_n ? (u8)uart_in[uart_in_pos++] : 0U;
    if (a >= A_TIMER && a < A_TIMER + 0x10000U) return (a - A_TIMER == 0x18U) ? (u32)(now_us * 100.0) : 0x80U;
    if (a < 0x80000000U || a >= 0x80070000U) { CHECK(0, "read of %08lx", (unsigned long)a); return 0; }
    u32 region = (u32)((a >> 16) & 7U), off = (u32)(a & 0xFFFFU);
    switch (region) {
    case 0: return off == 0 ? ((btn << 27) | sw) : off == 4 ? leds : off == 8 ? bio_en : off == 12 ? bio_st : 0U;
    case 1: return 0;
    case 3:
        if (off == 0x20) return 0x37373936U;
        if (off == 0x24) return 512U;
        if (off == 0x04) return (lcd_owned_by_camera() || now_us < lcd_busy_until) ? 1U : 4U;
        if (off == 0x08) return lcd_clkdiv;
        return 0;
    case 4:
        switch (off) {
        case 0x00: return esp_ctrl;
        case 0x04: return 0x4U | (esp_mbox_new ? 0x100000U : 0U);
        case 0x08: return esp_user;
        case 0x14: return esp_mbox;
        case 0x28: case 0x2C: case 0x48: case 0x4C: return 0x80000000U;
        case 0x30: return 0x45535049U;
        case 0x34: return (1024U << 16) | 4096U;
        case 0x40: return esp_ds_en | ((esp_ds_count == 12288) ? 0x100U : 0U) | 0x800U;
        case 0x44: cam_update();
            if (esp_ds_count == 12287 && esp_ds_lag > 0 && --esp_ds_lag == 0) esp_ds_count = 12288;
            return esp_ds_count;
        default:   return 0;
        }
    case 5:
        if (off == 0x00) return 0x434E4E34U;
        if (off == 0x10) return cnn_irq_st;
        if (off == 0x14) return 2U;
        if (off == 0x18) return 120000U;
        if (off >= 0x100 && off < 0x110) return (u32)(int)(((off - 0x100) / 4) * 10 - 15);
        if (off >= 0x1000) return 0x40404040U;
        return 0;
    case 6:
        if (!periph_present) return 0;
        cam_update();
        switch (off >> 2) {
        case 0:  return m_ctrl;
        case 1:  return m_sticky | (frames_flowing() ? 4U : 0U) | ((m_live || (m_cap_sinks & 4U)) ? 8U : 0U)
                        | (m_cap_done_at >= 0 ? 0x30U : 0U);
        case 2:  return m_capture;
        case 3:  return m_size;
        case 4:  return frame_count() ? ((320U << 16) | (((m_ctrl >> 6) & 1U) ? 0x2A8U : 320U)) : 0U;
        case 5:  return (frame_count() & 0xFFFFU) | ((lcd_frames_now() & 0xFFFFU) << 16);
        case 6:  return (u32)(frame_us() * 100.0);
        case 7:  return 11600;
        case 8:  return 6300;
        case 9:  return frames_flowing() ? 10208U : 0U;
        case 10: {
            CHECK(preview_level() != 0U, "read from empty camera FIFO");
            const u32 pixel = 2U * preview_read++;
            return (u16)pixel | ((u32)(u16)(pixel + 1U) << 16);
        }
        case 11: return (1024U << 16) | preview_level();
        case 12: return m_sccb_result;
        case 13: return m_sccbcfg;
        case 14: return m_xclkdiv;
        case 15: return m_lcdthr;
        case 16: return m_tpcfg;
        case 17: return 0x43414D35U;
        case 19: return m_live;
        case 32: case 33: case 34: case 35: case 36: case 37:
            if (!jpg_present) return 0;                     /* wb_camera v1.0: nothing there */
            jm_update();
            switch (off >> 2) {
            case 32: return jm_ctrl & 3U;
            case 33: return jm_sticky | (jm_lq_n ? 2U : 0U) | (jm_next >= 0 ? 1U : 0U);
            case 34: {
                if (!jm_lq_n) return 0;
                const u32 v = jm_lq[0];
                for (u32 i = 1; i < jm_lq_n; i++) jm_lq[i - 1] = jm_lq[i];
                jm_lq_n--;
                return v;
            }
            case 35: {
                CHECK(jm_n != 0, "read from empty JPEG FIFO");
                if (!jm_n) return 0;
                const u32 v = jm_fifo[jm_head];
                jm_head = (jm_head + 1U) % 1024U; jm_n--;
                return v;
            }
            case 36: return (1024U << 16) | jm_n;
            default: return 0;
            }
        default: return 0;
        }
    default:
        CHECK(0, "read of unused region %u", region);
        return 0;
    }
}

void model_out32(UINTPTR a, u32 v)
{
    advance(0.1);
    if (a >= A_TIMER && a < A_TIMER + 0x10000U) return;
    if (a < 0x80000000U || a >= 0x80070000U) { CHECK(0, "write of %08lx", (unsigned long)a); return; }
    u32 region = (u32)((a >> 16) & 7U), off = (u32)(a & 0xFFFFU);
    switch (region) {
    case 0: if (off == 4) leds = v & 0xFFFFU;
            if (off == 8) bio_en = v;
            if (off == 12) bio_st &= ~v;
            if (off == 0x20 || off == 0x24) rgb_led[(off - 0x20) / 4] = v;
            return;
    case 1: return;
    case 3:
        if (off == 0x00 || off == 0x04) return;               /* CTRL: reset / backlight */
        lcd_writes++;
        if (lcd_owned_by_camera()) lcd_bad_writes++;
        if (off == 0x08) lcd_clkdiv = v & 0xFFU;
        return;
    case 4:
        switch (off) {
        case 0x00: esp_ctrl = v & ~0x30000U; return;     /* (not the FIFO flush pulses) */
        case 0x04: if (v & 0x100000U) esp_mbox_new = 0; return;
        case 0x08: esp_user = v; return;
        case 0x20: tx_byte((u8)v); return;
        case 0x24:
            for (int i = 0; i < 4; i++) tx_byte((u8)(v >> (8 * i)));
            return;
        case 0x40: esp_ds_en = v & 1U; esp_ds_count = 0; return;
        default:   return;
        }
    case 5:
        if (off == 0x04) {
            if (v == 2U) { cnn_done_at = -1; cnn_loaded = 0; }
            if (v == 1U) {
                cnn_starts++;
                if (!cnn_loaded) cnn_bad_starts++;
                cnn_loaded = 0;
                cnn_done_at = now_us + 800.0;
            }
        }
        if (off == 0x0C) cnn_irq_en = v;
        if (off == 0x10) cnn_irq_st &= ~v;
        return;
    case 6:
        if (!periph_present) return;
        cam_update();
        switch (off >> 2) {
        case 0:  ctrl_write(v); return;
        case 1:  m_sticky &= ~(v & 0x1F0000U); return;
        case 2:
            m_capture = v & 7U;
            if (v) {
                m_cap_sinks = v & 7U;
                m_cap_done_at = now_us + 1.5 * frame_us();
                if (v & 1U) {
                    preview_pending = true;
                    preview_start = now_us + 0.5 * frame_us();
                    preview_read = 0U;
                } else {
                    m_last_sinks = m_cap_sinks;
                    m_captures++;
                }
            }
            else   { m_cap_sinks = 0; m_cap_done_at = -1; }
            return;
        case 3:  m_size = v; return;
        case 12: sccb_cmd(v); return;
        case 13: m_sccbcfg = v; return;
        case 14: m_xclkdiv = v; return;
        case 15: m_lcdthr = v; return;
        case 16: m_tpcfg = v; return;
        case 32: case 33: case 37:
            CHECK(jpg_present, "JPEG encoder write (%x) without the encoder", off);
            jm_update();
            if (off == 0x80) {
                if (v & 4U) { jm_n = jm_head = jm_lq_n = 0; jm_next = -1; }
                jm_ctrl = v & 3U;
            } else if (off == 0x84) {
                jm_sticky &= ~(v & 0x70000U);
            } else {
                CHECK(((v >> 16) & 0x7FU) < 128U && (v & 0xFFFFU) != 0U, "JPG_QTAB %08x", v);
                if (((v >> 16) & 0x7FU) == 0U) jm_dc_rcp = v & 0xFFFFU;
                jm_qwrites++;
            }
            return;
        case 19:
            if ((v & 1U) && now_us < lcd_busy_until) CHECK(0, "live view started while the LCD was busy");
            if (!(v & 1U) && m_live) lcd_busy_until = now_us + 200.0;
            set_live(v & 1U);
            return;
        default: CHECK(0, "camera write to %x", off); return;
        }
    default:
        CHECK(0, "write to unused region %u", region);
    }
}

void model_usleep(unsigned long us) { advance((double)us); }

/* ------------------------------------------------------------------ interrupts */
static XInterruptHandler isr_tab[8];
static int irq_off, crit_nesting, in_isr;
BaseType_t xPortInstallInterruptHandler(uint8_t Id, XInterruptHandler H, void *Ref)
{
    (void)Ref;
    if (Id < 8) isr_tab[Id] = H;
    if (Id == 6) cnn_isr = H;
    return pdPASS;
}
void vPortEnableInterrupt(uint8_t Id) { (void)Id; }
uint32_t sim_msr(void) { return (irq_off || in_isr) ? 0U : 2U; }
void sim_irq_enable(int on) { irq_off = !on; }
void sim_critical(int enter) { crit_nesting += enter ? 1 : -1; }
int sim_irqs_masked(void) { return irq_off || crit_nesting || in_isr; }

#ifdef FINAL_APP
/* Level-sensitive interrupts, taken between register accesses while the
 * CPU has interrupts on: the handler must clear its cause. */
static unsigned isr_calls[8];
static void run_isr(int id)
{
    const int saved = irq_off;
    isr_calls[id]++;
    in_isr = 1;
    isr_tab[id](NULL);
    in_isr = 0;
    irq_off = saved;                    /* the MSR comes back on return */
}
static void dispatch_irqs(void)
{
    const u32 in = (btn << 27) | sw;
    bio_st |= (in ^ bio_last) & 0xF800FFFFU;
    bio_last = in;
    for (int k = 0; k < 8 && !sim_irqs_masked(); k++) {
        if (isr_tab[6] && (cnn_irq_st & cnn_irq_en & 3U))          run_isr(6);
        else if (isr_tab[2] && (bio_st & bio_en))                   run_isr(2);
        else if (isr_tab[5] && (esp_ctrl & 8U) && esp_mbox_new)     run_isr(5);
        else break;
    }
}
#endif

/* ------------------------------------------------------------------ FreeRTOS */
#ifndef FINAL_APP
static TaskFunction_t task_fn;
TickType_t xTaskGetTickCount(void) { return (TickType_t)(now_us / 1000.0); }
void vTaskDelay(TickType_t t) { advance(t * 1000.0); }
void sim_yield(void) { advance(5.0); }
void vTaskNotifyGiveFromISR(TaskHandle_t t, BaseType_t *w) { (void)t; *w = 0; notify++; }
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return (TaskHandle_t)1; }
void vTaskSuspend(TaskHandle_t t) { (void)t; CHECK(0, "task suspended"); exit(1); }
BaseType_t xTaskCreate(TaskFunction_t f, const char *n, uint32_t s, void *a, UBaseType_t p, TaskHandle_t *h)
{
    (void)s; (void)a; (void)p; (void)h;
    if (strcmp(n, "image") == 0) task_fn = f;
    return pdPASS;
}
void vTaskStartScheduler(void) { task_fn(NULL); }
UBaseType_t uxTaskGetSystemState(TaskStatus_t *t, UBaseType_t m, void *r) { (void)t; (void)m; (void)r; return 0; }
BaseType_t xTaskGetSchedulerState(void) { return taskSCHEDULER_RUNNING; }

/* The host model consumes each submitted preview immediately. Target
 * scheduling and overlapping LCD output are exercised on the FPGA. */
struct HostQueue {
    u16 *pixels[8];                  /* free frame buffers (video_display_init_n: up to 8) */
    unsigned count;
};
static struct HostQueue free_frames, display_frames;

/* The free-buffer queue holds pointers, the display queue DisplayFrames. */
QueueHandle_t xQueueCreate(UBaseType_t length, UBaseType_t size)
{
    CHECK(length <= 8U, "more frame buffers than the model holds: %u", (unsigned)length);
    return size == sizeof(u16 *) ? &free_frames : &display_frames;
}

/* Submitted frames are consumed at once, so none ever waits for display. */
UBaseType_t uxQueueMessagesWaiting(QueueHandle_t queue)
{
    return queue == &display_frames ? 0U : queue->count;
}

BaseType_t xQueueReceive(QueueHandle_t queue, void *item, TickType_t wait)
{
    (void)wait;
    if (!queue->count) return pdFALSE;
    *(u16 **)item = queue->pixels[0];
    for (unsigned i = 1; i < queue->count; i++) queue->pixels[i - 1] = queue->pixels[i];
    queue->count--;
    return pdPASS;
}

#endif /* !FINAL_APP */

/* A frame submitted for display: a CNN-view picture or a whole preview.
 * Returns 1 for a CNN-view picture. */
static u32 cv_pictures;              /* CNN-view pictures (SW4) */
#ifdef FINAL_APP
static int check_display_frame(const DisplayFrame *job)
{
    const u16 *px = job->pixels;
    if (job->cls != 0xFFU) return 0;     /* browser video (not in these scenarios) */
    if (px[259U * 320U + 48U + 215U] == 0x2104U) {
        /* SW4: the CNN input (the model's 0x40 bytes -> 0x4208) doubled at
         * x 32..287, rows 0..255, black around it; score bars under it */
        CHECK(px[0] == 0 && px[31] == 0 && px[32] == 0x4208U && px[255U * 320U + 287U] == 0x4208U &&
              px[288] == 0 && px[256U * 320U + 32U] != 0x4208U,
              "CNN view picture: %04x %04x %04x %04x", px[0], px[32], px[255U * 320U + 287U], px[288]);
        CHECK(!lcd_owned_by_camera(), "CNN view while the camera owns the LCD");
        cv_pictures++;
        return 1;
    }
    bool complete = true;
    for (u32 i = 0; i < 320U * 320U; i++) {
        if (px[i] != (u16)i) complete = false;
    }
    CHECK(complete, "preview frame incomplete or pixel order reversed");
    CHECK(!(m_sticky & 0x40000U), "overflowed preview submitted for display");
    CHECK(!lcd_owned_by_camera(), "preview bypassed the display queue");
    preview_frames++;
    return 0;
}
#endif

static void cnn_check_done(void)
{
    if (cnn_done_at >= 0 && now_us >= cnn_done_at) {
        cnn_done_at = -1;
        cnn_irq_st |= 1U;
#ifndef FINAL_APP
        if ((cnn_irq_en & 1U) && cnn_isr) cnn_isr(NULL);
#endif
    }
}

#ifdef FINAL_APP
/* sim_rtos.c: every queue send; DisplayFrames are checked as submitted. */
void sim_queue_send_hook(size_t item_size, const void *item)
{
    if (item_size == sizeof(DisplayFrame)) (void)check_display_frame(item);
}
void sim_rtos_set_send_hook(void (*hook)(size_t, const void *));
double sim_now_us(void) { return now_us; }
void sim_idle(double us) { advance(us); }
static void finish(void);
void sim_fail(const char *why) { CHECK(0, "%s", why); finish(); }
#else
BaseType_t xQueueSend(QueueHandle_t queue, const void *item, TickType_t wait)
{
    (void)wait;
    if (queue == &display_frames) {
        const DisplayFrame *job = item;
        const u16 *px = job->pixels;
        if (px[259U * 320U + 48U + 215U] == 0x2104U) {
            /* SW4: the CNN input (the model's 0x40 bytes -> 0x4208) doubled at
             * x 32..287, rows 0..255, black around it; score bars under it */
            CHECK(px[0] == 0 && px[31] == 0 && px[32] == 0x4208U && px[255U * 320U + 287U] == 0x4208U &&
                  px[288] == 0 && px[256U * 320U + 32U] != 0x4208U,
                  "CNN view picture: %04x %04x %04x %04x", px[0], px[32], px[255U * 320U + 287U], px[288]);
            CHECK(!lcd_owned_by_camera(), "CNN view while the camera owns the LCD");
            cv_pictures++;
            xQueueSend(&free_frames, &job->pixels, 0);
            return pdPASS;
        }
        bool complete = true;
        for (u32 i = 0; i < 320U * 320U; i++) {
            if (px[i] != (u16)i) complete = false;
        }
        CHECK(complete, "preview frame incomplete or pixel order reversed");
        CHECK(!(m_sticky & 0x40000U), "overflowed preview submitted for display");
        CHECK(!lcd_owned_by_camera(), "preview bypassed the display queue");
        preview_frames++;
        xQueueSend(&free_frames, &job->pixels, 0);
    } else {
        CHECK(queue->count < 8U, "display buffer released twice");
        queue->pixels[queue->count++] = *(u16 *const *)item;
    }
    return pdPASS;
}

uint32_t ulTaskNotifyTake(BaseType_t Clear, TickType_t Wait)
{
    double end = now_us + Wait * 1000.0;
    for (;;) {
        cnn_check_done();
        if (notify) { uint32_t n = notify; notify = Clear ? 0 : notify - 1; return n; }
        if (now_us >= end) return 0;
        advance(50.0);
    }
}
#endif /* !FINAL_APP */

/* ------------------------------------------------------------------ script */
typedef struct { double ms; void (*fn)(void); } Step;
static const Step *script;
static size_t script_n, script_i;
static double t_ready = -1;
static const char *scenario;

static void press(u32 b) { btn = b; }
static void release(void) { btn = 0; }
/* a photo (class 1, cat): label 0xFF would be browser video */
static void mailbox_image(u32 idx) { esp_mbox = 0x02000010U | (idx << 16) | (0x01U << 8); esp_mbox_new = 1; }

static void finish(void)
{
    CHECK(!pwdn_driven, "PWDN driven high");
    CHECK(!sccb_early, "SCCB access < 20 ms after RESETB release");
    CHECK(lcd_bad_writes == 0, "%u CPU writes to the LCD while the camera owned it", lcd_bad_writes);
    CHECK(cnn_bad_starts == 0, "%u CNN STARTs without a whole input", cnn_bad_starts);
    printf("\n[%s] %.1f s simulated, %u LCD writes, %u captures, %u CNN runs\n", scenario, now_us / 1e6,
           lcd_writes, m_captures, cnn_starts);
#ifdef FINAL_APP
    printf("[%s] interrupts: board I/O %u, ESP32 mailbox %u, CNN %u\n", scenario,
           isr_calls[2], isr_calls[5], isr_calls[6]);
#endif
    if (errors == 0) printf("*** APP TEST %s PASSED ***\n", scenario);
    else             printf("*** APP TEST %s FAILED: %d errors ***\n", scenario, errors);
    exit(errors != 0);
}

static void sim_poll(void)
{
    static int busy;
    if (busy) return;
    busy = 1;
    cnn_check_done();
#ifdef FINAL_APP
    dispatch_irqs();
#endif
    if (t_ready < 0 && esp_got("FPGA image app ready")) t_ready = now_us;
    while (t_ready >= 0 && script_i < script_n && now_us >= t_ready + script[script_i].ms * 1000.0) {
        printf("\n---- script t=+%.0f ms ----\n", script[script_i].ms);
        script[script_i++].fn();
    }
    if (now_us > 120e6) { CHECK(0, "simulation ran away"); finish(); }
    busy = 0;
}

/* ---------------- scenario: camera present ---------------- */
static u32 cnn0, cap0;
static void a_enter(void)      { sw = 0x8000U; }
static void a_live(void)
{
    CHECK(said("OV5640 (chip ID 0x5640) set up"), "camera not set up");
    CHECK(said("320x320 frames arriving"), "polarity not detected");
    CHECK(m_live == 1, "live view not on");
    CHECK(m_ctrl & 0x10U, "camera does not own the downscaler");
    CHECK(lcd_clkdiv == 0, "LCD clock divider %u, expected 0 (50 MHz)", lcd_clkdiv);
    CHECK(cam_regs[0x3008] == 0x02, "sensor not streaming");
    CHECK(leds & 0x8000U, "LED15 off");
    CHECK(r16(0x3800) == 656 && r16(0x380c) == 2960, "zoom 1 timing: HS %u HTS %u", r16(0x3800), r16(0x380c));
}
static void a_info_auto(void)  { CHECK(said("[camera] OV5640, zoom 1"), "no automatic camera report"); }
static void a_mbox(void)       { mailbox_image(7); }
static void a_mbox_chk(void)
{
    CHECK(esp_got("IMAGE error camera mode"), "ESP32 image not refused in camera mode");
    CHECK(!(esp_user & 0x4U), "STATUS_IMAGE set in camera mode");
}
static void a_capture(void)    { cnn0 = cnn_starts; cap0 = m_captures; press(0x10); }
static void a_shot1(void)
{
    CHECK(m_captures == cap0 + 1 && m_last_sinks == 6, "capture: %u, sinks %u", m_captures - cap0, m_last_sinks);
    CHECK(cnn_starts == cnn0 + 1, "CNN not started after the capture");
    CHECK(said("[shot 1] frame captured in"), "no capture report");
    CHECK(said("[shot 1] dog (expected ?) -: classified in"), "no result for shot 1");
    CHECK(m_live == 0, "live view still on after the capture");
    CHECK(!esp_got("CLASS 1"), "camera result sent to the ESP32");
}
static void a_back_live(void)  { CHECK(m_live == 1, "not back to the live view after the hold"); }
static void a_zoom_in(void)    { press(0x01); }
static void a_zoom2(void)
{
    CHECK(r16(0x3800) == 976 && said("[camera] zoom 2: 640"), "zoom 2 not applied (HS %u)", r16(0x3800));
    CHECK(m_live == 1, "live view off after zoom");
}
static void a_zoom_out(void)   { press(0x02); }
static void a_zoom1(void)      { CHECK(r16(0x3800) == 656 && m_live == 1, "zoom 1 not applied"); }
static void a_info(void)       { console_n = 0; console[0] = 0; press(0x04); }
static void a_info_chk(void)   { CHECK(said("[camera] OV5640, zoom 1") && said("PCLK 10208 kHz"), "no BTND report"); }
static void a_soft(void)       { sw |= 0x1U; cnn0 = cnn_starts; press(0x10); }
static void a_soft_chk(void)
{
    CHECK(said("[shot 2] capture (software CNN"), "SW0 not used for the shot");
    CHECK(said("[shot 2] dog (expected ?) -: classified in") || said("[shot 2] "), "no result for shot 2");
    CHECK(said("+ software CNN"), "software CNN result missing");
    CHECK(cnn_starts == cnn0 + 1, "hardware CNN not run for the comparison");
}
static void a_btnu(void)       { sw &= ~0x1U; press(0x08); }
static void a_btnu_chk(void)   { CHECK(m_live == 1, "BTNU did not return to the live view"); }
static void a_slow(void)       { sw |= SW_SLOW; }     /* LCD 25 MHz */
static void a_slow_chk(void)     /* 25 MHz, 232 us lines: zoom 1 kept, longer rows */
{
    CHECK(lcd_clkdiv == 1 && r16(0x3800) == 656 && r16(0x380c) == 5920 && cam_regs[0x3035] == 0x11 && m_live == 1,
          "LCD switch up: clkdiv %u HS %u HTS %u 0x3035 %02x live %u", lcd_clkdiv, r16(0x3800), r16(0x380c),
          cam_regs[0x3035], m_live);
    CHECK(said("[camera] LCD 25 MHz, 232 us camera lines, zoom 1"), "no LCD switch message");
}
static void a_fast(void)       { sw &= ~SW_SLOW; }
static void a_fast_chk(void)   { CHECK(lcd_clkdiv == 0 && r16(0x380c) == 2960 && cam_regs[0x3035] == 0x11 && m_live == 1, "LCD switch down: clkdiv %u HTS %u", lcd_clkdiv, r16(0x380c)); }
static void a_cap3(void)       { cap0 = m_captures; press(0x10); }
static void a_cap4(void)       { press(0x10); }
static void a_cap4_chk(void)
{
    CHECK(m_captures == cap0 + 2 && said("[shot 4]"), "BTNC during the result did not capture again");
}
static void a_leave(void)      { sw = 0; }
static void a_left(void)
{
    CHECK(m_live == 0 && !(m_ctrl & 0x10U) && !(m_ctrl & 0x800U), "camera still active: CTRL %x live %u", m_ctrl, m_live);
    CHECK(cam_regs[0x3008] == 0x42, "sensor not in standby");
    CHECK(lcd_clkdiv == 0, "LCD clock divider %u, expected 0 (Wi-Fi mode, 50 MHz)", lcd_clkdiv);
    CHECK(!(leds & 0x8000U), "LED15 still on");
    CHECK(said("=== Wi-Fi image mode"), "no mode message");
}
static void a_wifi_img(void)   { mailbox_image(9); }
static void a_wifi_chk(void)
{
    CHECK(said("[img 9] receiving"), "ESP32 image not accepted in Wi-Fi mode");
    CHECK(!esp_got("IMAGE error camera mode\r\nIMAGE error"), "refused twice");
}
static void a_reenter(void)    { sw = 0x8000U; }
static void a_reenter_chk(void)
{
    CHECK(m_live == 1 && cam_regs[0x3008] == 0x02, "camera mode not re-entered");
    CHECK(said("=== camera mode") , "no mode message");
}

/* the live view stops reaching the LCD: the watchdog restarts it (no sensor reset) */
static u32 rec0;
static void a_stall(void)      { console_n = 0; console[0] = 0; lcd_freeze(); }
static void a_stall_chk(void)
{
    CHECK(said("LCD frozen: restarting the live view"), "frozen LCD not noticed");
    CHECK(!said("resetting and setting up the OV5640"), "sensor reset for a frozen LCD");
    CHECK(m_live == 1 && !lcd_stall, "live view not restarted (live %u stall %d)", m_live, lcd_stall);
}
/* a zoom whose window registers never take: the sensor is set up again */
static void a_zoom_bad(void)   { console_n = 0; console[0] = 0; sccb_drop_reg = 0x3805; sccb_drop_n = 3; press(0x01); }
static void a_zoom_bad_chk(void)
{
#ifdef FINAL_APP   /* reported with the register, set up again at once (no watchdog recovery) */
    CHECK(said("register 0x3805 did not take"), "failed zoom not reported");
    CHECK(said("setting the OV5640 up again") && said("set up in"), "no sensor setup after a failed zoom");
    CHECK(m_live == 1, "not live after the failed zoom");
#else
    CHECK(said("did not take the new window"), "failed zoom not reported");
    CHECK(said("resetting and setting up the OV5640 again"), "no sensor setup after a failed zoom");
    CHECK(said("recovered: live again") && m_live == 1, "not live after the failed zoom");
#endif
    CHECK(r16(0x3800) == 976 && r16(0x3804) == 976 + 640 + 32 - 1, "zoom 2 window after the recovery: %u..%u",
          r16(0x3800), r16(0x3804));
    (void)rec0;
}

static const Step scen_camera[] = {
    {  10, a_enter }, { 800, a_live }, { 2000, a_info_auto },
    { 2100, a_mbox }, { 2300, a_mbox_chk },
    { 2500, a_capture }, { 2560, release }, { 3200, a_shot1 },
    { 8500, a_back_live },
    { 8600, a_zoom_in }, { 8660, release }, { 9000, a_zoom2 },
    { 9300, a_zoom_out }, { 9360, release }, { 9700, a_zoom1 },
    { 10000, a_info }, { 10060, release }, { 10200, a_info_chk },
    { 10500, a_soft }, { 10560, release }, { 11800, a_soft_chk },
    { 12000, a_btnu }, { 12060, release }, { 12300, a_btnu_chk },
    { 12500, a_slow }, { 13000, a_slow_chk }, { 13200, a_fast }, { 13700, a_fast_chk },
    { 14000, a_cap3 }, { 14060, release }, { 14800, a_cap4 }, { 14860, release }, { 15800, a_cap4_chk },
    { 16000, a_leave }, { 16400, a_left },
    { 16600, a_wifi_img }, { 17000, a_wifi_chk },
    { 22000, a_reenter }, { 23000, a_reenter_chk },
    { 23600, a_stall }, { 27000, a_stall_chk },
    { 27500, a_zoom_bad }, { 27560, release }, { 30000, a_zoom_bad_chk },
    { 30500, finish },
};

/* ---------------- scenario: camera stream to the website ---------------- */
static void s_keep(void)       { esp_mbox = 0x04000000U; esp_mbox_new = 1; }
static void s_green(void)
{
    CHECK(esp_user == (0x0001U | 0x0008U | 0x0100U) || (esp_user & 0x0181U) == 0x0101U,
          "camera mode status %04x: want READY + STREAM, no PIPELINE", esp_user);
    CHECK(rgb_led[0] == 0x80006000U && rgb_led[1] == 0x80006000U, "RGB LEDs %08x %08x, want green", rgb_led[0], rgb_led[1]);
    CHECK(cam_frames_rx == 0, "frames sent with nobody watching");
}
static u32 s_n0;
static void s_red(void)
{
    CHECK(rgb_led[0] == 0x80600000U, "RGB LED %08x, want red while watched", rgb_led[0]);
    CHECK(cam_frames_rx >= 5 && cam_frames_bad == 0, "%u frames to the ESP32, %u bad", cam_frames_rx, cam_frames_bad);
    printf("  stream: %u frames to the ESP32, %u bad, %u captures\n", cam_frames_rx, cam_frames_bad, m_captures);
    CHECK(said("[live]"), "live classification stopped while streaming");
    s_n0 = cam_frames_rx;
}
static void s_sw14(void)       { sw |= 0x4000U; s_n0 = cam_frames_rx; }
static void s_sw14_chk(void)
{
    CHECK(!(esp_user & 0x0100U), "STREAM bit with SW14 up (%04x)", esp_user);
    CHECK(rgb_led[0] == 0U, "RGB LEDs on with SW14 up");
    CHECK(cam_frames_rx <= s_n0 + 1, "frames still sent with SW14 up (%u -> %u)", s_n0, cam_frames_rx);
    CHECK(said("[stream] off (SW14 up)"), "no stream-off message");
}
static void s_sw14_down(void)  { sw &= ~0x4000U; }
/* keep-alives with the viewer count (0x0480NNNN) */
static void s_three(void)      { esp_mbox = 0x04800003U; esp_mbox_new = 1; }
static void s_three_chk(void)
{
    CHECK(said("[stream] viewers -1"), "legacy keep-alive: count not unknown");
    CHECK(said("[stream] viewers 3"), "viewer count 3 not taken");
    CHECK(rgb_led[0] == 0x80600000U, "RGB LED %08x, want red with 3 viewers", rgb_led[0]);
    con_send("@state\n");
}
static void s_state_chk(void)  { CHECK(said("viewers=3 shown=3 rgb=red"), "@state: viewers"); }
static void s_none(void)       { esp_mbox = 0x04800000U; esp_mbox_new = 1; s_n0 = cam_frames_rx; }
static void s_none_chk(void)
{
    CHECK(said("[stream] viewers 0"), "last viewer left: count not 0");
    CHECK(rgb_led[0] == 0x80006000U, "RGB LED %08x, want green at once when the last viewer left", rgb_led[0]);
    CHECK(cam_frames_rx <= s_n0 + 2, "frames still sent with 0 viewers (%u -> %u)", s_n0, cam_frames_rx);
}
static void s_quiet_chk(void)  { CHECK(rgb_led[0] == 0x80006000U, "RGB LED %08x: green again 2 s after the last request", rgb_led[0]); }
static void s_leave_chk(void)
{
    CHECK(rgb_led[0] == 0U && !(esp_user & 0x0100U) && (esp_user & 0x0080U), "after camera mode: RGB %08x status %04x",
          rgb_led[0], esp_user);
    CHECK(bin_left == 0, "a camera frame left half sent");
}
static void s_img_chk(void)    { CHECK(said("[img 9] receiving") && esp_got("IMAGE 9 "), "photo after streaming: no clean IMAGE reply"); }

static const Step scen_stream[] = {
    {  10, a_enter }, { 800, a_live }, { 1500, s_green },
    { 1600, s_keep }, { 2100, s_keep }, { 2600, s_keep }, { 3100, s_keep }, { 3500, s_red },
    { 3600, s_keep }, { 3650, s_sw14 }, { 4100, s_keep }, { 4500, s_sw14_chk },
    { 4600, s_sw14_down }, { 7000, s_quiet_chk },
    { 7010, s_three }, { 7500, s_three }, { 7900, s_three_chk }, { 8000, s_state_chk },
    { 8100, s_none }, { 8300, s_none_chk },
    { 8400, s_keep }, { 8600, a_leave }, { 9100, s_leave_chk },
    { 9300, a_wifi_img }, { 13300, s_img_chk },
    { 13800, finish },
};

/* ---------------- scenario: stream with the hardware JPEG encoder ---------------- */
static u32 j_n0, j_raw0;
static void j_idle_chk(void)
{
    CHECK(jm_ctrl == 0 && cam_jpegs_rx == 0, "encoder on with nobody watching (ctrl %u)", jm_ctrl);
}
static void j_watch_chk(void)
{
    printf("  jstream: %u JPEGs to the ESP32, %u bad, %u encoded, %u raw frames, %u table writes, %u overflows\n",
           cam_jpegs_rx, cam_jpegs_bad, jm_frames, cam_frames_rx, jm_qwrites, jm_overflows);
    /* 128 table writes per encoder start; the bad frame restarts it (resync) */
    CHECK(jm_ctrl == 1U && jm_qwrites >= 128U && jm_qwrites % 128U == 0U && jm_dc_rcp == 6554U,
          "encoder: ctrl %u, %u table writes, DC %u", jm_ctrl, jm_qwrites, jm_dc_rcp);
    CHECK(cam_jpegs_rx >= 10 && cam_jpegs_bad == 0, "%u JPEGs to the ESP32, %u bad", cam_jpegs_rx, cam_jpegs_bad);
    CHECK(cam_frames_rx == 0, "raw frames sent in JPEG mode (%u)", cam_frames_rx);
    CHECK(jm_overflows == 0, "the app let the encoder FIFO overflow %u times", jm_overflows);
    CHECK(cam_jpegs_rx + 4U >= jm_frames, "%u frames encoded, only %u sent", jm_frames, cam_jpegs_rx);
    CHECK(said("[live]"), "live classification stopped while streaming");
    con_send("@state\n");
}
static void j_state_chk(void)
{
    CHECK(said("jpg=on jq=70 ") && said("jbad=1 jresync=1\r"), "@state: jpg=on jq=70, jbad=1 jresync=1");
}
static u32 j_qw0;
static void j_raw(void)        { sw |= 0x0020U; j_n0 = cam_jpegs_rx; j_raw0 = cam_frames_rx; j_qw0 = jm_qwrites; s_keep(); }
static void j_raw_chk(void)
{
    CHECK(jm_ctrl == 0U, "encoder still on with SW5 up");
    CHECK(cam_frames_rx >= j_raw0 + 3U && cam_frames_bad == 0, "raw frames with SW5 up: %u (%u bad)",
          cam_frames_rx - j_raw0, cam_frames_bad);
    CHECK(cam_jpegs_rx <= j_n0 + 2U, "JPEGs still sent with SW5 up");
}
static void j_jpeg(void)       { sw &= ~0x0020U; j_n0 = cam_jpegs_rx; s_keep(); }
static void j_jpeg_chk(void)
{
    CHECK(jm_ctrl == 1U && jm_qwrites > j_qw0 && jm_qwrites % 128U == 0U,
          "encoder not restarted (ctrl %u, %u table writes)", jm_ctrl, jm_qwrites);
    CHECK(cam_jpegs_rx >= j_n0 + 5U && cam_jpegs_bad == 0, "JPEGs after SW5 down: %u (%u bad)",
          cam_jpegs_rx - j_n0, cam_jpegs_bad);
}
/* a viewer sets the stream quality to 30: keep-alive 0x048QNNNN, Q = 30, 1 viewer */
static u32 j_q0;
static void j_q30(void)        { esp_mbox = 0x04800000U | (30U << 16) | 1U; esp_mbox_new = 1; }
static void j_q30_start(void)  { j_q30(); j_q0 = cam_jpegs_q30; }
static void j_q30_chk(void)
{
    CHECK(jm_ctrl == 1U && jm_dc_rcp == 2427U, "quality 30: encoder ctrl %u, DC %u (want 2427)", jm_ctrl, jm_dc_rcp);
    CHECK(cam_jpegs_q30 >= j_q0 + 5U && cam_jpegs_bad == 0, "quality 30: %u frames (%u bad)",
          cam_jpegs_q30 - j_q0, cam_jpegs_bad);
    con_send("@state\n");
}
static void j_q30_state_chk(void) { CHECK(said("jq=30 "), "@state: jq=30"); }
static void j_leave_chk(void)
{
    CHECK(jm_ctrl == 0U, "encoder on after camera mode");
    CHECK(bin_left == 0 && jbin_left == 0, "a frame left half sent");
}
static const Step scen_jstream[] = {
    {  10, a_enter }, { 800, a_live }, { 1500, j_idle_chk },
    { 1600, s_keep }, { 2100, s_keep }, { 2600, s_keep }, { 3100, s_keep }, { 3500, j_watch_chk },
    { 3600, j_state_chk }, { 3650, j_raw }, { 4100, s_keep }, { 4600, s_keep }, { 5000, j_raw_chk },
    { 5100, j_jpeg }, { 5600, s_keep }, { 6100, s_keep }, { 6400, j_jpeg_chk },
    { 6450, j_q30_start }, { 6950, j_q30 }, { 7400, j_q30_chk }, { 7450, j_q30_state_chk },
    { 7500, s_keep }, { 7600, a_leave }, { 8100, j_leave_chk },
    { 8300, a_wifi_img }, { 12300, s_img_chk },
    { 12800, finish },
};

/* ---------------- scenario: CNN view (SW4) through the board-test console ---------------- */
static u32 v_n0, v_cap0;
static void v_on(void)         { con_send("@sw 8010\n"); }
static void v_on_chk(void)
{
    CHECK(said("@ok sw 8010"), "@sw not answered");
    CHECK(said("[camera] what the CNN sees (SW4 up)"), "SW4 not noticed");
    CHECK(m_live == 0, "camera live view still on in the CNN view");
    CHECK(cv_pictures >= 5, "%u CNN-view pictures in 0.9 s", cv_pictures);
    CHECK(leds & 0x10U, "LED4 off");
    v_n0 = cv_pictures;
    con_send("@state\n");
}
static void v_state_chk(void)
{
    CHECK(said("@state mode=live sw=8010 zoom=1 max=3 lcd=50") && said("view=cnn"), "@state in the CNN view");
}
static void v_zoom(void)       { con_send("@btn R\n"); }
static void v_zoom_chk(void)
{
    CHECK(said("@ok btn R") && said("[camera] zoom 2"), "@btn R did not zoom");
    CHECK(m_live == 0 && cv_pictures > v_n0, "CNN view not back after the zoom (live %u)", m_live);
}
static void v_shot(void)       { v_cap0 = m_captures; con_send("@btn C\n"); }
static void v_shot_chk(void)
{
    CHECK(m_captures == v_cap0 + 1 && m_last_sinks == 6 && said("[shot 1]"), "BTNC in the CNN view: no shot");
    v_n0 = cv_pictures;
}
static void v_back_chk(void)   { CHECK(m_live == 0 && cv_pictures > v_n0, "not back to the CNN view after the shot"); }
static void v_off(void)        { con_send("@sw 8000\n"); }
static void v_off_chk(void)
{
    CHECK(said("[camera] camera view (SW4 down)") && m_live == 1, "SW4 down: live view %u", m_live);
    v_n0 = cv_pictures;
    con_send("@sw -\n");
}
static void v_board_chk(void)
{
    CHECK(said("@ok sw board 8000") && m_live == 1, "@sw - did not give the switches back");
    CHECK(cv_pictures == v_n0, "CNN-view pictures in the camera view");
    con_send("@what\n");
}
static void v_bad_chk(void)    { CHECK(said("@err unknown what"), "unknown command not answered"); }
static const Step scen_cnnview[] = {
    {  10, a_enter }, { 800, a_live },
    { 1000, v_on }, { 1900, v_on_chk }, { 2000, v_state_chk },
    { 2100, v_zoom }, { 2800, v_zoom_chk },
    { 3000, v_shot }, { 4000, v_shot_chk }, { 9500, v_back_chk },
    { 9600, v_off }, { 10300, v_off_chk }, { 10500, v_board_chk }, { 10600, v_bad_chk },
    { 10700, finish },
};

/* ---------------- scenario: no OV5640 ---------------- */
static void b_live(void)
{
    CHECK(said("no OV5640 on the SCCB bus"), "missing camera not reported");
    CHECK((m_ctrl & 0x800U) && m_tpcfg == ((8U << 24) | (760U << 8) | 3U), "test bars: CTRL %x TPCFG %x", m_ctrl, m_tpcfg);
    CHECK(m_live == 1 && lcd_clkdiv == 0, "live view with the test bars");
}
static void b_shot(void)
{
    CHECK(cnn_starts == cnn0 + 1 && said("[shot 1] dog"), "test-bar shot not classified");
}
static void b_zoom(void)       { CHECK(said("test bars: no zoom"), "zoom with the test bars"); }
static void b_slow_chk(void)   { CHECK(m_tpcfg == ((8U << 24) | (2260U << 8) | 3U) && lcd_clkdiv == 1, "LCD switch up: TPCFG %x", m_tpcfg); }
static void b_left(void)       { CHECK(!(m_ctrl & 0x810U) && m_live == 0, "test bars still on: CTRL %x", m_ctrl); }
static const Step scen_nocamera[] = {
    { 10, a_enter }, { 600, b_live },
    { 1000, a_capture }, { 1060, release }, { 1800, b_shot },
    { 7000, a_zoom_in }, { 7060, release }, { 7300, b_zoom },
    { 7500, a_slow }, { 8000, b_slow_chk },
    { 8500, a_leave }, { 9000, b_left },
    { 9500, finish },
};

/* ---------------- scenario: no camera peripheral ---------------- */
static void c_chk(void)
{
    CHECK(said("Camera      no camera peripheral in this bitstream"), "start-up message");
    CHECK(said("no camera peripheral (region 6)"), "SW15 not refused");
    CHECK(m_live == 0 && !said("=== Wi-Fi image mode"), "camera mode entered without the peripheral");
}
static void c_img(void)        { CHECK(said("[img 3] receiving"), "Wi-Fi image not accepted"); }
static void c_once(void)
{
    const char *p = strstr(console, "no camera peripheral (region 6)");
    CHECK(p && !strstr(p + 10, "no camera peripheral (region 6)"), "refusal repeated");
}
static void c_mbox(void)       { mailbox_image(3); }
static const Step scen_noperiph[] = {
    { 10, a_enter }, { 500, c_chk }, { 600, c_mbox }, { 1000, c_img }, { 5000, c_once }, { 5500, finish },
};

/* ------------------------------------------------------------------ entry */
int app_main(void);

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOFBF, 1 << 16);
    scenario = argc > 1 ? argv[1] : "camera";
#ifdef FINAL_APP
    sim_rtos_set_send_hook(sim_queue_send_hook);
#endif
    cam_reset_regs();
    if (!strcmp(scenario, "camera"))        { script = scen_camera;   script_n = sizeof scen_camera / sizeof *scen_camera; }
    else if (!strcmp(scenario, "stream"))   { script = scen_stream;   script_n = sizeof scen_stream / sizeof *scen_stream; }
    else if (!strcmp(scenario, "jstream"))  { script = scen_jstream;  script_n = sizeof scen_jstream / sizeof *scen_jstream; jpg_present = 1; }
    else if (!strcmp(scenario, "cnnview"))  { script = scen_cnnview;  script_n = sizeof scen_cnnview / sizeof *scen_cnnview; }
    else if (!strcmp(scenario, "nocamera")) { script = scen_nocamera; script_n = sizeof scen_nocamera / sizeof *scen_nocamera; cam_present = 0; }
    else if (!strcmp(scenario, "noperiph")) { script = scen_noperiph; script_n = sizeof scen_noperiph / sizeof *scen_noperiph; periph_present = 0; cam_present = 0; }
    else { printf("unknown scenario %s\n", scenario); return 2; }
    app_main();
    CHECK(0, "app returned");
    finish();
    return 1;
}
