# ECE544 Final Project — FPGA + ESP32 Image Classifier

A MicroBlaze system on a **Nexys A7-100T** with custom Wishbone peripherals:

- an **ST7796S SPI LCD**;
- an **SPI link to an ESP32-S3** (ESP32 is the SPI master), which acts as a Wi-Fi co-processor.
  The earlier UART version of the link is kept in `hdl/esp32_uart/` for reuse;
- a **MobileNetV1-0.25 CNN accelerator** (int8, 64×64 RGB input; classes bird / cat / dog / horse),
  from the `Verilog-MobileNet` submodule.

**End goal:** the ESP32 receives animal images over Wi-Fi and sends them to the FPGA. A CNN on the FPGA classifies each image, and the result goes back to the ESP32 and is shown on the LCD.

**Current state (`integration` branch):**
- **End-to-end image test works on hardware.** The ESP32 sends 320×320 RGB565 test images over SPI. The FPGA streams each image row by row onto the LCD (no frame buffer), downscales it on the fly to 64×64 for the CNN, classifies it, and shows "Classified as X in Y ms" with PASS/FAIL. The time is measured from "ready for the image" to the CNN's done interrupt.
- The CNN alone passes its board self-test (ID, weight-ROM CRC, 5 reference images in polling and interrupt mode). Inference takes 17,938,797 cycles (179.4 ms at 100 MHz) for every image.
- LCD, SPI link (10 MHz SCLK), text echo and bulk/CRC tests all work on hardware.
- Wi-Fi image input on the ESP32 is still to do. The test images are currently embedded in the ESP32 firmware.

```
 PC serial monitor ──USB──► ESP32-S3 ──SPI2 (Pmod JB)──► wb_esp_spi ┐
                                                                    │ Wishbone
 MicroBlaze ──AXI-Lite──► axlite2wbsp bridge ──► wb_mux ────────────┼─► wb_boardio / wb_sevenseg
                                                                    ├─► wb_lcd ──SPI (Pmod JA)──► ST7796S LCD
                                                                    └─► wb_cnn (MobileNet, IRQ → INTC 6)
```

## Repository layout

