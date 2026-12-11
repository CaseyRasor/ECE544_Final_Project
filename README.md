# ECE544 Final Project — FPGA + ESP32 Image Classifier

A MicroBlaze system on a **Nexys A7-100T** with custom Wishbone peripherals:

- an **ST7796S SPI LCD**;
- an **SPI link to an ESP32-S3** (ESP32 is the SPI master), which acts as a Wi-Fi co-processor.
  The earlier UART version of the link is kept in `hdl/esp32_uart/` for reuse;
- a **MobileNetV1-0.25 CNN accelerator** (int8, 128×128 RGB input, classes bird / cat / dog / horse),
  from the `Verilog-MobileNet` submodule;
- a **hardware JPEG decoder** (`hdl/jpeg/`, in the SPI link) for uploads and browser video;
- an **OV5640 camera** (`hdl/camera/`, Pmods JA/JB) with live view straight to the LCD, continuous
  classification, and a **hardware JPEG encoder** that streams the camera to a website.

**What the demo does** (one MicroBlaze program, `final_application`, also in the QSPI flash):

- **Wi-Fi photos** (SW15 down): a web page, served by the ESP32 or by the Cloudflare relay, crops a photo to 320×320 and sends it as **JPEG** (compressed in the browser), RGB565 or RGB888. The ESP32 forwards it over **quad SPI at 20 MHz**. The FPGA decodes JPEG in hardware, checks the CRC-32 and downscales 320×320 → 128×128 straight into the CNN as the bytes arrive. The MicroBlaze draws the picture and the result on the LCD.
- **Browser video** (SW15 down): the phone or laptop camera streams JPEG frames to the FPGA through the relay, classified frame by frame and played out smoothly on the LCD: **~18.5 fps**.
- **Camera mode** (SW15 up): the OV5640 feeds the LCD with no CPU per pixel (**~25 fps** at 50 MHz LCD SPI), the CNN classifies every frame, BTNC freezes a shot, BTNL/BTNR zoom. The FPGA JPEG-encodes the frames and the ESP32 relays them to anyone watching the website (**~26 fps**, up to 20 viewers). Viewers can set the stream's JPEG quality with a slider (default 70%), and the FPGA reloads its encoder tables to match. When the upload falls behind, the ESP32 drops the oldest waiting frame, so viewers see recent video. The website draws the same bands as the LCD. The viewer count shows on the 7-segment display.
- **Hardware vs software switches:** software CNN (SW0), single-line SPI (SW1), software JPEG decoder (SW2), caches off (SW3), raw camera stream that the ESP32 compresses (SW5). See *Switches* below.
- **Standalone boot from the QSPI flash:** a bootloader in local BRAM copies the app from flash to DDR2. See [docs/flash-boot.md](docs/flash-boot.md).

**Hardware facts**

- **Program memory is the board's 128 MB DDR2** (MIG, `0x8800_0000`) with 8 KB I/D caches. The 32 KB local BRAM holds only the vectors, or the flash bootloader.
- **128×128 CNN** (MobileNetV1-0.25, seed 7) on a 16-lane × 8-pixel core (128 MACs in DSP48s) with its own 150 MHz clock behind `wb_cnn_cdc`: 116,974 cycles = **0.78 ms** per inference (same count in RTL simulation and on the board; the eight-lane core took 11.2 ms). The same network in C on the MicroBlaze takes **3,145 ms** (measured on the board 2026-12-09, identical scores).
- **Current bitstream** (2026-12-06 22:05, with the `jpeg_enc.sv` FIFO-overflow fix; the copy in `ddr2_final_platform/hw` and `mbc_wb_nexys4DDR.xsa` is identical): timing met, **WNS +0.129 ns**, WHS +0.016 ns. The worst path is inside the CNN core on its 150 MHz clock. The build before it (first one with the encoder) had WNS +0.001 ns.

| Resource (xc7a100t) | Used | Available | % |
|---|---|---|---|
| Slice LUTs | 48,222 | 63,400 | 76.1 |
| … as distributed RAM / SRL | 1,686 | 19,000 | 8.9 |
| Slice registers | 41,589 | 126,800 | 32.8 |
| Occupied slices | 15,052 | 15,850 | 95.0 |
| Block RAM tiles | 133 (127 RAMB36 + 12 RAMB18) | 135 | 98.5 |
| DSP48E1 | 230 | 240 | 95.8 |
| Bonded IOB | 143 | 210 | 68.1 |
| BUFGCTRL / MMCM / PLL | 9 / 2 / 1 | 32 / 6 / 6 | |

  Estimated on-chip power 3.25 W. BRAM, DSPs and slices are nearly full: a new block that needs any of them has to come from somewhere else.

```
 phone / laptop ──HTTPS──► Cloudflare relay ──WebSocket──┐
 phone / laptop ──Wi-Fi (HTTP, local page)──────────────► ESP32-S3 ──quad SPI (Pmod JD)──► wb_esp_spi ┐ JPEG decode, CRC-32,
                                                                                                      │ 320→128 downscale
 OV5640 ──DVP (Pmods JA/JB)──► wb_camera ──► LCD FIFO (live view), downscaler, JPEG encoder ──────────┤ into wb_cnn
 MicroBlaze ──AXI-Lite──► axlite2wbsp bridge ──► wb_mux ──Wishbone───────────────────────────────────┤
     │                                                                                                ├─► wb_boardio / wb_sevenseg
     │                                                                                                ├─► wb_lcd ──SPI (Pmod JC)──► ST7796S LCD
     │                                                                                                └─► wb_cnn (MobileNet, IRQ → INTC 6)
     ├──AXI──► MIG ──► DDR2 (program memory, frame buffers)
     └──AXI──► AXI Quad SPI ──► QSPI flash (bitstream + app for standalone boot)
```

### Earlier 64×64 build measurements (one 320×320 RGB565 image, old demo app, all switches down)

| Stage | Time | Notes |
|---|---|---|
| Receive (ESP32 → FPGA) | **24.6 ms** | Quad SPI at 20 MHz, ~67 Mbit/s. The limit is now the MicroBlaze copying pixels out of the FIFO (~23 ms). Single-line: 84.9 ms. Before quad and the hardware CRC/downscale: 96.9 ms |
| CNN | **2.8 ms** | 420,695 cycles at 150 MHz (8-lane core). The 4-lane core took 14.3 ms |
| Classified in | **28.1 ms** | receive 25.2 + start 0.1 + CNN 2.8 ms |
| Image on the LCD | 67 ms | Drawn from the frame buffer while the CNN runs (25 MHz LCD SPI) |
| Result on screen | ~180 ms | After the image is drawn, the console report and the result text (~60 ms) |

