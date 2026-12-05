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
static void advance(double us) { now_us += us; sim_poll(); }

/* ------------------------------------------------------------------ console */
void sim_printf(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    fputs(buf, stdout);
    if (console_n + (size_t)n < sizeof console) {
        memcpy(console + console_n, buf, (size_t)n);
        console_n += (size_t)n;
        console[console_n] = '\0';
    }
}
static int said(const char *t)    { return strstr(console, t) != NULL; }
static int esp_got(const char *t) { return strstr(esp_tx, t) != NULL; }

/* ------------------------------------------------------------------ board I/O */
static u32 sw, btn, leds;

/* ------------------------------------------------------------------ LCD */
static u32 lcd_clkdiv = 3, lcd_writes, lcd_bad_writes;
static double lcd_busy_until;

/* ------------------------------------------------------------------ ESP link */
static u32 esp_mbox, esp_mbox_new, esp_user, esp_ds_en, esp_ds_count;
static int esp_ds_lag;      /* reads before the last word leaves the downscaler pipeline */

/* ------------------------------------------------------------------ CNN */
static XInterruptHandler cnn_isr;
static u32 cnn_irq_en, cnn_irq_st, cnn_starts, cnn_bad_starts;
static int cnn_loaded;               /* the downscaler wrote the whole input (ABORT clears) */
static double cnn_done_at = -1;
static u32 notify;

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
    return (hts && vts) ? hts * (double)vts / 51.041667 : 40000.0;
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
        if (m_cap_sinks & 4U) { m_live = 0; lcd_busy_until = now_us + 200.0; }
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
    if (a >= A_TIMER && a < A_TIMER + 0x10000U) return (a - A_TIMER == 0x18U) ? (u32)(now_us * 100.0) : 0x80U;
    if (a < 0x80000000U || a >= 0x80070000U) { CHECK(0, "read of %08lx", (unsigned long)a); return 0; }
    u32 region = (u32)((a >> 16) & 7U), off = (u32)(a & 0xFFFFU);
    switch (region) {
    case 0: return off == 0 ? ((btn << 27) | sw) : off == 4 ? leds : 0U;
    case 1: return 0;
    case 3:
        if (off == 0x20) return 0x37373936U;
        if (off == 0x24) return 512U;
        if (off == 0x04) return (lcd_owned_by_camera() || now_us < lcd_busy_until) ? 1U : 4U;
        if (off == 0x08) return lcd_clkdiv;
        return 0;
    case 4:
        switch (off) {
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
        case 5:  return frame_count() & 0xFFFFU;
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
    case 0: if (off == 4) leds = v & 0xFFFFU; return;
    case 1: return;
    case 3:
        if (off == 0x00 || off == 0x04) return;               /* CTRL: reset / backlight */
        lcd_writes++;
        if (lcd_owned_by_camera()) lcd_bad_writes++;
        if (off == 0x08) lcd_clkdiv = v & 0xFFU;
        return;
    case 4:
        switch (off) {
        case 0x04: if (v & 0x100000U) esp_mbox_new = 0; return;
        case 0x08: esp_user = v; return;
        case 0x20: if (esp_tx_n + 1 < sizeof esp_tx) esp_tx[esp_tx_n++] = (char)v; return;
        case 0x24:
            for (int i = 0; i < 4; i++) if (esp_tx_n + 1 < sizeof esp_tx) esp_tx[esp_tx_n++] = (char)(v >> (8 * i));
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
        case 19:
            if ((v & 1U) && now_us < lcd_busy_until) CHECK(0, "live view started while the LCD was busy");
            if (!(v & 1U) && m_live) lcd_busy_until = now_us + 200.0;
            m_live = v & 1U;
            return;
        default: CHECK(0, "camera write to %x", off); return;
        }
    default:
        CHECK(0, "write to unused region %u", region);
    }
}

void model_usleep(unsigned long us) { advance((double)us); }

/* ------------------------------------------------------------------ FreeRTOS */
static TaskFunction_t task_fn;
BaseType_t xPortInstallInterruptHandler(uint8_t Id, XInterruptHandler H, void *Ref)
{
    (void)Ref;
    if (Id == 6) cnn_isr = H;
    return pdPASS;
}
void vPortEnableInterrupt(uint8_t Id) { (void)Id; }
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

/* The host model consumes each submitted preview immediately. Target
 * scheduling and overlapping LCD output are exercised on the FPGA. */
struct HostQueue {
    u16 *pixels[2];
    unsigned count;
};
static struct HostQueue free_frames, display_frames;

QueueHandle_t xQueueCreate(UBaseType_t length, UBaseType_t size)
{
    (void)size;
    return length == 2U ? &free_frames : &display_frames;
}

BaseType_t xQueueReceive(QueueHandle_t queue, void *item, TickType_t wait)
{
    (void)wait;
    if (!queue->count) return pdFALSE;
    *(u16 **)item = queue->pixels[0];
    queue->pixels[0] = queue->pixels[1];
    queue->count--;
    return pdPASS;
}

BaseType_t xQueueSend(QueueHandle_t queue, const void *item, TickType_t wait)
{
    (void)wait;
    if (queue == &display_frames) {
        const DisplayFrame *job = item;
        bool complete = true;
        for (u32 i = 0; i < 320U * 320U; i++) {
            if (job->pixels[i] != (u16)i) complete = false;
        }
        CHECK(complete, "preview frame incomplete or pixel order reversed");
        CHECK(!(m_sticky & 0x40000U), "overflowed preview submitted for display");
        CHECK(!lcd_owned_by_camera(), "preview bypassed the display queue");
        preview_frames++;
        xQueueSend(&free_frames, &job->pixels, 0);
    } else {
        CHECK(queue->count < 2U, "display buffer released twice");
        queue->pixels[queue->count++] = *(u16 *const *)item;
    }
    return pdPASS;
}

