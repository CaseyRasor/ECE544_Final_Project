# Camera mode plan (OV5640 on Pmod JA/JB)

Status (2026-12-09): **working on the board** in `final_application`
(Vitis app `camera_app` was its first version). Live view ~25 fps at 50 MHz
LCD SPI, continuous CNN, 4 zoom levels, and a hardware JPEG encoder
(`jpeg_enc.sv`, `wb_camera` v1.1) streaming to the website at ~26 fps. The
camera is soldered to a protoboard on Pmods JA/JB. Current switch map:
root README, "Switches and controls". Routed design: LUT 76%, BRAM 133/135,
DSP 230/240, WNS +0.129 ns (root README).

The text below is the 2026-12-03 design record. The sections below "What was
built" are the original plan; where the build differs, "What was built" wins.
The resource estimates in it predate the routed build.

## What was built (2026-12-03)

| Piece | Files | Verified by |
|---|---|---|
| Peripheral, Wishbone region 6 (`0x8006_0000`, ID "CAM5", polled, no IRQ) | `hdl/camera/wb_camera.sv`, `cam_dvp_rx.sv`, `cam_sccb.sv`, `cam_testpattern.sv`; ports in `wb_subsystem`, `wb_mux`, top level, XDC | `sim/camera/run_sim_camera.bat` (13 tests, OV5640 model), `sim/run_sim.bat` (system wiring) |
| LCD / ESP link hooks | `wb_lcd.sv` (external pixel port into the LCD FIFO), `wb_esp_spi.sv` (`CTRL.DS_OWN` hands the downscaler input to the camera) | the same two testbenches, plus the existing ESP SPI testbench |
| Driver | `MBWB_CAM.h/.c` (peripheral), `MBWB_CAM_OV5640.c` (init tables, zoom, line timing, flash LED, polarity detection); register map in `MBWB_HW.h` | `sim/camera/drv_test/run_drv_test.bat` (PC build against a register model) |
| App | `sw/apps/test_mbwb_camera_freertos.c`, Vitis component `camera_app/` | mb-gcc build with no warnings; `sim/camera/app_test/run_app_test.bat` (whole app on the PC, 3 scenarios) |

Out-of-context synthesis of `wb_camera` (xc7a100t, 100 MHz): **624 LUTs,
928 FFs, 1 BRAM36 (pixel FIFO), 0 DSP**, WNS +3.7 ns. The full design had
8 BRAM tiles free, so it should fit; the routed result is still to be seen.

Design choices that differ from the plan:

- **PWDN is never driven high.** The pin is driven low (camera on) so the
  board works whether R7 is fitted or not. RESET is driven by the FPGA.
- **XCLK 25 MHz** (100 MHz / 4, `CLKDIV`). OV5640 PLL: 0x3034=0x18,
  0x3035=0x21, 0x3036=98, 0x3037=0x13, 0x3108=0x01 → 102 MHz internal,
  51 MHz pixel clock; DVP PCLK = 102 MHz / 0x3824 (10 → 10.2 MHz).
- **Line time set through HTS** so one 320-pixel output line takes 116 us
  (LCD at 50 MHz needs ~109 us): 22-25 fps depending on zoom. With SW2 up
  (LCD at 25 MHz) lines are 232 us, ~12 fps, zoom limited to step 3.
- **Zoom** = the sensor square scaled to 320x320: 1936, 1536, 1216, 960,
  640 pixels (BTNL/BTNR), changed with a group hold so it is glitch-free.
- **Sync polarity is detected**, not assumed: the driver tries the
  combinations and keeps the one where the peripheral measures 320x320
  (`LASTSIZE`).
- **Built-in test pattern** (moving colour bars, same timing as a camera):
  used automatically if no OV5640 answers on SCCB, and by the testbenches.
- Capture goes to the LCD (frozen there) and the downscaler at once. The
  CPU frame-buffer copy through the pixel FIFO is available (`readPixels`)
  but the app does not need it: the LCD already shows the classified frame.

### Bring-up checklist (when the camera arrives)

1. **Ohm header pin 18 (PWDN) to pin 2 (GND)** before wiring. Either result
   is fine with this design; ~0 ohm means R7 is fitted.
2. Add `hdl/camera/cam_dvp_rx.sv`, `cam_sccb.sv`, `cam_testpattern.sv` and
   `wb_camera.sv` to the Vivado project; build; check timing and BRAM.
3. Without the camera: run `camera_app`, SW15 up. The console should say the
   camera did not answer and show the test bars live on the LCD; BTNC should
   classify a frame (the result will be meaningless). Try SW2 both ways: if
   the bars are speckled at 50 MHz, keep SW2 up (25 MHz).
4. Power off, wire per the table below, power on. The console prints the
   chip ID (0x5640) and the detected polarity. BTND prints PCLK (~10.2 MHz),
   frame and line times.
5. If the picture is upside down or mirrored, change `CAM_FLIP` /
   `CAM_MIRROR` at the top of the app. Wrong colours: byte order
   (`MBWB_CAM_CTRL_SWAP_MASK`) or register 0x4300.
6. Try photos of animals at different zoom steps; compare classes.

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

## Hardware: OV5640 board on JA + JB

Moved from JC + JD on 2026-12-04, when the LCD moved to JC and the ESP32 to JD.
Same Pmod pin numbers, so the wiring and colours below are unchanged.