The Wi-Fi upload from the browser to the ESP32 comes before these FPGA timings. The uploader page and ESP32 serial log report it separately. The same CNN in software on an ESP32-S3 took 14.9 ms against these 2.8 ms (64x64 model). For the 128x128 model, the ESP32-S3 takes 32.3 ms on both cores, against 0.78 ms for the current 16×8 FPGA core (measured on the board; 11.2 ms for the old 8-lane core, simulated); see `PlatformIO/ESP32-standalone-cnn`.

## Repository layout

| Path | Contents |
|---|---|
| `hdl/` | RTL. Top level is `mbc_wb_nexys4DDR.sv`. |
| `hdl/wishbone/` | `wb_subsystem` (instantiates every peripheral), `wb_mux` (8-region address decoder; holds each request until ACK and drives the bridge STALL), `wb_err` |
| `hdl/lcd/` | `wb_lcd` registers, `lcd_spi_engine` (custom SPI, not Xilinx IP), `lcd_fifo` (BRAM FIFO, also used by both ESP32 peripherals) |
| `hdl/esp32_spi/` | **In the build.** `wb_esp_spi` v2.2 (SPI slave, 4 KB RX / 1 KB TX FIFOs, 8-byte header protocol, mailbox, ATTN, IRQ, quad writes, hardware CRC-32, RGB565 pixel-pair reads, JPEG mode), `esp_spi_slave` (mode-0 byte engine, single-line and quad receive) and `esp_downscale` (320×320 → 128×128 area filter streamed to the CNN input using distributed RAM). The protocol is documented at the top of `wb_esp_spi.sv`. |
| `hdl/jpeg/` | Hardware JPEG decoder: `jpeg_rx` (front end), `jpeg_raster` (16-row strips → row-order RGB565) and `core_jpeg/` (ultraembedded `core_jpeg`, Apache-2.0, with the local changes listed in its `README.md`). Baseline, YCbCr 4:2:0, no restart markers. |
| `hdl/camera/` | **Camera.** `wb_camera` v1.1 (Wishbone region 6: registers, capture/live-view control, 4 KB pixel FIFO), `cam_dvp_rx` (oversamples PCLK/VSYNC/HREF/D[7:0] at 100 MHz, pairs bytes into RGB565), `cam_sccb` (SCCB master, 16-bit register addresses, open-drain), `cam_testpattern` (moving colour bars that stand in for a camera), `jpeg_enc` + generated `jpeg_enc_tables` (baseline JPEG encoder for the website stream, regs 0x80–0x94; `sim/jpeg_enc/jpeg_enc_model.py` is its bit-exact model and table generator). The register map is in `MBWB_HW.h` (`MBWB_CAM_*`). |
| `hdl/esp32_uart/` | **Not in the build** (kept for reuse). `wb_esp` (UART with 4 KB RX / 1 KB TX FIFOs, RTS/CTS, IRQ), `esp_uart_rx`, `esp_uart_tx` |
| `Verilog-MobileNet/` | **Git submodule** (teammate's CNN). `rtl/` (`wb_cnn`, `cnn_core`, `cnn_ram`, `cnn_weights`, `generated/` weight ROM, qparams and bias tables), plus `docs/` (`rtl-implementation.md` describes the 8-lane engine), training code and the model bundle |
| `hdl/boardio/`, `hdl/sevenseg/`, `hdl/cdc/` | Board switches, buttons, LEDs; seven-segment display; reset synchronizer |
| `hdl/vga/` | Legacy VGA peripheral the LCD replaced. **Not in the Vivado project.** |
| `constraints/` | `mbc_wb_nexys4DDR_lcd.xdc`, the only constraints file (pinout below) |
| `final_project.xpr` | Vivado project. It references `hdl/`, `constraints/` and the CNN RTL in place. |
| `final_project.srcs/` | Block design `mbc_wb_embsys.bd` (MicroBlaze, INTC, timers, UART Lite, AXI→WB bridge, MIG for DDR2, AXI Quad SPI for the flash, two AXI Interconnects: `periph_ic` and `mem_ic`) and the IP `.xci` files |
| `mbc_wb_nexys4DDR.xsa` | Exported hardware, bitstream included. Build the Vitis platform from this. |
| `sw/mbc_wb_drivers/` | C drivers: `MBWB_HW.h` (address map, register bits), `MBWB_LCD`, `MBWB_ESPSPI` (SPI link), `MBWB_CNN.h` (header-only), `MBWB_ESP` (UART link), `MBWB_BIO`, `MBWB_SSEG`, `MBWB_CAM` (camera peripheral) with `MBWB_CAM_OV5640.c` (OV5640 setup, zoom, frame timing) |
| `sw/apps/` | Test applications (see *MicroBlaze software* below), `cnn_test_images.h` (CNN reference fixtures), and the software CNN: `sw_cnn.c/.h` (plain C99, bit-exact with the hardware) and the generated `sw_cnn_model.c/.h` |
| `scripts/` | `make_cnn_test_images.py` (regenerates `cnn_test_images.h`, no TensorFlow needed); `make_esp_images.py` (photos → 320×320 RGB565 for the ESP32); `make_flash_app_image.py` and `make_flash_mcs.tcl` (QSPI flash image for standalone boot, see [docs/flash-boot.md](docs/flash-boot.md)); `gen_sw_cnn_model.py` (regenerates `sw_cnn_model.c/.h`) and `check_sw_cnn.py` (compiles `sw_cnn.c` on the PC and checks it bit-exact); `swap_smartconnect.tcl` (the block-design interconnect swap, already applied) |
| `animal pics/` | Source photos for the ESP32 test images (file name starts with the class, e.g. `cat 2.jpg`) |
| `sw/tools/make_lcd_font.py` | Generates `MBWB_LCD_font.c` |
| `sim/` | xsim testbenches. `run_sim.bat` runs the full Wishbone system (including the CNN); `cnn_cdc/run_sim_cnn_cdc.bat` runs the CNN through its clock crossing; `esp32_spi/run_sim_esp_spi.bat` runs `wb_esp_spi` with an ESP32 SPI-master model; `esp32_uart/run_sim_esp.bat` runs `wb_esp`. |
| `PlatformIO/ESP32-image-uploader/` | **Git submodule** for the Arduino and Svelte Wi-Fi uploader. It sends 320×320 JPEG, RGB565 or RGB888 over SPI and supports both the Feather ESP32 V2 (default) and ESP32-S3 N16R8. |
| `PlatformIO/ESP32-standalone-cnn/` | **Software comparison**: the same int8 CNN (`model.tflite`) on an ESP32-S3 alone, with TensorFlow Lite Micro and ESP-NN on both cores (plain ESP-IDF), plus an ESP-DL build for comparison. Serves the uploader's web page, classifies each upload and prints receive / downscale / CNN times. Boot self-test checks the 5 reference images against the TFLite/FPGA scores. See its `README.md`. |
| `PlatformIO/ESP32_bridge/` | ESP32-S3 firmware (ESP-IDF): bridges the USB serial console (UART0) to the FPGA over SPI2 and sends the embedded test images. `src/fpga_link.{h,c}` is the SPI-master link driver; `images/` holds the generated `images.bin`, `esp_images.h` and PNG previews; `legacy_uart/main_uart.c` is the old UART firmware (not built). |
| `docs/` | [`architecture.md`](docs/architecture.md) (L0/L1 diagrams), project proposal, session logs, [`flash-boot.md`](docs/flash-boot.md) (standalone boot from the QSPI flash) and [`camera-mode-plan.md`](docs/camera-mode-plan.md) (OV5640 camera mode: design, wiring, bring-up) |
| `ddr2_final_platform/`, `final_application/`, `flash_boot/` | The Vitis platform (from the `.xsa`; its `hw/` holds the current bitstream) and the two Vitis components still in use: `final_application` builds `sw/apps/final_app/` (8 FreeRTOS tasks, see its `README.md`), `flash_boot` the QSPI bootloader. The older components (`ddr2_test`, `software_CNN`, `camera_app`, …) were removed on 2026-12-06; their sources are still in `sw/apps/`. |
| `scripts/board_test/` | Board testbench: `board_test.py` drives `final_application` over its UART console (`@sw`, `@btn`, `@state`) and the cloud relay (`relay.mjs`), 27 tests; `load_app.tcl` loads bitstream + ELF over JTAG. |
| `camera_datasheets/` | Waveshare OV5640 Camera Board (B) schematic, manual and example code (local only, not in git: 21 MB of vendor files) |
| `flash/` | Generated by `scripts/make_flash_mcs.tcl`: bitstream with the bootloader, app image, `.mcs` files. Not source. |

## Hardware

### Address map
The bridge occupies **0x8000_0000 – 0x8007_FFFF**. Each region is 64 KB, selected by `addr[18:16]`.

| Region | Base | Peripheral | IRQ (INTC input) |
|---|---|---|---|
| 0 | 0x8000_0000 | Board I/O | `wb_irq0` → 2 |
| 1 | 0x8001_0000 | Seven-segment | — |
| 2 | 0x8002_0000 | Error slave (reads `0xDEADBEEF`) | — |
| 3 | 0x8003_0000 | LCD | `wb_irq1` → 3 |
| 4 | 0x8004_0000 | ESP32 SPI link (`ESPI` ID; the UART version reads `ES32`) | `wb_irq2` → 5 |
| 5 | 0x8005_0000 | MobileNet CNN (ID `0x434E4E34`, "CNN4") | `wb_irq3` → 6 |
| 6 | 0x8006_0000 | OV5640 camera (ID `0x43414D35`, "CAM5"), polled | — |
| 7 | 0x8007_0000 | Free (error slave) | — |

Other INTC inputs: 0 and 1 are the AXI timers, 4 is the UART Lite. Inputs 2–5 are rising-edge triggered; input 6 (CNN) is **level-high** (`C_KIND_OF_INTR = 0xFFFFFFBC`).

The FreeRTOS BSP's timer library owns counter 0 of both AXI timers: **timer 0 is the sleep timer and timer 1 is the FreeRTOS tick** (`bsp/include/xtimer_config.h`). Don't reprogram either. Counter 1 of timer 0 is free; the image app uses it as a 100 MHz stopwatch.

AXI peripherals in the block design:

| Base | Peripheral |
|---|---|
| 0x0000_0000 | Local BRAM, 32 KB (vectors; the flash bootloader runs here) |
| 0x4060_0000 | UART Lite (USB-UART, 115200 baud) |
| 0x4120_0000 | Interrupt controller |
| 0x4140_0000 | MDM (debug) |
| 0x41C0_0000 / 0x41C1_0000 | AXI timer 0 / 1 |
| 0x44A0_0000 | AXI Quad SPI (QSPI configuration flash, see [docs/flash-boot.md](docs/flash-boot.md)) |
| 0x8800_0000 | DDR2, 128 MB (program memory, cached) |

**BRAM:** 133 of 135 tiles in the current build (see the utilization table above). Most of it is the CNN weight ROM and activation buffers; program memory moved to DDR2.

**Why the apps must run from DDR2:** the chip's 135 BRAM tiles hold at most 540 KB as 32-bit memory, and MicroBlaze local memory must be a power of two (512 KB max, 128 tiles). The apps are larger than that:

| App | Code + constants | Zeroed RAM | Total |
|---|---|---|---|
| `ddr2_test` (hardware CNN) | 73 KB | 335 KB | 408 KB |
| `software_CNN` | 559 KB | 515 KB | 1,075 KB |
| `camera_app` | 574 KB | 515 KB | 1,090 KB |
| `final_application` (current build) | 367 KB | 2,118 KB | 2,485 KB |

The largest pieces are the 5 self-test images (240 KB), the software CNN's weights and tables (230 KB), the 320×320 frame buffer (200 KB) and the software CNN's activation buffers (128 KB). Even a software-only build trimmed to the minimum (no test images, no frame buffer) is about 500 KB, which would take all 128 tiles of a 512 KB local memory and leave too few for the peripherals' FIFOs. The hardware-CNN app alone would fit in 256 KB without the frame buffer, but 64 tiles plus the CNN's 102 is more than 135.

To add a peripheral:
1. Add a slave port to `wb_mux.sv`. Its header has the steps.
2. Instantiate the peripheral in `wb_subsystem.sv`.
3. Add its base address to `MBWB_HW.h`.

Register maps for every peripheral are in `sw/mbc_wb_drivers/include/MBWB_HW.h`, except the CNN's, which are in `MBWB_CNN.h`.

### Wiring
Since 2026-12-04 the LCD and the ESP32 are on the right-hand Pmods (JC and JD) and the camera on the left-hand ones (JA and JB). Every signal kept its Pmod pin number. The LCD uses a 2x5 connector over Pmod JC pins 2–4 / 8–10 plus VCC/GND. The ESP32 link uses JD pins 1–4 / 8–10 (quad SPI) plus GND.

| LCD pin | Pmod JC | | ESP32-S3 | Pmod JD | FPGA signal |
|---|---|---|---|---|---|
| CS | JC4 | | GPIO10 (FSPICS0) | JD4 | `ESP_CS_N` |
| RST | JC10 | | GPIO11 (FSPID, MOSI) | JD10 | `ESP_MOSI` |
| RS (D/C) | JC3 | | GPIO12 (FSPICLK) | JD3 | `ESP_SCLK` |
| SDI (MOSI) | JC9 | | GPIO13 (FSPIQ, MISO) | JD9 | `ESP_MISO` |
| SCK | JC2 | | GPIO9 (FSPIHD) | JD2 | `ESP_IO3` (quad) |
| | | | GPIO14 (FSPIWP) | JD8 | `ESP_IO2` (quad) |
| | | | (optional input) | JD1 | `ESP_ATTN` |
| LED | JC8 | | GND | JD5 / JD11 | GND |
| VCC / GND | JC VCC / GND | | | | |

The LCD's MISO pin is not connected. GPIO9–14 are the ESP32-S3's SPI2 IO_MUX pins (fastest path): if any SPI pin is elsewhere, ESP-IDF routes the whole port through the GPIO matrix, whose input delay eats into the 20 MHz MISO timing. SPI mode 0, MSB first, 20 MHz (receiver handles up to 25 MHz; the bridge still uses 10 MHz).

**Quad writes (wb_esp_spi v2.0):** image data can go out on four lines (MOSI, MISO, IO2, IO3) at 2 clocks per byte, 4× the single-line rate (10 MB/s at 20 MHz). Command byte `0x81` on MOSI, then the payload, no header; the FPGA releases MISO for the transaction. Status polls, replies and the mailbox stay single-line, full duplex. The FPGA offers quad with user-status bit `0x0010` (SW6 down). ATTN moved from JB2 to JB1 for this; the uploader does not use it.

**Camera (OV5640 board, 2x9 header) on Pmods JA and JB**, 3.3 V and GND from both Pmods. **Before wiring, measure header pin 18 (PWDN) to GND**: if it reads ~0 Ω, resistor R7 is fitted, which is fine (the FPGA never drives PWDN high), but note it.

| Camera | Pmod | FPGA | | Camera | Pmod | FPGA |
|---|---|---|---|---|---|---|
| D0 | JA1 | C17 | | VSYNC | JB1 | D14 |
| D1 | JA2 | D18 | | HREF | JB2 | F16 |
| D2 | JA3 | E18 | | SIOC | JB3 | G16 |
| D3 | JA4 | G17 | | SIOD | JB4 | H14 |
| D4 | JA7 | D17 | | RESET | JB7 | E16 |
| D5 | JA8 | E17 | | PWDN | JB8 | F13 |
| D6 | JA9 | F18 | | XCLK (25 MHz out) | JB9 | G13 |
| D7 | JA10 | G18 | | PCLK | JB10 | H16 |

Keep the wires short (< 10 cm). SIOC/SIOD are open-drain (the board has the pull-ups).

The UART link used the ESP32 Pmod's pins (then JB): JB3 `ESP_RTS_N` ↔ GPIO4, JB9 `ESP_CTS_N` ↔ GPIO5, JB4 `ESP_TXD` ↔ GPIO6, JB10 `ESP_RXD` ↔ GPIO7.

> **Do not connect Pmod VCC to the ESP32.** It is powered from its own USB cable. Only GND is shared.

## Building

**Tools:** Vivado / Vitis 2026.1, VS Code with the PlatformIO extension, Python 3 with Pillow and NumPy (for the scripts), and Node.js 22.12+ (only for building the Wi-Fi uploader's web page).

Clone with both submodules using `git clone --recurse-submodules ...`. In an existing checkout, run `git submodule update --init --recursive`.

### 1. FPGA (Vivado)
> **Prerequisite:** the block design uses the mbc_wb custom IP (`axlite2wbsp`). Vivado looks for it in the IP repository path configured in the project. If the block design reports missing IP, point *Settings → IP → Repository* at your copy of the mbc_wb `ip_repo`. Board files: Nexys A7-100T **1.3**.

1. Open `final_project.xpr`.
2. Select `mbc_wb_embsys.bd` and run *Generate Output Products*.
   The CNN runs on `clk_wiz_0`'s fourth output (`clk_out4`, 150 MHz). That output and `hdl/wishbone/wb_cnn_cdc.sv` must be in the project; see *CNN clock* below.
3. Run *Generate Bitstream*, then *File → Export → Export Hardware* with the bitstream included.

A batch build copies the project source files to a clean directory and writes
`mbc_wb_nexys4DDR_128.bit`, `mbc_wb_nexys4DDR_128.xsa` and reports to the
chosen output directory. Use the 128×128 handoff for the current firmware.

```text
vivado -mode batch -source scripts/build_fpga.tcl -tclargs /path/to/ip_repo build/fpga128/impl /path/to/board_repo
```

Omit the last argument if Vivado already has the board files. On Windows,
use a workspace path without spaces for Vivado's child runs.

The demo runs `final_application` on the bitstream in
`ddr2_final_platform/hw/sdt/`. To load it over JTAG without the Vitis GUI:
`xsdb scripts/board_test/load_app.tcl` (bitstream + `final_application/build/final_application.elf`).
At start-up the serial console (115200 baud) should list
`JPEG        hardware decoder present` and the camera (`OV5640 (chip ID 0x5640)`).

#### CNN clock (150 MHz)
`clk_wiz_0` is instantiated in `hdl/mbc_wb_nexys4DDR.sv`, not in the block design, so no block-design change is needed:
1. In *Sources → IP Sources*, double-click `clk_wiz_0`. On *Output Clocks*, enable `clk_out4` at **150.000 MHz** and leave `clk_out1`–`clk_out3` at 100, 200 and 50 MHz. The wizard may choose a different VCO frequency; the outputs stay exact.
2. Click *OK* and regenerate the IP's output products.
3. Add `hdl/wishbone/wb_cnn_cdc.sv` to the design sources (it runs `wb_cnn` on that clock and does all the clock crossings).

The XDC limits the paths between the 100 MHz bus clock (`CLKOUT0`) and the CNN clock (`CLKOUT3`) with `set_max_delay -datapath_only`. If the wizard maps `clk_out4` to a different MMCM output, change those two lines.

### 2. MicroBlaze software (Vitis)
Platforms and applications aren't in the repo; create them from the sources:

1. Open this folder (or any folder) as a Vitis workspace.
2. Create a platform from `mbc_wb_nexys4DDR_128.xsa` on `microblaze_0` with a **FreeRTOS** domain for the CNN and image apps and a **standalone** domain for the others and for the flash bootloader. A platform can hold both domains at once.
3. Create an *Empty Application* on that platform. In its `src/UserConfig.cmake`, add:
   - include directories: `sw/mbc_wb_drivers/include` and `sw/apps`
   - sources: everything in `sw/mbc_wb_drivers/source/` plus **one** app from `sw/apps/`

   Vitis links applications into DDR2 by default, which is what the apps expect. The default stack and heap sizes are enough. Use `-O2`: the image app's receive time depends on it (about 640 ms → 290 ms).
4. Build, program the FPGA, and run. Output appears on the Nexys A7's USB-UART at 115200 baud.

> **Caches:** with program memory in DDR2, the MicroBlaze caches stay off until software enables them. The two FreeRTOS apps do (`caches_enable()`); the standalone test apps don't, so they work but run about 50× slower. Copy `caches_enable()` into any app where speed matters.
>
> **After changing MicroBlaze options** (barrel shifter, multiplier, divider, caches): delete the application's `build/` folder before rebuilding. `CMakeCache.txt` otherwise keeps the old CPU flags.

| App | OS | What it does |
|---|---|---|
| `final_app/` | FreeRTOS | **The demo** (Vitis app `final_application`, also in the QSPI flash): Wi-Fi photos, browser video, camera mode, website camera stream, software CNN / JPEG switches. 14 files, one FreeRTOS task per peripheral or job (BoardIo, Cnn, Console, Watchdog, Link, Camera, Stream, Display), with the board I/O, ESP32 mailbox and CNN interrupts. [`final_app/README.md`](sw/apps/final_app/README.md) describes the tasks, interrupts, mutexes and files. Also uses `sw_cnn.c`, `sw_cnn_model.c`, `sw_jpeg.c` and all the drivers (see `final_application/src/UserConfig.cmake`). See *Switches and controls* below. |
| `test_mbwb_esp_image_freertos.c` | FreeRTOS | Earlier main demo (Vitis app `ddr2_test`, removed). Receives images from the Wi-Fi uploader (hardware JPEG, RGB565 or RGB888) or the bridge firmware (`/img all`, RGB565), buffers them in DDR2 (or streams them onto the LCD), classifies them with the CNN, and shows the class, PASS/FAIL against the expected class, the scores and the end-to-end time. Holds each result for 3 s (`IMAGE_HOLD_MS`). The console prints a receive / CNN timing breakdown; the seven-segment display shows the CNN and receive times. Switches 0–8 turn individual speed-ups off for the demo (see *Demo switches*). The console also prints how the ESP32 paced the image (`link: N SPI transactions, kbit/s`). |
| `test_mbwb_esp_image_swcnn_freertos.c` | FreeRTOS | **Software CNN comparison** (Vitis app `software_CNN`). The main demo plus **SW0**, which picks the hardware CNN or the software CNN (`sw_cnn.c`). The other switches move up one. Sources: this file, `sw_cnn.c`, `sw_cnn_model.c` and the drivers. Build at `-O2` on the DDR2 platform. See *Software CNN switch*. |
| `test_mbwb_camera_freertos.c` | FreeRTOS | **Camera mode** (Vitis app `camera_app`). The software-CNN app plus **SW15**, which picks Wi-Fi images or the OV5640 camera. See *Camera mode* below. Sources: this file, `sw_cnn.c`, `sw_cnn_model.c` and all the drivers including `MBWB_CAM.c` and `MBWB_CAM_OV5640.c`. Needs a bitstream with `wb_camera`. |
| `test_mbwb_cnn_freertos.c` | FreeRTOS | CNN self-test: ID, weight-ROM CRC, the 5 images from `cnn_test_images.h` in polling and interrupt mode against the TFLite reference scores. Shows each image and its result on the LCD. Expects the 8-lane core (420,695 cycles, ROM CRC `0xd4492aeb`). |
| `flash_bootloader.c` | standalone | Not a test: the QSPI flash bootloader (Vitis app `flash_boot`, linked into local BRAM with `flash_bootloader_lscript.ld`). See [docs/flash-boot.md](docs/flash-boot.md). |
| `test_mbwb_espspi_lcd.c` | standalone | Link echo and bulk test, with each message drawn on the LCD |
| `test_mbwb_espspi.c` | standalone | Self-test of the link from the MicroBlaze side, then link mode: echoes lines and answers the bulk test (mailbox `0x01LLLLLL`) with a CRC-32 |
| `test_mbwb_lcd.c` | standalone | LCD driver test |
| `test_mbwb_esp.c` | standalone | UART-link app; needs a bitstream built from `hdl/esp32_uart/` |

Each app's protocol and screen layout are described in the comment at the top of the file.

### 3. ESP32-S3 firmware (PlatformIO)
There are two ESP32 projects, and you flash one or the other. Both use the same wiring and the same SPI protocol, and both work with the same FPGA app.

| Project | Framework | Use it for |
|---|---|---|
| `PlatformIO/ESP32-image-uploader` | Arduino 2.0.17 as an ESP-IDF 4.4.7 component (`env:esp32s3_idf`) + Svelte web app + Cloudflare relay | **The demo**: photos and video from a browser, camera stream to the website (section 3b) |
| `PlatformIO/ESP32_bridge` | ESP-IDF | Hardware tests from a serial console: embedded test images, echo, bulk/CRC, clock changes (section 3a) |

#### 3a. Serial-console bridge (`ESP32_bridge`)
The board is an ESP32-S3 **N16R8**: 16 MB flash and 8 MB octal PSRAM. The project sets the flash size, PSRAM and partition table in `platformio.ini`, `sdkconfig.freenove_esp32_s3_wroom`, `sdkconfig.defaults` and `partitions.csv`: a 4 MB app and about 12 MB of free `images` data. Keep those files' CRLF line endings.

1. Open `PlatformIO/ESP32_bridge` itself as the VS Code folder (PlatformIO only finds the project at the top level).
2. Plug the board in using its **COM/UART** USB port (CH343 chip), not the native "USB" port.
3. Set `upload_port` / `monitor_port` in `platformio.ini` if PlatformIO chooses the wrong COM port. It can pick the Nexys A7 by mistake.
4. Click **Upload**, then **Monitor**. Wait for `[link] FPGA ready`, then type a line and press Enter: it's sent to the FPGA, and the FPGA's reply is printed.

Console commands:

| Command | What it does |
|---|---|
| `/img all`, `/img <n>` | Send all the embedded test images, or one, with the IMAGE protocol (needs `test_mbwb_esp_image_freertos.c`). Prints the transfer time, the CRC check and the FPGA's `CLASS` result. |
| `/imgs` | List the embedded images and their expected classes |
| `/imgbulk <n>` | Send image n as a bulk transfer (works with the standalone link apps) |
| `/status` | FPGA header and link counters |
| `/bulk [bytes]` | Throughput test (default: one 320×320 RGB565 image), checked with CRC-32 |
| `/mbox <hex>` | Send a raw mailbox word |
| `/clk <kHz>` | Change SCLK (100–20000) |

**IMAGE protocol** (shared by both ESP32 projects):
1. The ESP32 sends mailbox `0x02IILLDD`, where II is the image index, LL is the expected class (0 bird, 1 cat, 2 dog, 3 horse) and DD is the pixel depth: `0` or `16` (decimal) for RGB565, `24` for RGB888. The bridge always sends `0x02IILL00`.
2. The FPGA sets user status bit `0x0004` when it's ready. It always sets bit `0x0008` as well, to advertise RGB888 support.
3. The ESP32 writes 204,800 bytes of RGB565 (high byte first) or 307,200 bytes of RGB888 (R, G, B), row-major.
4. The FPGA replies `IMAGE <i> <bytes> bytes crc32=<hex>`, then `CLASS <i> <class> <ms> ms PASS|FAIL`.

The FPGA side is described at the top of `sw/apps/test_mbwb_esp_image_freertos.c`, the bridge side at the top of `src/main.c`. The bridge's SPI pins and clock (10 MHz) are at the top of `src/fpga_link.h`.

**Changing the test images:**
1. Put JPEG / PNG / WebP / AVIF photos in `animal pics/`, each named after its class (e.g. `dog 3.webp`).
2. Run `py -3 -I scripts/make_esp_images.py` from the repo root. It writes `images.bin`, `esp_images.h` and preview PNGs to `PlatformIO/ESP32_bridge/images/`. The `_128.png` previews contain the RGB input to the CNN.
3. Rebuild and upload the firmware. About 18 images fit in the app partition.

#### Switches and controls (`final_app/`)
All switches down is the fastest version. Up = the slow version, or the option on. Every other speed-up (frame buffer, word FIFO reads, hardware CRC and downscale, hardware camera → LCD path) is always on. JPEG vs raw upload is the browser's *JPEG compression* box.

| Switch | Up |
|---|---|
| SW0 | Software CNN on the MicroBlaze instead of the accelerator (photos; in camera mode the BTNC shot). Bit-exact; the console prints both scores and the speedup |
| SW1 | Single-line SPI from the ESP32 instead of quad (Wi-Fi mode) |
| SW2 | Software JPEG decoder (`sw_jpeg.c`) instead of the hardware one, for JPEG photos (the CNN input is then downscaled in software too) |
| SW3 | MicroBlaze caches off (both modes; very slow) |
| SW4 | Camera mode: "what the CNN sees": the 128×128 CNN input enlarged, with the four scores as bars |
| SW5 | Camera mode: website stream as raw frames that the ESP32 compresses, instead of JPEGs from the FPGA's encoder |
| SW13 | LCD SPI 25 MHz instead of 50 (camera ~13 fps instead of ~25) |
| SW14 | Camera mode: no website stream (RGB LEDs off; down = anyone may watch, green, red while watched) |
| SW15 | Camera mode instead of Wi-Fi photos and browser video |

| Control (camera mode) | Action |
|---|---|
| (none) | Live view at ~25 fps, classified continuously; the bottom band shows the class, or "No animal detected" |
| BTNC | Freeze: the next whole frame stays on the LCD and goes to the CNN; the full result appears as for a photo |
| BTNU | Back to live view (also after 5 s) |
| BTNL / BTNR | Zoom out / in: 1920, 1280, 640, 320 sensor pixels scaled to 320×320 (only the 1:1, 2:1 and 4:1 ISP ratios look clean) |
| BTND | Camera measurements on the console |

7-segment display in camera mode: left = live-view fps, right = website viewers (`0FF` with SW14 up, `--` if the ESP32 firmware doesn't report it). LEDs 0–5, 13, 14 show the switches, LED15 camera mode. Without a camera the peripheral's colour bars stand in for it. Video is refused in camera mode, so the ESP32 tells the browser at once.

The console also takes board-test commands (`@sw`, `@btn`, `@state`, `@tasks`; see `final_app/console_task.c`), which `scripts/board_test/board_test.py` uses.

#### Earlier apps' switches (`test_mbwb_esp_image_freertos.c`)
These are the switches of the earlier apps, kept for reference. All switches down is the fastest version. Each switch up turns one speed-up off again, so its effect shows in the next image's timing (console breakdown and seven-segment display). The switches are read at the start of each image; LEDs 0–8 show them.

| Switch | Down (fast) | Up (slow) |
|---|---|---|
| SW0 | Frame buffer in DDR2; image drawn while the CNN runs | Each row drawn on the LCD as it arrives |
| SW1 | LCD SPI at 25 MHz | 12.5 MHz (driver default) |
| SW2 | RX FIFO read as 32-bit words, pixels built in the same pass | Byte by byte, separate pixel pass |
| SW3 | CRC-32 four bytes per step | One byte per step |
| SW4 | Expand RGB565 channels with lookup tables during software downscale | Expand RGB565 channels with bit shifts |
| SW5 | Caches on | I- and D-cache off (very slow: the code runs from DDR2) |
| SW6 | Quad SPI offered to the ESP32 (needs the IO2/IO3 wires and quad uploader firmware) | Single-line SPI |
| SW7 | CRC-32 in hardware, pixels read as ready-made RGB565 pairs | CRC-32 in software (SW3 picks the version) |
| SW8 | Downscale in hardware, written straight into the CNN | Downscale in software (SW4 picks the version), CNN loaded row by row |

#### Software CNN switch (`test_mbwb_esp_image_swcnn_freertos.c`, Vitis app `software_CNN`; same as SW0 in `final_application`)
**SW0** chooses the CNN. SW1–SW9 are the demo switches above, each moved up one (SW1 is the frame-buffer switch, ..., SW9 the hardware downscale).

| SW0 | CNN |
|---|---|
| Down | Hardware accelerator, as in the main demo |
| Up | Software: the same int8 network in plain C on the MicroBlaze (`sw_cnn.c`), bit-exact with the hardware |

In software mode the receive path is unchanged. The CPU reads the 128×128 input back from the CNN's image RAM (exactly what the accelerator classifies) and runs the software CNN on it. The LCD, the seven-segment display and the `CLASS` reply show the software class and time. The hardware CNN still runs, so the console can print:
- both sets of scores, and whether they are identical;
- both times and the speedup;
- a profile by layer type.

At start-up the app runs the 5 built-in test images through the software CNN before it accepts uploads, so the first upload waits until that finishes.

> **Vitis:** create the component on `ddr2_final_platform`. If a component is deleted and recreated under the same name, Vitis may keep retargeting it to the old platform until Vitis is restarted. Check that the build's `Compiler Flags` start with `-mxl-barrel-shift`.

#### Camera mode (`test_mbwb_camera_freertos.c`, Vitis app `camera_app`, earlier version)
The first camera app, as written before the camera arrived; `final_application` supersedes it (above: 4 zoom levels, LCD clock on SW13). **SW15 up** switches to the camera; down is the software-CNN app exactly as above (SW0 still picks the CNN in both modes).

| Control | Camera mode |
|---|---|
| (none) | Live view: the centre of the sensor, scaled to 320×320, feeds the same double-buffered LCD display code as browser video |
| BTNC | Capture: the next whole frame goes to the LCD (frozen there) and to the downscaler at the same time, so the CNN classifies exactly the picture on screen. The result appears as for Wi-Fi images, with no expected class |
| BTNU | Back to live view (also automatic after 5 s) |
| BTNL / BTNR | Zoom out / in (5 steps: a 1936 to 640 sensor-pixel square scaled to 320×320) |
| BTND | Camera measurements on the console (PCLK, frame and line times, LCD frames sent / cut / skipped) |
| SW2 | LCD SPI clock: down 50 MHz, up 25 MHz (zoom up to step 3) if the LCD module misbehaves at 50 MHz |

Without a camera (no SCCB answer) the peripheral's built-in colour bars stand in for it, so live view, capture and the CNN path can be tried. Wi-Fi uploads are refused in camera mode (`IMAGE error camera mode`). Bring-up steps are in [docs/camera-mode-plan.md](docs/camera-mode-plan.md).

#### 3b. Wi-Fi uploader (`ESP32-image-uploader`)
The LittleFS website lets you crop a photo to 320×320, select an expected animal, and send baseline 4:2:0 JPEG (quality 95 by default), RGB565 or RGB888. The ESP32 forwards the payload over SPI. The page and serial log report HTTP receive, SPI delivery and total timing. The FPGA decodes JPEG in hardware and prepares the CNN input and LCD frame in one pass.

Initialize the [ESP32 image uploader](https://github.com/jvandag/ESP32-image-uploader) submodule from the project root with `git submodule update --init -- PlatformIO/ESP32-image-uploader`. Build its web assets into `data/` before uploading LittleFS.

**Demo firmware: `env:esp32s3_idf`.** It is the same Arduino-ESP32 2.0.17 code built as an ESP-IDF 4.4.7 component, so `sdkconfig.defaults` sets the lwIP TCP window and send buffer to **32 KB** (the prebuilt SDK's 5,760 bytes held cloud video to ~125 KB/s). Keep the send buffer at 32 KB: at 16 KB each camera frame waited ~200 ms for a delayed ACK and the stream fell to ~5 fps. Its Serial log is on the S3's **native USB port (COM13 here)**, and esptool 4.8.1 resets the board into download mode over that port, so flashing needs no BOOT/RESET buttons:

```powershell
& "$env:USERPROFILE\.platformio\penv\Scripts\pio.exe" run -e esp32s3_idf -t upload --upload-port COM13
```

The cloud relay (Cloudflare Worker in the submodule's `cloud/`, deployed from its `prod` branch) carries photos and browser video to the FPGA and the FPGA camera stream to viewers (`/api/watch`, up to 20). Set its URL, device token and root CA in `include/secrets.h`; see the submodule README.

The older prebuilt-SDK environment is **`esp32s3_n16r8`** (kept as the fallback): 16 MB flash, octal PSRAM, `partitions_16MB.csv`, and the same pins as the bridge (CS 10, MOSI 11, SCLK 12, MISO 13), plus the quad data lines IO2 = GPIO14 and IO3 = GPIO21 (GPIO9 preferred, see `platformio.ini`). The image payload goes out double-buffered (the next 4 KB chunk is copied from PSRAM while the current one is on the wire), as quad writes when the FPGA offers them (SW6 down), otherwise single-line; the serial monitor prints `[spi] <bytes> in <ms> (<Mbit/s>), quad|single-line, <writes>, <polls>` per image. The default environment is the teammate's Feather ESP32 V2, so select the S3 environment explicitly:
- **VS Code:** open `PlatformIO/ESP32-image-uploader` as the folder, then choose `env:esp32s3_n16r8` in the status-bar environment picker, or use the `esp32s3_n16r8` tasks in the PlatformIO sidebar.
- **Command line:** `pio run -e esp32s3_n16r8 ...`

Flash both the **firmware** and the **website** (filesystem image):

```powershell
# From PlatformIO/ESP32-image-uploader; requires Node.js 22.12+
cd web; npm.cmd ci; npm.cmd run build; cd ..        # builds the page into data/
$pio = "$env:USERPROFILE\.platformio\penv\Scripts\pio.exe"
& $pio run -e esp32s3_n16r8 -t upload   --upload-port COM5   # firmware
& $pio run -e esp32s3_n16r8 -t uploadfs --upload-port COM5   # website
```

Or run the project's deploy script, which does all of the above, through Git Bash. Plain `bash` in PowerShell may start WSL instead:

```powershell
& "C:\Program Files\Git\bin\bash.exe" scripts/deploy-esp32.sh --environment esp32s3_n16r8 --port COM5
```

Close any serial monitor on the port before uploading. After a firmware-only change, *Upload* is enough; after a web change, rebuild the page and *Upload Filesystem Image*.

**Using it:**
1. Open the serial monitor (115200 baud).
2. Without `include/secrets.h`, the ESP32 first tries the network in `secrets.example.h` for 15 s, then starts its own access point. Join Wi-Fi **ESP32-Animal-Uploader** (password `animal320`) and open **http://192.168.4.1**.
3. To use an existing network instead, copy `include/secrets.example.h` to `include/secrets.h` (Git-ignored), set the SSID and password, and re-upload the firmware. The monitor then prints the IP to open, or use `http://animal-uploader.local`.

Details of the web app, protocol and tests are in `PlatformIO/ESP32-image-uploader/README.md`.

### 4. Standalone boot from the QSPI flash
The board can run the classifier at power-on without a PC. The FPGA loads its
bitstream from the on-board QSPI flash. A small bootloader in local BRAM
(`sw/apps/flash_bootloader.c`, standalone domain) then copies the FreeRTOS app
from flash into DDR2 and starts it. The flash controller is an AXI Quad SPI in
the block design at `0x44A0_0000`.

In short:
1. Build the bitstream and export the `.xsa`.
2. Add a standalone domain to the Vitis platform and build the `flash_boot` app.
3. Run `source scripts/make_flash_mcs.tcl` in Vivado.
4. Program `flash/flash_full.mcs` into the `s25fl128s` configuration memory.
5. Set JP1 to QSPI.

After an app-only change, program `flash/flash_app_only.mcs` instead.
JTAG development is unchanged. `make_flash_mcs.tcl` packs `final_application` by default.
The flash was last written on 2026-12-10 (the 12-09 bitstream + `final_application` as
the 8-task `final_app/`) and verified.

**Full instructions, updating and troubleshooting: [docs/flash-boot.md](docs/flash-boot.md).**

### Simulation
Run `sim\run_sim.bat` (full Wishbone subsystem with the CNN, using the fast weight-ROM model), `sim\cnn_cdc\run_sim_cnn_cdc.bat`, `sim\esp32_spi\run_sim_esp_spi.bat` or `sim\esp32_uart\run_sim_esp.bat` (`wb_esp`, 14 tests). `run_sim_cnn_cdc.bat` runs the CNN behind `wb_cnn_cdc` with a 100 MHz bus clock and an unrelated 150 MHz CNN clock: ROM readback, one frame over Wishbone, one through the image stream in back-to-back pairs, every tensor byte checked against TFLite. `run_sim_esp_spi.bat` runs two testbenches:
- `tb_wb_esp_spi`: 18 tests (test 18: JPEG mode, with file bytes already in the RX FIFO when it starts), including an SCLK sweep from 10 to 24 MHz, quad writes at 10/20/24 MHz with a check that the FPGA and the ESP32 never drive IO1 at the same time, the hardware CRC, `ESP_RXPIX32` and `ESP_RXPIX888` (including a full RGB888 row), and the downscaler's CNN words for one block row of RGB565 and RGB888.
- `tb_esp_downscale`: whole 320×320 images (random, white, black; both depths), bit-exact against a model of the MicroBlaze downscale.

`run_sim.bat` also checks the camera's wiring inside `wb_subsystem` (ID, live view into the LCD, capture into the downscaler). The camera has its own tests:
- `sim\camera\run_sim_camera.bat`: `tb_wb_camera`, 13 tests against a behavioural OV5640 (`ov5640_model.sv`: SCCB registers, DVP timing with both sync polarities): reset values, XCLK, SCCB, frame measurements, pixel-FIFO capture, the test pattern pixel by pixel, sync polarities and byte swap, short-line size error, a full 320×320 frame into the pixel FIFO and the downscaler (every CNN word checked), live view, capture while live (the LCD freezes on the classified frame), a camera faster than the LCD, and CPU LCD writes after live view.
- `sim\camera\drv_test\run_drv_test.bat`: compiles `MBWB_CAM.c` and `MBWB_CAM_OV5640.c` on the PC against a register model and checks the init sequence, zoom/timing maths and frame rates.
- `sim\camera\app_test\run_app_test.bat`: compiles the whole camera app on the PC against a model of every peripheral and runs three scenarios (camera, no camera, no peripheral).

These need the Vitis MinGW gcc (`C:\AMDDesignTools\2026.1\Vitis\tps\mingw\10.0.0\win64.o\nt\bin`).

The JPEG encoder: `sim/jpeg_enc/` (`tb_jpeg_enc.sv` against `jpeg_enc_model.py`, bit-exact, including `+stall_clks=N`, which forces an output-FIFO overflow and checks that the next frame is exact). On the board, `py -3 scripts/board_test/board_test.py` runs the whole-system testbench against `final_application` (last full run 27/27; `--load` loads it over JTAG first).

The JPEG decoder has its own runner: `python sim/jpeg/run_jpeg_sim.py` simulates `core_jpeg` on the test JPEGs in `sim/jpeg/images/` and compares every pixel with the Python reference decoder (`--raster` runs `jpeg_rx` instead).

The CNN's own testbench (`Verilog-MobileNet/sim/run.ps1`) loads every second frame through the new hardware stream port and checks it bit-exact against TFLite. Each runs xsim in batch mode and ends with `TEST PASSED`. If Vivado isn't installed in `C:\AMDDesignTools\2026.1`, edit `VIVADO_BIN` at the top of each `.bat` file first.

## Open items
- **Leaked Wi-Fi credentials** were scrubbed from `lcd_speedup` (2026-12-09, see the session log), but GitHub still serves the old commits by hash until GitHub Support purges them. Never commit `secrets.h`: the root `.gitignore` now ignores `secrets.*` everywhere.
- **Website → FPGA video tops out at ~18.5 fps:** the FPGA receives a frame, then classifies and acknowledges it, one at a time. Overlapping the CNN with the next frame's SPI receive (or sending the receipt before the CNN) would raise it.
- **Relay link drops about once per board-test run** with no `[cloud] disconnected` log (suspect the outbox-overflow / receipt path in `CloudCamera.cpp`). Frames left after a dead session keep the ESP32 "in use" until they drain. A heap assert (`multi_heap_free ... head != NULL`) was seen once during a disconnect; temporary heap/TLS-wait logging is still in the firmware.
- **JPEG accuracy:** compare classes and scores at quality 95 and at low quality against raw uploads of the same photos.
- **Flash boot on a cold power-on:** earlier, a power cycle left a blank screen until PROG. Retest with the 2026-12-03 bootloader fix. See *Troubleshooting* in [docs/flash-boot.md](docs/flash-boot.md).
- **No room to grow:** BRAM 98.5%, DSP 95.8%, slices 95%; timing slack +0.129 ns on the CNN clock.
- **CNN accuracy on real photos:** the model was trained on CIFAR-style data; retraining on real high-resolution photos with the FPGA's box downscale needs no hardware change.
- **ESP32 quad pin IO3 is on GPIO21, not GPIO9** (works at 20 MHz, but the SPI bus goes through the GPIO matrix). Moving the wire to GPIO9 and setting `-DFPGA_PIN_IO3=9` restores IO_MUX.
- **ATTN is on JD1**, unused by the uploader; the `ESP32_bridge` firmware polls instead.
