# Session log — 2026-12-01 / 02

**Roles.** Casey designed the system and made every decision. That covered the architecture of each speed-up, what goes in hardware versus software, the BRAM budget, how a fair FPGA vs ESP32 comparison is defined, wiring and pin choices, and bring-up order. Casey also ran all Vivado/Vitis builds and every board test. Claude (AI assistant) wrote the low-level code under Casey's direction (RTL, testbenches, drivers, firmware, scripts, docs). It also ran the simulations and analysed the logs Casey sent back.

## Decisions (Casey)
- **Repository:** vendor the teammate's Wi-Fi uploader into this repository, and set `.gitignore` rules before committing.
- **Uploader and display:**
  - Reach the uploader as `animal-uploader.local`, also on its own access point.
  - Rotate the LCD to portrait.
  - Show `rEAd4` on the seven-segment display when the FPGA is ready, then the CNN and receive times.
- **20 MHz SPI:** no dual-speed workaround on the ESP32. Fix the FPGA instead, by making the SPI slave work at 20 MHz.
- **BRAM budget:** keep BRAM free for a larger CNN later. Every speed-up had to fit that rule.
- **Frame buffer and demo switches:**
  - Buffer each image in DDR2 and draw it while the CNN runs.
  - Make every speed-up switchable for the demo (SW0–SW8).
- **ESP32-only comparison:** build the same CNN on an ESP32-S3 N16R8 alone (ESP-IDF, not Arduino) for a whole-system comparison, with an ILI9488 display.
  - **Fair timing:** exclude the Wi-Fi upload on both systems.
  - **Framing:** report the FPGA's extra SPI hop as an architectural cost.
- **Receive path:** move the CRC-32 and the 320→64 downscale into hardware, with the downscaler writing straight into the CNN.
  - **Link width:** go to quad SPI rather than dual.
  - **Wiring:** wire the two extra data lines (JB2 → GPIO21, JB8 → GPIO14), and change the XDC rather than the wiring.
  - **Order:** FPGA first, ESP32 firmware second.
- **CNN accuracy:** improve it by retraining on real, higher-resolution photos before considering a larger network with weights in DDR2.

## Results
| Item | Result |
|---|---|
| SPI slave v1.2 (MISO launched on the falling SCLK edge) | 20 MHz works on the board. Simulated sweep 10–24 MHz |
| Receive, 320×320 RGB565 | **96.9 ms → 24.6 ms** (quad, hardware CRC and downscale). Single-line 84.9 ms |
| Classified in (receive + CNN) | 111.3 ms → **38.9 ms** |
| Quad link | 66.6 Mbit/s at 20 MHz. Bit-exact against single-line (same CRC and scores) |
| Bitstream | WNS **+0.225 ns**; 81.5/135 BRAM; 10/240 DSPs; no new BRAM for any of the changes |
| CNN on the ESP32-S3 (TFLM + ESP-NN) | 14.9 ms (PSRAM weights), 207 ms plain C; FPGA 14.2 ms. Same classes; scores within 4 (requantization rounding) |
| Simulation | `tb_wb_esp_spi` 17 tests and `tb_esp_downscale` (whole images) pass; CNN testbench passes with the stream port |

## Code changes (by Claude, at Casey's direction)
- **FPGA:**
  - `esp_spi_slave.sv` v1.2 (MISO flip-flop on SCLK) and v2.0 (quad receive, MISO output enable).
  - `wb_esp_spi.sv` v2.0 (quad command `0x81`, `ESP_RXCRC`, `ESP_DSCTRL/DSCOUNT`, `ESP_RXPIX32`).
  - New `esp_downscale.sv`.
  - `wb_cnn.sv` hardware stream input.
  - Wiring in `wb_subsystem.sv` and the top level (MISO tri-state).
  - XDC (IO2 = JB8, IO3 = JB2, ATTN → JB1, SCLK clock constraints).
- **Testbenches:** quad, CRC and downscale tests; new `tb_esp_downscale.sv`; stream frames in `tb_wb_cnn.sv`.
- **MicroBlaze:**
  - `MBWB_ESPSPI` driver: `readWords`, `readPixels`, CRC and downscaler calls.
  - `test_mbwb_esp_image_freertos.c`: portrait layout, seven-segment output, DDR2 frame buffer, SW0–SW8 modes, hardware receive path, `link:` statistics.
- **ESP32 uploader:**
  - mDNS on the access point; 20 MHz.
  - Double-buffered polled send loop; quad writes; software chip select.
- **New `PlatformIO/ESP32-standalone-cnn`:**
  - TFLM + ESP-NN, with a self-test against the FPGA's reference scores.
  - HTTP upload, ILI9488 driver and UI.
  - Timing matched to the FPGA's definitions.
- **Scripts and docs:**
  - `make_flash_mcs.tcl` now finds the project from its own path.
  - Updated: the READMEs (main, uploader, standalone) and the CNN RTL notes.

## Issues found
- **20 MHz header reads failed with slave v1.1:** MISO changed 20–30 ns after the falling edge, which was too late for the ESP32-S3. Fixed in v1.2.
- **Hardware receive was at first slower (150 ms):** the FPGA now emptied its FIFO faster than the link filled it, and the uploader's send loop paused about 1.35 ms per 4 KB chunk. Diagnosed with the new `link:` line and an A/B test using SW7/SW8. Fixed with the double-buffered polled loop.
- **Quad bits 6/2 stuck at 1:** IO2 was wired to JB8 while the XDC said JB7. Found by comparing sample pixels between single-line and quad. Fixed in the XDC.
- **Quad CRC mismatch, 312 bytes:** a byte-by-byte comparison showed 8-byte zero blocks at chunk starts. The uploader's status poll reused an image buffer (Claude's bug). Fixed with separate buffers.
- **Standalone ESP32:** silent console (a stale bootloader `sdkconfig`), and the HTTP server failed to start because the CNN arena was too large. Both fixed.
- **Flash script:** Vivado's Tcl console starts in AppData, and a failed run left stale ELF path variables. The script now handles both.

## Open
- **Cold power-on flash boot:** still needs PROG.
- **RGB888:** not yet tested on the board.
- **IO3 wire:** on GPIO21 rather than GPIO9.
- **Uploader host SPI tests:** need updating; no MSVC on this machine.
- **LCD time:** about 140 ms after classification.
- **CNN pipelining and its own clock.**
- **Real-photo accuracy and retraining.**
- **Nothing committed since `9dac9ef`.**
