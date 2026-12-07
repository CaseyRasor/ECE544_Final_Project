/**
 * @file    MBWB_CAM.h
 * @brief   Driver for the wb_camera peripheral and the OV5640 camera behind it
 *          (Waveshare OV5640 Camera Board (B), 170 degree fisheye, Pmods JA/JB).
 *
 * @date    03-Dec-2026
 * @version 1.0
 *
 * @detail
 * Two layers:
 *
 *  1. The peripheral (MBWB_CAM.c): power/reset/XCLK, the SCCB master, frame
 *     size, live view to the LCD, frame capture to the CNN downscaler, the
 *     LCD and/or the 4 KB pixel FIFO, measurements (PCLK frequency, frame and
 *     line times, last frame size) and the built-in test pattern.
 *
 *  2. The sensor (MBWB_CAM_OV5640.c): power-up sequence, chip ID check, the
 *     register setup for 320x320 RGB565 (high byte first) with ISP scaling
 *     from a square window in the middle of the sensor ("zoom"), the pixel
 *     clock, colour bars, flip/mirror and the flash LEDs.
 *
 * Hardware data paths (no CPU per pixel):
 *   live view  camera -> LCD FIFO, a RAMWR command and W x H pixels per frame
 *              into the LCD window set by software (MBWB_CAM_liveStart)
 *   capture    one whole frame -> downscaler (CNN input, 128x128 RGB888)
 *              and/or the LCD (freezes the view on that frame) and/or the
 *              pixel FIFO (MBWB_CAM_readPixels)
 *
 * The downscaler belongs to the ESP32 link (wb_esp_spi).  While the camera
 * owns it (MBWB_CAM_setDownscalerOwner(true)) no ESP32 image can be
 * downscaled; restart it with MBWB_ESPSPI_downscaleStart(true, false) before
 * each capture, exactly as for an image from the ESP32.
 *
 * Timing helpers use usleep() (the BSP sleep timer).  Nothing here blocks
 * for longer than a frame, except MBWB_CAM_ov5640PowerUp (~25 ms) and
 * MBWB_CAM_ov5640Init (~0.2 s: ~330 register writes at 100 kHz SCCB).
 */
/* SPDX-License-Identifier: MIT */

#ifndef MBWB_CAM_H
#define MBWB_CAM_H

#include <stdbool.h>
#include "xil_types.h"
#include "MBWB_HW.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------- */
/*  Peripheral                                                                */
/* -------------------------------------------------------------------------- */

#define MBWB_CAM_IMG_W          320U    /* frame size the CNN downscaler needs */
#define MBWB_CAM_IMG_H          320U

/** Measurements from the peripheral (all from the 100 MHz system clock). */
typedef struct {
    u32 pclk_khz;       /* PCLK sampling edges in the last millisecond */
    u32 frame_clocks;   /* frame period */
    u32 line_clocks;    /* line period (line start to line start) */
    u32 href_clocks;    /* HREF active time of the last line */
    u32 last_w;         /* pixels in the last line */
    u32 last_h;         /* lines in the last frame */
    u32 frames;         /* frames started (16-bit counter) */
    u32 lcd_frames;     /* whole frames sent to the LCD (16-bit counter) */
    u32 lcd_cut;        /* LCD frames cut short by a full LCD FIFO */
    u32 lcd_skipped;    /* frames not sent because the LCD was still busy */
    u32 status;         /* CAM_STATUS */
} MBWB_CAM_Info;

/** Check the ID and put the peripheral in a known state (camera held in
 *  reset, XCLK off, live view and captures off).  XST_SUCCESS / XST_FAILURE. */
int  MBWB_CAM_initialize(UINTPTR BaseAddress);

u32  MBWB_CAM_getCtrl(void);
void MBWB_CAM_setCtrl(u32 Ctrl);
void MBWB_CAM_modifyCtrl(u32 Clear, u32 Set);
u32  MBWB_CAM_getStatus(void);
void MBWB_CAM_clearStatus(u32 Mask);    /* W1C bits (MBWB_CAM_STATUS_*_MASK) */

/** XCLK = 100 MHz / (2 * (Div + 1)); Div = 1 gives 25 MHz.  On/off with the
 *  CTRL XCLK_EN bit (MBWB_CAM_ov5640PowerUp turns it on). */
void MBWB_CAM_setXclkDivider(u32 Div);

/** Frame size the peripheral forwards (pixels outside are dropped). */
void MBWB_CAM_setFrameSize(u32 Width, u32 Height);

/** Fill an MBWB_CAM_Info from the measurement registers. */
void MBWB_CAM_getInfo(MBWB_CAM_Info *Info);

/** Wait until N frames have started; false on timeout (no PCLK/VSYNC). */
bool MBWB_CAM_waitFrames(u32 N, u32 TimeoutMs);

/* ---- SCCB (camera register bus) ---- */

