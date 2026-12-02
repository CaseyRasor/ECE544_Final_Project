# Session log — 2026-12-02

**Roles.** Casey designed the system and made every decision:
- **What to optimize, and in what order:** the hardware RGB888 path, then all four CNN speed-ups.
- **Clocking:** the CNN gets its own clock from `clk_wiz_0`, rather than staying on the bus clock.
- **ESP32 display:** the standalone ESP32's new display wiring.
- **Builds and tests:** Casey re-customized the clock IP, added the new source, ran every Vivado/Vitis build, and ran all board tests.

Claude (AI assistant) wrote the low-level code under Casey's direction (RTL, testbenches, compiler and driver changes, firmware, docs). It ran the simulations and out-of-context timing checks, and flashed the ESP32 when asked.

## Decisions (Casey)
- **RGB888 receive:** do the RGB888 → RGB565 conversion in hardware, the same way as the 16-bit path, instead of unpacking in software.
- **CNN speed:** implement all four proposed speed-ups:
  - deeper pipelining
  - its own faster clock
  - removing the idle cycles between output groups
  - 8 MAC lanes instead of 4
- **CNN clock:** a fourth `clk_wiz_0` output at 150 MHz.
  - Casey asked whether the existing 200 MHz MIG clock could be shared instead.
  - Claude's answer: the routed paths of 5.7–6.2 ns would not meet 5 ns without another round of pipelining, all for about 0.7 ms, so Casey kept 150 MHz.
- **Accuracy:** must not change. Every change had to be bit-exact against TFLite.
- **ESP32-S3 standalone display:** new pinout, listed under *Code changes* below.
- **Bring-up order:** build and test the FPGA, then reprogram the QSPI flash with the new bitstream and apps.

## Results
| Item | Result |
|---|---|
| CNN on the board | **420,695 cycles = 2.8 ms** at 150 MHz, down from 1,423,506 cycles = 14.2 ms. About 5×: 3.4× fewer cycles × 1.5× clock |
| Classified in (16-bit image) | **28.1 ms** = receive 25.2 + start 0.1 + CNN 2.8, down from 38.9 ms |
| Accuracy | Unchanged. Every intermediate byte of 5 images is bit-exact against TFLite in simulation, also through the clock crossing; the board gives the predicted cycle count |
| CNN alone, routed at 150 MHz | WNS +0.392 ns (first try: +0.051 ns, then three slow paths fixed). About 6.3k LUTs, 64 BRAM tiles, 4 DSPs; no extra BRAM |
| ESP32-S3 standalone vs FPGA CNN | 14.9 ms vs 2.8 ms |
| RGB888 hardware read (`ESP_RXPIX888`) | Passes simulation; not yet tested on the board |

## Code changes (by Claude, at Casey's direction)
- **`wb_esp_spi.sv` v2.1:** `ESP_RXPIX888` (0x4C) pops 6 bytes and returns two RGB565 pixels. Added the matching driver call `MBWB_ESPSPI_readPixels888`, an app path, and testbench test 16b.
- **CNN engine** (submodule `Verilog-MobileNet`, local branch):
  - **`cnn_core.sv` rewritten:**
    - 8 lanes.
    - Counters issue one MAC per clock with no gaps between groups.
    - Accumulators start at zero, and the bias is added in the requantizer from a new LUT ROM.
    - A shift register feeds a 13-stage requantizer while the next group computes.
    - 3-stage address pipeline.
    - Layer 0 processes one word per clock.
  - **`cnn_weights.sv`:** 64-bit simple-dual-port ROM banks with output registers, and a 2-stage registered 54-bank mux.
  - **`cnn_ram.sv`:** engine read port with an output register.
  - **`wb_cnn.sv`:** the engine borrows the ROM and image-RAM host ports while busy; ROM readback gets wait states; simpler image-load counter.
  - **`compile_hardware.py`:** 8-lane weight layout, `biases.mem`, SDP bank generation.
  - **Testbenches:** multi-byte trace, 64-bit ROM test.
- **CNN clock:**
  - New `hdl/wishbone/wb_cnn_cdc.sv`: Wishbone toggle handshake, a 2-entry queue for image-stream words, IRQ and reset synchronizers.
  - `clk_out4` wired through the top level and `wb_subsystem`.
  - XDC `set_max_delay -datapath_only` between the two clocks.
  - New `sim/cnn_cdc` testbench (100 MHz bus, 150 MHz CNN).
- **Software:** the image app prints CNN time at 150 MHz and shows tenths of a ms on the LCD. `test_mbwb_cnn_freertos.c` and `cnn_test_images.h` have the new cycle count and ROM CRC (`0xd4492aeb`).
- **ESP32 standalone:** new pin map in `src/lcd.h`:

  | Signal | GPIO |
  |---|---|
  | SCK | 11 |
  | MOSI | 12 |
  | MISO | 9 |
  | CS | 21 |
  | RS | 13 |
  | RST | 14 |
  | LED | 10 |
  | SD_CS | 1, held high |

  Touch is wired but unused. Built and flashed; the boot image hash was verified.
- **Docs:** main and standalone READMEs, the CNN RTL notes (`rtl-implementation.md`), and the build steps for the 150 MHz clock.

## Issues found
- **First out-of-context timing run was marginal (+0.051 ns).** Three slow paths:
  - The image-load counter: subtract, then compare, then increment. Replaced with an equality compare.
  - The depthwise rounding's 64-bit negate. Replaced with the equivalent (x + 2³⁰) >>> 31, confirmed bit-exact in simulation.
  - The weight-ROM mux select fanout. Replicated per group.
- **`sim/run_sim.bat` didn't build.** It had been missing `esp_downscale.sv` since the quad-SPI work. Added.

## Open
- **Full-design timing:** record WNS from the build.
- **RGB888:** test end to end on the board.
- **ESP32 standalone display:** confirm on the new wiring; the colour order or mirroring (`LCD_MADCTL`) may need a change.
- **LCD time:** now the largest delay, about 140 ms after classification.
- **Receive (25.2 ms):** mostly the MicroBlaze reading the FIFO (22.9 ms).
- **Cold power-on flash boot:** still needs PROG.
- **IO3 wire:** on GPIO21 rather than GPIO9.
- **Uploader host tests:** still need updating.
- **Real-photo accuracy and retraining.**
- **Commits:** none of today's changes are committed; the last commit is `e7c7aeb`, and the submodule's changes are on its local branch `cnn-speedup`.