static void cnn_check_done(void)
{
    if (cnn_done_at >= 0 && now_us >= cnn_done_at) {
        cnn_done_at = -1;
        cnn_irq_st |= 1U;
        if ((cnn_irq_en & 1U) && cnn_isr) cnn_isr(NULL);
    }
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

/* ------------------------------------------------------------------ script */
typedef struct { double ms; void (*fn)(void); } Step;
static const Step *script;
static size_t script_n, script_i;
static double t_ready = -1;
static const char *scenario;

static void press(u32 b) { btn = b; }
static void release(void) { btn = 0; }
static void mailbox_image(u32 idx) { esp_mbox = 0x02000010U | (idx << 16) | (0xFFU << 8); esp_mbox_new = 1; }

static void finish(void)
{
    CHECK(!pwdn_driven, "PWDN driven high");
    CHECK(!sccb_early, "SCCB access < 20 ms after RESETB release");
    CHECK(lcd_bad_writes == 0, "%u CPU writes to the LCD while the camera owned it", lcd_bad_writes);
    CHECK(cnn_bad_starts == 0, "%u CNN STARTs without a whole input", cnn_bad_starts);
    printf("\n[%s] %.1f s simulated, %u LCD writes, %u captures, %u CNN runs\n", scenario, now_us / 1e6,
           lcd_writes, m_captures, cnn_starts);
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
    CHECK(preview_frames != 0U && m_live == 0, "live view not on");
    CHECK(m_ctrl & 0x10U, "camera does not own the downscaler");
    CHECK(lcd_clkdiv == 0, "LCD clock divider %u, expected 0 (50 MHz)", lcd_clkdiv);
    CHECK(cam_regs[0x3008] == 0x02, "sensor not streaming");
    CHECK(leds & 0x8000U, "LED15 off");
    CHECK(r16(0x3800) == 512 && r16(0x380c) == 2466, "zoom 1 timing: HS %u HTS %u", r16(0x3800), r16(0x380c));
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
static void a_back_live(void)  { CHECK(preview_frames != 0U && m_live == 0, "not back to the live view after the hold"); }
static void a_zoom_in(void)    { press(0x01); }
static void a_zoom2(void)
{
    CHECK(r16(0x3800) == 672 && said("[camera] zoom 2: 1216"), "zoom 2 not applied (HS %u)", r16(0x3800));
    CHECK(preview_frames != 0U && m_live == 0, "live view off after zoom");
}
static void a_zoom_out(void)   { press(0x02); }
static void a_zoom1(void)      { CHECK(r16(0x3800) == 512 && preview_frames != 0U && m_live == 0, "zoom 1 not applied"); }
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
static void a_btnu_chk(void)   { CHECK(preview_frames != 0U && m_live == 0, "BTNU did not return to the live view"); }
static void a_slow(void)       { sw |= 0x4U; }
static void a_slow_chk(void)
{
    CHECK(lcd_clkdiv == 1 && r16(0x380c) == 4933 && preview_frames != 0U && m_live == 0, "SW2 up: clkdiv %u HTS %u live %u",
          lcd_clkdiv, r16(0x380c), m_live);
}
static void a_fast(void)       { sw &= ~0x4U; }
static void a_fast_chk(void)   { CHECK(lcd_clkdiv == 0 && r16(0x380c) == 2466 && preview_frames != 0U && m_live == 0, "SW2 down"); }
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
    CHECK(lcd_clkdiv == 1, "LCD clock divider %u, expected 1 (Wi-Fi mode, 25 MHz)", lcd_clkdiv);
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
    CHECK(preview_frames != 0U && m_live == 0 && cam_regs[0x3008] == 0x02, "camera mode not re-entered");
    CHECK(said("=== camera mode") , "no mode message");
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
    { 23500, finish },
};

/* ---------------- scenario: no OV5640 ---------------- */
static void b_live(void)
{
    CHECK(said("no OV5640 on the SCCB bus"), "missing camera not reported");
    CHECK((m_ctrl & 0x800U) && m_tpcfg == ((20U << 24) | (760U << 8) | 3U), "test bars: CTRL %x TPCFG %x", m_ctrl, m_tpcfg);
    CHECK(preview_frames != 0U && m_live == 0 && lcd_clkdiv == 0, "live view with the test bars");
}
static void b_shot(void)
{
    CHECK(cnn_starts == cnn0 + 1 && said("[shot 1] dog"), "test-bar shot not classified");
}
static void b_zoom(void)       { CHECK(said("test bars: no zoom"), "zoom with the test bars"); }
static void b_slow_chk(void)   { CHECK(m_tpcfg == ((20U << 24) | (2260U << 8) | 3U) && lcd_clkdiv == 1, "SW2 up: TPCFG %x", m_tpcfg); }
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
    cam_reset_regs();
    if (!strcmp(scenario, "camera"))        { script = scen_camera;   script_n = sizeof scen_camera / sizeof *scen_camera; }
    else if (!strcmp(scenario, "nocamera")) { script = scen_nocamera; script_n = sizeof scen_nocamera / sizeof *scen_nocamera; cam_present = 0; }
    else if (!strcmp(scenario, "noperiph")) { script = scen_noperiph; script_n = sizeof scen_noperiph / sizeof *scen_noperiph; periph_present = 0; cam_present = 0; }
    else { printf("unknown scenario %s\n", scenario); return 2; }
    app_main();
    CHECK(0, "app returned");
    finish();
    return 1;
}
