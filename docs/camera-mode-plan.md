# Camera mode plan (OV5640 on Pmod JC/JD)

Status: **plan only, 2026-12-03.** No camera code or HDL exists yet. The camera
(Waveshare OV5640 Camera Board (B), fisheye lens, 2x9 header) arrives in a
few days. Written from a design discussion; everything marked *assumed* must
be checked against the real board before wiring or powering it.

The point of the project is what the FPGA can do, so the camera connects to
the FPGA (not to the ESP32, which stays a Wi-Fi module only).

## What camera mode should do

1. A switch (suggest **SW15**; SW0-SW8 are the speed-demo modes) selects
   **Wi-Fi mode** (today's behavior: web uploads, raw16/raw24/JPEG) or
   **camera mode**. In camera mode the app answers ESP32 IMAGE requests with
   an error/busy reply instead of receiving.
2. **Live view:** the center 320x320 of the camera streams to the LCD image
   area so you can aim.
3. **Capture** (suggest **BTNC**): the next full frame goes to the CNN
   (downscaler -> CNN, the raw-RGB565 path) and, at the same time, to the
   frame buffer, so the picture on screen is exactly the one classified.
4. **Result screen:** the existing layout (image, "Classified as ..." bar,
   scores, timings). No expected label, so the verdict shows "-".
5. **Back to live view** after ~5 s, or at once with another button
   (suggest **BTNU**).

## Feasibility summary

Fits the current system. Nothing in the CNN or downscaler changes: the
camera is set to deliver exactly the stream they already take (320x320
RGB565, raster order, high byte first), the same bytes as a raw 16-bit upload.

| Piece | LUTs | BRAM | DSP |
|---|---|---|---|
| Capture block (PCLK oversampling, byte pairing, frame start/end, frame-on-request gating) | 300-600 | 0 | 0 |
| Clock/rate FIFO (LUT RAM) | ~100 | 0 | 0 |
| Input mux in front of `esp_downscale` (ESP32 / JPEG / camera) | ~50 | 0 | 0 |
| Camera -> LCD pixel path (live view without the CPU) | 100-200 | 0 | 0 |
| SCCB (I2C-like) setup bus: small master, or MicroBlaze bit-bang | 0-200 | 0 | 0 |
| **Total** | **~0.5-1.2k** | **0** | **0** |

The ~250 OV5640 register writes (setup table) live in MicroBlaze software
(DDR2), not in FPGA resources.

## Do this first: free up the FPGA

The 2026-12-03 build (with the JPEG decoder) is at **94% LUTs, 127/135 BRAM,
230/240 DSP**, and routing struggled (WNS got worse over the router passes).
Per-module, from the placed checkpoint:

| Block | LUTs | BRAM tiles | DSP |
|---|---|---|---|
| CNN (MobileNet, `wb_cnn_cdc`) | 27,746 | 102 | 193 |
| **AXI SmartConnect** (`microblaze_0_axi_periph`) | **15,551** | 0 | 0 |
| JPEG decoder (`jpeg_rx` in `wb_esp_spi`) | 6,716 | 7 | 31 |
| DDR2 controller (MIG) | 3,884 | 0 | 0 |
| MicroBlaze | 2,054 | 6 | 3 |
| Everything else | ~3,800 | ~11 | 3 |

1. **Replace the SmartConnect** with classic AXI Interconnect(s): one in
   shared-access (area) mode for the MicroBlaze data port -> AXI-Lite
   peripherals (timers, UART, INTC, quad SPI, MDM, axlite2wbsp), one for the
   I/D cache ports -> MIG (with the clock conversion to the MIG's ~81 MHz UI
   clock). Expected saving ~10-13k LUTs and ~12k FFs. Keep all addresses the
   same, so software is unchanged; a new XSA / platform update is needed.
   JPEG receive is unaffected (the hardware moves the data); raw receive is
   expected to stay the same or improve (fewer register stages per bus read);
   measure with the app's "FIFO read" timing.
2. **Delete `axi_gpio_0`** (and its `GPIO_0` / `GPIO2_0` ports and address
   segment): its outputs are unconnected at the top level and no software
   uses it. Small saving (~65 LUTs + one SmartConnect port).
3. Keep: JPEG decoder, timers (FreeRTOS tick / BSP sleep), quad SPI (flash
   boot), MDM (debug).

Block RAM (8 tiles free) and DSPs (10 free) stay tight; the camera design
uses neither (no frame buffer in BRAM, no multipliers).

## Hardware: OV5640 board on JC + JD

### Check on the board before wiring (*assumed* values)

The Waveshare wiki blocks automated fetches, so these are not confirmed:

1. **Header labels** (18 pins). Expected: 3.3V, GND, SIOC, SIOD, VSYNC,
   HREF, PCLK, XCLK, D2-D9 (or D0-D7), RESET, PWDN.
2. **Supply and I/O level:** expected 3.3 V in with on-board regulators and
   3.3 V-compatible I/O. If its I/O supply (DOVDD) is 2.8 V or 1.8 V, the
   FPGA-driven lines (XCLK, RESET, PWDN, SIOC/SIOD) need series resistors or
   a level shifter. Camera -> FPGA lines are fine at 2.8 V (LVCMOS33 VIH = 2.0 V).
3. **On-board oscillator** (e.g. 24 MHz)? If yes, XCLK is not driven and one
   pin is spare.
4. **Autofocus?** The AF variant needs a ~4 KB firmware download over SCCB;
   not needed for a fixed-focus fisheye.
5. Current: ~150-300 mA active. Take 3.3 V and GND from **both** Pmods.

### Draft pin assignment (perf board, two adjacent Pmods)

Pmod row layout: top row pins 1-4, GND, 3.3V; bottom row pins 7-10, GND, 3.3V.

| Pmod | FPGA pin | Camera | Pmod | FPGA pin | Camera |
|---|---|---|---|---|---|
| JC1 | K1 | D2 | JD1 | H4 | VSYNC |
| JC2 | F6 | D3 | JD2 | H1 | HREF |
| JC3 | J2 | D4 | JD3 | G1 | SIOC (SCL) |
| JC4 | G6 | D5 | JD4 | G3 | SIOD (SDA) |
| JC7 | E7 | D6 | JD7 | H2 | RESET |
| JC8 | J3 | D7 | JD8 | G4 | PWDN |
| JC9 | J4 | D8 | JD9 | G2 | XCLK (if needed) |
| JC10 | E6 | D9 | JD10 | F3 | PCLK |

(Pins from the Nexys A7 master XDC, all bank 35, LVCMOS33.) Keep wires
short (< ~10 cm), especially PCLK and data. SIOC/SIOD need pull-ups (check
whether the board has them; otherwise use the FPGA's PULLUP or ~4.7k).

### PCLK: oversample, don't clock from it

No JC/JD pin can bring a single-ended clock onto the clock network (JD10/F3
is MRCC, but the N side of the pair; single-ended clocks must use the P side).
So the capture block samples PCLK with the 100 MHz system clock, detects the
rising edge, and latches D[9:2] then. Robust with PCLK <= ~12-15 MHz.
OV5640 data changes on PCLK's falling edge and is stable at the rising edge;
the 2-3 cycle synchronizer delay (20-30 ns) is well inside that window.

## Camera configuration (OV5640, over SCCB, from the MicroBlaze)

- SCCB device address 0x78 (write) / 0x79 (read), **16-bit register
  addresses** (unlike the OV7670). Use a known-good init table (Linux
  `ov5640.c`, ESP32 `esp32-camera` driver, or OmniVision's application note)
  as the base.
- Output format **RGB565** (register 0x4300 and the format mux 0x501F),
  byte order chosen so the first byte of each pixel is the high byte (match
  `esp_downscale` / raw16). Verify with a test pattern (0x503D).
- **Windowing + ISP scaling:** pick a square window from the sensor center
  (0x3800-0x3807) and an output size of **320x320** (0x3808-0x380B). This
  is the digital zoom: cropping the center also removes the worst fisheye
  distortion and makes the animal fill more of the frame. Tune on the board.
- **Timing:** total line time (HTS, 0x380C/0x380D) and PCLK so that one
  320-pixel line takes slightly more than the LCD needs (~105 us per line at
  50 MHz LCD SPI, see below); ~28-30 fps. PCLK ~6-12 MHz.
- Do **not** use the camera's JPEG mode: it is most likely 4:2:2 (our
  decoder takes 4:2:0 / 4:4:4 / gray only) with variable length and padding,
  and gains nothing since raw RGB565 goes straight into the hardware.
- Auto exposure / white balance on; colour tuning will matter for CNN
  accuracy (the CNN was trained on photos).

## Data paths

```
                       +--> esp_downscale --> CNN input   (capture frame only)
camera --> capture --> |
 (JC/JD)   (100 MHz    +--> LCD pixel FIFO --> ST7796S     (live view, no CPU)
           oversample) |
                       +--> pixel FIFO --> CPU (RXPIX32) --> frame buffer (DDR2)
                                                          (capture frame: still image)
```

- **The camera cannot be paused** (unlike the ESP32, which waits on RX_FREE).
  The downscaler path is fine (accepts a byte per clock). For anything the
  CPU reads, use **frame-on-request**: hardware forwards a frame only when
  the app has asked for one, starting at the next VSYNC, and drops frames
  otherwise, so the app never gets a partial frame. Camera line timing must
  be slower than the slowest consumer of that frame.
- **Capture:** one requested frame goes to the downscaler (CNN) and to the
  pixel FIFO; the CPU copies it to the frame buffer. If the CPU copy is too
  slow for the camera's line rate, slow the camera for the capture frame or
  copy only after the CNN path is done (re-request the next frame for the
  still image; the scene barely changes in 33 ms).
- Reuse from the JPEG work: pixel FIFO + `RXPIX32` read path, `cnn_result()`
  in `sw/apps/test_mbwb_esp_image_freertos.c`, the result screen.

## Live view frame rate

The ST7796S panel refreshes at 60 Hz internally, but new frames are limited
by the SPI write rate. 320x320 RGB565 = 1.64 Mbit per frame:

| LCD SPI clock | per 320x320 frame | max fps |
|---|---|---|
| 25 MHz (today, `LCD_CLKDIV` = 1) | 65.5 ms | ~15 |
| **50 MHz (`LCD_CLKDIV` = 0, supported by `lcd_spi_engine`)** | **32.8 ms** | **~30** |
| 60 fps would need ~100 MHz SPI | 16.4 ms | not realistic |

- Test 50 MHz first by setting `LCD_CLKDIV` to 0 in the app (the datasheet
  rates SPI writes far lower; most modules run faster with short wires).
  Speckles or wrong colours = too fast.
- The CPU cannot feed 30 fps (one bus write per pixel + one read per pixel
  pair, tens of clocks each: ~15-20 fps max). Hence the **hardware camera ->
  LCD path**: the CPU sets the 320x320 window once per frame, pixels go from
  the capture block into the LCD controller's pixel FIFO as `T_PIXEL`
  entries. At 50 MHz the LCD takes a line in ~102 us; set the camera's line
  time to ~105 us so the LCD FIFO never overflows. Expected ~28-30 fps.
- Option: RGB444 (12-bit) panel mode = 25% fewer bits (~40 fps) with
  visible banding; probably not worth it.
- No TE (tearing effect) line is wired, so fast motion may tear in the live
  view; cosmetic only, the captured still is unaffected.

## Software (MicroBlaze app)

- Camera init: power-up sequence (PWDN low, RESET release, delays), SCCB
  writes of the init table, read back the chip ID (0x300A/0x300B = 0x5640).
- Main loop: mode switch check; camera mode state machine
  LIVE -> (BTNC) CAPTURE -> CLASSIFY -> RESULT -> (5 s or BTNU) LIVE.
- LIVE: set LCD window, enable the camera -> LCD path, keep the side panels
  (top band: "CAMERA", bottom band: "press C to capture").
- CAPTURE: request one frame to downscaler + pixel FIFO, start the CNN when
  the downscaler count reaches 12288 (as now), copy the still, show the
  result with `cnn_result()`.
- Console/LCD timings: frame capture time, CNN time, live-view fps.

## Order of work

1. Get the current JPEG build working on the board (in progress 2026-12-03).
2. SmartConnect -> AXI Interconnect swap + remove `axi_gpio_0`; rebuild,
   check timing, measure raw receive speed before/after.
3. Before the camera arrives: write the capture block and the camera -> LCD
   path, and simulate them against a behavioral OV5640 timing model
   (VSYNC/HREF/PCLK, RGB565 test pattern) in `sim/`.
4. Camera arrives: confirm header labels / voltage / oscillator, build the
   perf-board adapter per the pin table, power it, read the chip ID over SCCB.
5. Bring-up order: test pattern -> live view (CPU path first, then the
   hardware LCD path at 25 then 50 MHz) -> capture -> CNN -> result screen ->
   mode switching and timeouts.
6. Tune framing (digital zoom), exposure and colour for CNN accuracy; test
   with printed animal photos first.

## Risks / open questions

- Board voltage and pinout (see the checklist above).
- LCD at 50 MHz may not be stable on this module; fall back to ~33 MHz
  (not available with the current divider: 100/(2*(DIV+1)) gives 50, 25,
  16.7 MHz) or accept ~15-20 fps.
- Camera colour/exposure vs the photo-trained CNN: expect an accuracy drop
  until tuned.
- Routing pressure: do step 2 before adding the camera.