/** SCL frequency in Hz (100 kHz at reset; the OV5640 allows 400 kHz). */
void MBWB_CAM_setSccbClock(u32 Hz);
/** XST_SUCCESS, or XST_FAILURE if the camera did not acknowledge. */
int  MBWB_CAM_sccbWrite(u16 Reg, u8 Value);
int  MBWB_CAM_sccbRead(u16 Reg, u8 *Value);

typedef struct {
    u16 reg;
    u8  val;
} MBWB_CAM_RegVal;

/** Write a register table; returns the number of NACKed writes (0 = all ok). */
u32  MBWB_CAM_sccbWriteTable(const MBWB_CAM_RegVal *Table, u32 Count);

/* ---- live view ---- */

/**
 * Start the live view into the LCD window (X, Y) .. (X+W-1, Y+H-1), W x H =
 * the frame size.  Sets the window with the LCD driver, waits until the LCD
 * FIFO is empty, then lets the hardware send every frame the LCD can take.
 * Do not draw on the LCD until MBWB_CAM_liveStop().
 */
void MBWB_CAM_liveStart(u32 X, u32 Y);
/** Stop the live view (at once, between two pixels) and wait for the LCD
 *  FIFO to drain, so the LCD can be drawn on again. */
void MBWB_CAM_liveStop(void);
bool MBWB_CAM_liveIsOn(void);

/** LCD FIFO level at or below which a new frame may start (reset 256). */
void MBWB_CAM_setLcdThreshold(u32 Entries);

/* ---- capture ---- */

/** The camera feeds the CNN downscaler (true) or the ESP32 link does (false). */
void MBWB_CAM_setDownscalerOwner(bool Camera);

/**
 * Arm a capture of the next whole frame to the sinks
 * (MBWB_CAM_CAPTURE_FIFO_MASK | _DS_MASK | _LCD_MASK).  With LCD, the live
 * view stops after that frame, so the LCD keeps showing it.  Clears the
 * sticky status bits first.
 */
void MBWB_CAM_capture(u32 Sinks);
/** Cancel an armed capture that has not started. */
void MBWB_CAM_captureCancel(void);
/**
 * Wait for the armed capture to finish.  Returns XST_SUCCESS when it ended
 * cleanly; XST_FAILURE on a timeout or an error bit (SIZE_ERR, FIFO_OVF, or
 * LCD_OVF when the LCD was a sink).  *Status (if not NULL) = CAM_STATUS.
 */
int  MBWB_CAM_waitCapture(u32 TimeoutMs, u32 *Status);

/** Pixel FIFO: words (two pixels each) waiting, and a copy of up to MaxWords
 *  words (first pixel of each word in bits [15:0]).  Returns words copied. */
u32  MBWB_CAM_pixelLevel(void);
u32  MBWB_CAM_readPixels(u32 *Dst, u32 MaxWords);

/* ---- hardware JPEG encoder (wb_camera v1.1) ---- */

/**
 * The encoder turns whole 320x320 camera frames into the scan data of a
 * baseline JPEG (YCbCr 4:2:2, standard Huffman tables); software adds the
 * header from MBWB_CAM_jpegSetup() in front and FF D9 (EOI) behind.  Frames
 * queue up back to back in a 4 KB output FIFO: per frame, read words while
 * they come (MBWB_CAM_jpegRead) and MBWB_CAM_jpegPopLen() says where it ends.
 */
#define MBWB_CAM_JPEG_HEADER_BYTES  605U    /* SOI DQT x2 SOF0 DHT x4 SOS */
bool MBWB_CAM_jpegAvailable(void);              /* the bitstream has the encoder */
/** Quality 1-100 (libjpeg scaling of the Annex K tables): loads the
 *  encoder's tables and writes the matching header (MBWB_CAM_JPEG_HEADER_BYTES)
 *  to Header.  Call while the encoder is stopped. */
void MBWB_CAM_jpegSetup(u32 Quality, u8 *Header);
/** Encode every frame (Continuous) or just the next one; Stop: no new frames
 *  (one in progress finishes).  Reset drops everything, the FIFO included. */
void MBWB_CAM_jpegStart(bool Continuous);
void MBWB_CAM_jpegStop(void);
void MBWB_CAM_jpegReset(void);
u32  MBWB_CAM_jpegStatus(void);                 /* MBWB_CAM_JPG_STATUS_* */
u32  MBWB_CAM_jpegLevel(void);                  /* words waiting */
/** The next finished frame: MBWB_CAM_JPG_LEN_VALID_MASK set if there is one,
 *  _BAD_MASK if it must be dropped, _BYTES_MASK its scan bytes (its words:
 *  (bytes + 3) / 4, the last one padded). */
u32  MBWB_CAM_jpegPopLen(void);
/** Copies up to MaxWords waiting words; returns the count. */
u32  MBWB_CAM_jpegRead(u32 *Dst, u32 MaxWords);

/* ---- built-in test pattern (no camera needed) ---- */