| Path | Contents |
|---|---|
| `hdl/` | RTL. Top level is `mbc_wb_nexys4DDR.sv`. |
| `hdl/wishbone/` | `wb_subsystem` (instantiates every peripheral), `wb_mux` (8-region address decoder; holds each request until ACK and drives the bridge STALL), `wb_err` |
| `hdl/lcd/` | `wb_lcd` registers, `lcd_spi_engine` (custom SPI, not Xilinx IP), `lcd_fifo` (BRAM FIFO, also used by both ESP32 peripherals) |
| `hdl/esp32_spi/` | **In the build.** `wb_esp_spi` (SPI slave, 4 KB RX / 1 KB TX FIFOs, 8-byte header protocol, mailbox, ATTN line, IRQ) and `esp_spi_slave` (mode-0 byte engine). The protocol is documented at the top of `wb_esp_spi.sv`. |
| `hdl/esp32_uart/` | **Not in the build** (kept for reuse). `wb_esp` (UART with 4 KB RX / 1 KB TX FIFOs, RTS/CTS, IRQ), `esp_uart_rx`, `esp_uart_tx` |
| `Verilog-MobileNet/` | **Git submodule** (teammate's CNN). `rtl/` (`wb_cnn`, `cnn_core`, `cnn_ram`, `cnn_weights`, `generated/` weight ROM), plus `docs/`, training code and the model bundle |
| `hdl/boardio/`, `hdl/sevenseg/`, `hdl/cdc/` | Board switches, buttons, LEDs; seven-segment display; reset synchronizer |
| `hdl/vga/` | Legacy VGA peripheral the LCD replaced. **Not in the Vivado project.** |
| `constraints/` | `mbc_wb_nexys4DDR_lcd.xdc`, the only constraints file (pinout below) |
| `final_project.xpr` | Vivado project. It references `hdl/`, `constraints/` and the CNN RTL in place. |
| `final_project.srcs/` | Block design `mbc_wb_embsys.bd` (MicroBlaze, INTC, timers, UART Lite, AXI→WB bridge) and the IP `.xci` files |
| `mbc_wb_nexys4DDR.xsa` | Exported hardware, bitstream included. Build the Vitis platform from this. |
| `sw/mbc_wb_drivers/` | C drivers: `MBWB_HW.h` (address map, register bits), `MBWB_LCD`, `MBWB_ESPSPI` (SPI link), `MBWB_CNN.h` (header-only), `MBWB_ESP` (UART link), `MBWB_BIO`, `MBWB_SSEG` |
| `sw/apps/` | Test applications (see *MicroBlaze software* below) and `cnn_test_images.h` (CNN reference fixtures) |
| `scripts/` | `make_cnn_test_images.py` (regenerates `cnn_test_images.h`, no TensorFlow needed); `make_esp_images.py` (photos → 320×320 RGB565 for the ESP32) |
| `animal pics/` | Source photos for the ESP32 test images (file name starts with the class, e.g. `cat 2.jpg`) |
| `sw/tools/make_lcd_font.py` | Generates `MBWB_LCD_font.c` |
| `sim/` | xsim testbenches. `run_sim.bat` runs the full Wishbone system (including the CNN); `esp32_spi/run_sim_esp_spi.bat` runs `wb_esp_spi` with an ESP32 SPI-master model; `esp32_uart/run_sim_esp.bat` runs `wb_esp`. |
| `PlatformIO/ESP32_bridge/` | ESP32-S3 firmware (ESP-IDF): bridges the USB serial console (UART0) to the FPGA over SPI2 and sends the embedded test images. `src/fpga_link.{h,c}` is the SPI-master link driver; `images/` holds the generated `images.bin`, `esp_images.h` and PNG previews; `legacy_uart/main_uart.c` is the old UART firmware (not built). |
| `docs/` | Project proposal and session logs |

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
| 5 | 0x8005_0000 | MobileNet CNN (ID `0x434E4E33`, "CNN3") | `wb_irq3` → 6 |
| 6–7 | 0x8006_0000+ | Free (error slave) | — |

Other INTC inputs: 0 and 1 are the AXI timers, 4 is the UART Lite. Inputs 2–5 are rising-edge triggered; input 6 (CNN) is **level-high** (`C_KIND_OF_INTR = 0xFFFFFFBC`).

The FreeRTOS BSP's timer library owns counter 0 of both AXI timers: **timer 0 is the sleep timer and timer 1 is the FreeRTOS tick** (`bsp/include/xtimer_config.h`). Don't reprogram either. Counter 1 of timer 0 is free; the image app uses it as a 100 MHz stopwatch.

**BRAM:** 130.5 of 135 tiles used, most of it the CNN weight ROM and the 256 KB MicroBlaze memory. Images are therefore streamed, not stored.

To add a peripheral:
1. Add a slave port to `wb_mux.sv`. Its header has the steps.
2. Instantiate the peripheral in `wb_subsystem.sv`.
3. Add its base address to `MBWB_HW.h`.

Register maps for every peripheral are in `sw/mbc_wb_drivers/include/MBWB_HW.h`, except the CNN's, which are in `MBWB_CNN.h`.

### Wiring
Both connections use 2x5 connectors over Pmod pins 2–4 / 8–10 plus VCC/GND; pins 1/7 are unused.

| LCD pin | Pmod JA | | ESP32-S3 | Pmod JB | FPGA signal |
|---|---|---|---|---|---|
| CS | JA4 | | GPIO10 (FSPICS0) | JB4 | `ESP_CS_N` |
| RST | JA10 | | GPIO11 (FSPID, MOSI) | JB10 | `ESP_MOSI` |
| RS (D/C) | JA3 | | GPIO12 (FSPICLK) | JB3 | `ESP_SCLK` |
| SDI (MOSI) | JA9 | | GPIO13 (FSPIQ, MISO) | JB9 | `ESP_MISO` |
| SCK | JA2 | | GPIO9 (input) | JB2 | `ESP_ATTN` |
| LED | JA8 | | GND | JB5 / JB11 | GND |
| VCC / GND | JA VCC / GND | | | | |

The LCD's MISO pin is not connected. GPIO10–13 are the ESP32-S3's SPI2 IO_MUX pins (fastest path); GPIO9–13 sit next to each other on the DevKitC header. SPI mode 0, MSB first; start at 10 MHz (20 MHz max).

The UART link used the same JB pins: JB3 `ESP_RTS_N` ↔ GPIO4, JB9 `ESP_CTS_N` ↔ GPIO5, JB4 `ESP_TXD` ↔ GPIO6, JB10 `ESP_RXD` ↔ GPIO7.

> **Do not connect Pmod VCC to the ESP32.** It is powered from its own USB cable. Only GND is shared.

## Building

**Tools:** Vivado / Vitis 2026.1, VS Code with the PlatformIO extension, and Python 3 with Pillow and NumPy (for the scripts).

Clone with the submodule: `git clone --recursive ...`, or run `git submodule update --init` in an existing clone.

### 1. FPGA (Vivado)
> **Prerequisite:** the block design uses the mbc_wb custom IP (`axlite2wbsp`). Vivado looks for it in the IP repository path configured in the project. If the block design reports missing IP, point *Settings → IP → Repository* at your copy of the mbc_wb `ip_repo`. Board files: Nexys A7-100T **1.3**.

1. Open `final_project.xpr`.
2. Select `mbc_wb_embsys.bd` and run *Generate Output Products*.
3. Run *Generate Bitstream*. Implementation takes a while because of the CNN; the last build met timing with WNS +0.310 ns.
4. Run *File → Export → Export Hardware* (include the bitstream). This overwrites `mbc_wb_nexys4DDR.xsa`.

You can skip this step if you're only writing software: the committed `.xsa` is up to date.

### 2. MicroBlaze software (Vitis)
Platforms and applications aren't in the repo; create them from the sources:

1. Open this folder (or any folder) as a Vitis workspace.
2. Create a platform from `mbc_wb_nexys4DDR.xsa` on `microblaze_0`: **FreeRTOS** for the CNN and image apps, standalone for the others.
3. Create an *Empty Application* on that platform. In its `src/UserConfig.cmake`, add:
   - include directories: `sw/mbc_wb_drivers/include` and `sw/apps`
   - sources: everything in `sw/mbc_wb_drivers/source/` plus **one** app from `sw/apps/`

   The default stack and heap sizes are enough.
4. Build, program the FPGA, and run. Output appears on the Nexys A7's USB-UART at 115200 baud.

| App | OS | What it does |
|---|---|---|
| `test_mbwb_esp_image_freertos.c` | FreeRTOS | **Main demo.** Receives images from the ESP32 (`/img all`), streams them onto the LCD, classifies them with the CNN, and shows the class, PASS/FAIL against the expected class, the scores and the end-to-end time. Holds each result for 3 s (`IMAGE_HOLD_MS`). |
| `test_mbwb_cnn_freertos.c` | FreeRTOS | CNN self-test: ID, weight-ROM CRC, the 5 images from `cnn_test_images.h` in polling and interrupt mode against the TFLite reference scores. Shows each image and its result on the LCD. |
| `test_mbwb_espspi_lcd.c` | standalone | Link echo and bulk test, with each message drawn on the LCD |
| `test_mbwb_espspi.c` | standalone | Self-test of the link from the MicroBlaze side, then link mode: echoes lines and answers the bulk test (mailbox `0x01LLLLLL`) with a CRC-32 |
| `test_mbwb_lcd.c` | standalone | LCD driver test |
| `test_mbwb_esp.c` | standalone | UART-link app; needs a bitstream built from `hdl/esp32_uart/` |

Each app's protocol and screen layout are described in the comment at the top of the file.

### 3. ESP32-S3 firmware (PlatformIO)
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

**IMAGE protocol:**
1. The ESP32 sends mailbox `0x02IILL00`, where II is the image index and LL is the expected class.
2. The FPGA sets user status bit `0x0004` when it's ready.
3. The ESP32 writes 204,800 bytes of RGB565, high byte first, row-major.
4. The FPGA replies `IMAGE <i> <bytes> bytes crc32=<hex>`, then `CLASS <i> <class> <ms> ms PASS|FAIL`.

The full description is at the top of `src/main.c`. The SPI pins and clock (10 MHz) are at the top of `src/fpga_link.h`.

**Changing the test images:**
1. Put JPEG / PNG / WebP / AVIF photos in `animal pics/`, each named after its class (e.g. `dog 3.webp`).
2. Run `py -3 -I scripts/make_esp_images.py` from the repo root. It writes `PlatformIO/ESP32_bridge/images/`: `images.bin` (embedded in the firmware), `esp_images.h`, and `preview/` PNGs, which include the 64×64 version the CNN sees.
3. Rebuild and upload the firmware. About 18 images fit in the app partition.

### Simulation
Run `sim\run_sim.bat` (full Wishbone subsystem with the CNN, using the fast weight-ROM model), `sim\esp32_spi\run_sim_esp_spi.bat` (`wb_esp_spi`, 14 tests including an SCLK sweep from 10 to 24 MHz) or `sim\esp32_uart\run_sim_esp.bat` (`wb_esp`, 14 tests). Each runs xsim in batch mode and ends with `TEST PASSED`. If Vivado isn't installed in `C:\AMDDesignTools\2026.1`, edit `VIVADO_BIN` at the top of each `.bat` file first.

## Open items
- **Wi-Fi image input on the ESP32.** The SPI link and FPGA side are ready, so only the ESP32 side is left.
- **CNN downscale method.** The FPGA uses a 5×5 box average (320 → 64), but the model was trained on bilinear-resized CIFAR-10 images. Real photos are likely to score below the 81.65% validation accuracy.