### Board facts (confirmed from the Waveshare documentation, 2026-12-03)

From the Waveshare schematic (`OV5640-Camera-Board-Schematic_(1).pdf`), the
user manual and Waveshare's STM32 example code:

1. **I/O is 3.3 V.** DOVDD is tied to 3.3V; on-board LDOs (RT9166A) make
   2.8 V (AVDD) and 1.5 V (DVDD) from the 3.3V pin. Wire straight to the
   Pmods: no level shifting, no series resistors.
2. **No on-board oscillator. The FPGA must drive XCLK.** The STM32 examples
   feed it from MCO (16 MHz). OV5640 XVCLK range is 6-27 MHz (datasheet);
   use **25 MHz = 100 MHz / 4** from a register (not a clock net), or 24 MHz
   from the MMCM if needed. Register 0x3103 = 0x11 selects the clock from the pad.
3. **SIOC/SIOD have 4.7k pull-ups to 3.3 V on the board.** Use the FPGA
   pins open-drain (drive 0 or Z), no external resistors.
4. **RESET** (active low) has its own RC power-on reset (4.7k + 100 nF) and
   is also brought to the header. The FPGA may leave it as an input or drive
   it (used for a clean reset before init).
5. **PWDN** (active high) comes from the header. The schematic also shows a
   0R (R7) to GND, but Waveshare's code drives PWDN high at boot, so R7 must
   be unfitted. Drive it from the FPGA (high = off, low = on).
   *Check:* if PWDN measures 0 ohm to GND, R7 is fitted: then never drive it high.
6. **Data:** the header labels D0-D7 are sensor Y2-Y9 (the 8 MSBs of the
   10-bit bus). Y0/Y1 are not brought out.
7. **No autofocus** (fixed-focus 170 degree fisheye): skip the AF firmware.
8. Bonus: OV_STROBE drives two white LEDs through a MOSFET (flash), controlled
   over SCCB (0x3016/0x301C/0x3019). Could light the scene for a capture.
9. Waveshare's RGB565 init table (`ov5640cfg.h`, STM32 examples) and SCCB
   read/write sequence are the starting point for our setup table.

### Camera header (P1, 2x9, as on the schematic)

| Pin | Signal | Pin | Signal |
|---|---|---|---|
| 1 | 3.3V | 2 | GND |
| 3 | SIOC | 4 | SIOD |
| 5 | VSYNC | 6 | HREF |
| 7 | PCLK | 8 | XCLK |
| 9 | D7 (Y9) | 10 | D6 (Y8) |
| 11 | D5 (Y7) | 12 | D4 (Y6) |
| 13 | D3 (Y5) | 14 | D2 (Y4) |
| 15 | D1 (Y3) | 16 | D0 (Y2) |
| 17 | RESET | 18 | PWDN |

### Pin assignment (perf board, two adjacent Pmods)

Pmod row layout: top row pins 1-4, GND, 3.3V; bottom row pins 7-10, GND, 3.3V.
Camera data names are the board's silkscreen D0-D7.

| Pmod | FPGA pin | Camera | Pmod | FPGA pin | Camera |
|---|---|---|---|---|---|
| JA1 | C17 | D0 | JB1 | D14 | VSYNC |
| JA2 | D18 | D1 | JB2 | F16 | HREF |
| JA3 | E18 | D2 | JB3 | G16 | SIOC (SCL) |
| JA4 | G17 | D3 | JB4 | H14 | SIOD (SDA) |
| JA7 | D17 | D4 | JB7 | E16 | RESET |
| JA8 | E17 | D5 | JB8 | F13 | PWDN |
| JA9 | F18 | D6 | JB9 | G13 | XCLK |
| JA10 | G18 | D7 | JB10 | H16 | PCLK |

Suggested wire colours (Casey's six colours, one per signal group):
red 3.3V, black GND, white D0-D3 (JA top row), green D4-D7 (JA bottom row),
yellow VSYNC/HREF/XCLK/PCLK, blue SIOC/SIOD/RESET/PWDN. Join both Pmods'
VCC (pins 6/12) and GND (pins 5/11) on perf-board rails, then one short red
and one short black wire to the camera. Keep XCLK/PCLK shortest, with a
ground wire alongside if possible.

(Pins from the Nexys A7 master XDC, all bank 15, LVCMOS33.) Keep wires
short (< ~10 cm), especially PCLK, XCLK and data. Take 3.3 V and GND from
both Pmods (camera ~150-300 mA active).

### PCLK: oversample, don't clock from it

PCLK is oversampled, not used as a clock: the capture block samples PCLK
with the 100 MHz system clock, detects the rising edge, and latches D[9:2] then. Robust with PCLK <= ~12-15 MHz.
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
 (JA/JB)   (100 MHz    +--> LCD pixel FIFO --> ST7796S     (live view, no CPU)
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

- Board voltage and pinout: confirmed (see Board facts); only the PWDN
  0R (R7) needs a quick ohmmeter check.
- LCD at 50 MHz may not be stable on this module; fall back to ~33 MHz
  (not available with the current divider: 100/(2*(DIV+1)) gives 50, 25,
  16.7 MHz) or accept ~15-20 fps.
- Camera colour/exposure vs the photo-trained CNN: expect an accuracy drop
  until tuned.
- Routing pressure: do step 2 before adding the camera.