/**
 * Feed the receiver from the built-in moving colour bars instead of the
 * pins.  PclkDiv: PCLK = 100 MHz / (2*(PclkDiv+1)) (3 = 12.5 MHz); HBlank:
 * PCLK cycles of horizontal blanking (760 gives 112 us lines at 12.5 MHz, just
 * slower than the LCD at 50 MHz); VBlank: blank lines per frame.
 */
void MBWB_CAM_testPattern(bool On, u32 PclkDiv, u32 HBlank, u32 VBlank);

/* -------------------------------------------------------------------------- */
/*  OV5640 sensor (MBWB_CAM_OV5640.c)                                          */
/* -------------------------------------------------------------------------- */

#define MBWB_CAM_OV5640_ID      0x5640U

/** Sensor crop ("zoom") levels: the side of the square sensor window that is
 *  scaled to 320x320 at a ratio the sensor's scaler handles cleanly: 1920
 *  (every other pixel, 3:1), 1280 (4:1), 640 (2:1), 320 (1:1; every pixel). */
#define MBWB_CAM_ZOOM_LEVELS    4U

typedef struct {
    u32  zoom;          /* 0 (widest, full sensor height) .. MBWB_CAM_ZOOM_LEVELS-1 */
    u32  pclk_div;      /* DVP PCLK = ~371 MHz / pclk_div (measured; register
                           0x3824, 1..31); 640 bytes must fit in one sensor row */
    u32  line_us;       /* output line period in us (LCD needs >= 51.2 at 100 MHz
                           SCLK, >= ~66 at 50 MHz); 640 bytes must fit at PCLK */
    bool flip;          /* vertical flip */
    bool mirror;        /* horizontal mirror */
    bool test_bars;     /* sensor colour bars instead of the image */
} MBWB_CAM_Ov5640Config;

/** Defaults: zoom 1, PCLK divider 14 (~26.5 MHz measured), 116 us lines, flip as on
 *  Waveshare's boards. */
void MBWB_CAM_ov5640Defaults(MBWB_CAM_Ov5640Config *Config);

/**
 * Power-up sequence (datasheet 2.7.1): XCLK on, PWDN low, RESETB low for
 * 5 ms, RESETB high, 20 ms before the first SCCB access.  The camera board's
 * RESETB also has its own RC reset.
 */
void MBWB_CAM_ov5640PowerUp(void);

/** Read the chip ID (0x300A/0x300B).  XST_SUCCESS if it is 0x5640. */
int  MBWB_CAM_ov5640ReadId(u16 *Id);

/**
 * Full setup: chip ID, software reset, the register tables (320x320 RGB565,
 * ~25 fps, auto exposure / white balance), the Config options, and start
 * streaming.  Also sets the peripheral's frame size to 320x320 and its
 * sampling options.  Returns XST_SUCCESS, or XST_FAILURE (no camera, or a
 * register write was not acknowledged).
 */
int  MBWB_CAM_ov5640Init(const MBWB_CAM_Ov5640Config *Config);

/** Zoom level (the sensor window).  The sensor goes into software standby
 *  for the change (~10 ms, it comes back streaming if it was), each register
 *  is read back and the set written again if one did not take (up to 3
 *  times).  XST_FAILURE: the registers still do not read back right, or the
 *  sensor did not acknowledge; set it up again then (MBWB_CAM_ov5640Init). */
int  MBWB_CAM_ov5640SetZoom(u32 Level);
/** Output line period in us (HTS per zoom level).  116 suits the LCD at
 *  50 MHz, 232 at 25 MHz.  HTS is at most 8191: longer rows slow the sensor
 *  clock (system divider 2..4); MBWB_CAM_ov5640MaxZoom() says how far the
 *  zoom can go for a line period (all levels at 116 and 232 us). */
int  MBWB_CAM_ov5640SetLineTime(u32 LineUs);
u32  MBWB_CAM_ov5640MaxZoom(u32 LineUs);
u32  MBWB_CAM_ov5640ZoomSide(u32 Level);    /* sensor pixels per side at Level */
int  MBWB_CAM_ov5640SetPclkDivider(u32 Div);
int  MBWB_CAM_ov5640SetFlipMirror(bool Flip, bool Mirror);
int  MBWB_CAM_ov5640ColorBars(bool On);
int  MBWB_CAM_ov5640Flash(bool On);         /* the board's two white LEDs */
int  MBWB_CAM_ov5640Stream(bool On);        /* 0x3008: wake / software standby (read back) */
/** The last register that did not take (after a failure): (reg << 16) |
 *  (value read << 8) | value wanted; bit 31 set = not acknowledged. */
u32  MBWB_CAM_ov5640LastBad(void);

/**
 * With the camera streaming: check that frames of 320 lines of 320 pixels
 * arrive; if not, try the other HREF polarity.  Returns XST_SUCCESS when the
 * frame size matches (the right polarity is left set).
 */
int  MBWB_CAM_detectPolarity(void);

#ifdef __cplusplus
}
#endif

#endif /* MBWB_CAM_H */
