# Session log — 2026-12-03 (afternoon and evening)

**Roles.** **Casey did the design work and made every decision in this session:**
- the hardware JPEG path, and making it an *option* next to raw uploads;
- the system-level trade-offs: what to remove from the FPGA, when to stop a build;
- the camera-mode concept;
- the hardware-vs-software CNN comparison and how it is selected;
- all Vivado and Vitis builds, flashing and board testing.

The web-page requirements came from Casey's teammate, relayed by Casey.

Claude (AI assistant) wrote the code to Casey's specifications: HDL, C, JavaScript, Python and Tcl. Claude also ran simulations, read build reports and logs, and diagnosed the failures Casey found on the board.

## Decisions (Casey)

**JPEG uploads**
- **Hardware JPEG decoding on the FPGA to cut receive time.** Raw RGB565 receive was ~25 ms, bound by the MicroBlaze copying pixels out of the FIFO, while the CNN takes 0.78 ms.
- **JPEG is an option, not a replacement.** The web page offers JPEG, raw 16-bit and raw 24-bit, and the FPGA handles whatever arrives.
- **Teammate's requirements, relayed by Casey:**
  - JPEG with a quality setting, default 95;
  - compression on the client device (phone or laptop), not the ESP32;
  - the page shows the time to transmit to the ESP32;
  - the ESP32 serial log shows the receive-from-website and send-to-FPGA times;
  - correct 4:2:0 chroma subsampling.

**Freeing FPGA resources**
- **Stop the 94%-full implementation run** (it was failing timing after more than an hour of routing) **and free resources first.**
- **Replace the AXI SmartConnect** with classic AXI Interconnects.
- **Remove the AXI GPIO:** Casey identified it as unused.

**Camera mode**
- **Put the camera on the FPGA, not the ESP32.** The project is about what the FPGA can do; the ESP32 stays a Wi-Fi module.
- **Casey's design for camera mode** (Waveshare OV5640 board (B) on Pmods JC/JD; planned in [camera-mode-plan.md](camera-mode-plan.md)):
  - a switch selects Wi-Fi mode or camera mode;
  - live 320×320 center view on the LCD;
  - a button captures a frame for the CNN, and the result screen is shown;
  - back to live view after ~5 s or with a second button;
  - aim for ~30 fps live view.

**Software CNN comparison**
- **Run the same CNN purely in software on the MicroBlaze**, to measure what the accelerator buys on the same chip with the same input.
- **Keep it in a new Vitis application** (`software_CNN`) and leave `ddr2_test` untouched.
- **SW0 selects the hardware or software CNN.** The other demo switches move up one (SW1–SW9), so the choice is easy to find.

## Results

| Item | Result |
|---|---|
| **JPEG receive on the board** | **3.3–11 ms** depending on JPEG quality, against ~25 ms for raw RGB565 |
| Decoder core (out of context, 100 MHz) | WNS +0.159 ns; ~6.7k LUT, 7.5 BRAM, 31 DSP |
| Decoder simulation | 27 test JPEGs bit-exact against a software reference (including the page's own encoder output); peripheral testbench test 18 passes |
| SmartConnect → AXI Interconnects, GPIO removed | interconnect **15,551 → 1,821 LUT**; design **59,700 (94%) → 45,934 (72%) LUT**; BRAM 127/135 and DSP 230/240 unchanged |
| Routed design after the swap | **timing met, WNS +0.006 ns**; routing far easier: estimated WNS at placement −0.73 ns, against −8.2 ns before |
| Vivado threads | `Vivado_init.tcl` sets 8 threads; background runs had used 2 |
| Software CNN (`sw_cnn.c`) on the PC | bit-exact with the hardware: the 5 hardware fixtures and 22 random/flat images |
| Software CNN app on the board | runs (Casey). Software-vs-hardware times still to be recorded |

## Bugs found on the board, and fixes

1. **The first JPEG byte was lost when JPEG mode started.** Symptom: `DSCTRL 0x805`, 18,923 of 18,924 bytes, 0 CNN words.
   - **Cause:** in `wb_esp_spi`, the decoder's FIFO read (`jp_pop`) could fire in the same cycle as `ds_start`, and `ds_start` cleared the fetch register, so the byte (the SOI marker's `FF`) was dropped. It only happens when file bytes are already waiting in the RX FIFO, which on the board is always.
   - **Why simulation missed it:** the testbench only sent the file after starting JPEG mode.
   - **Fix:** `!ds_start` in `jp_pop`. Testbench test 18 now preloads 32 file bytes before the start, and fails on the old RTL exactly as the board did.
2. **The Vitis component built for the wrong hardware.**
   - The first `software_CNN` component was created on `final_platform` (the old, no-DDR2 hardware).
   - After it was deleted and recreated under the same name on `ddr2_final_platform`, Vitis's server still "retargeted" it to the old platform at every build: `app.yaml` was rewritten, and the old bitstream was copied back into `_ide/bitstream`. The program then never started (no UART output).
   - **Fix:** close Vitis, correct `app.yaml`, clear `build/`, reopen. If it recurs, create the component under a new name.

## Code changes (by Claude, to Casey's design)

**FPGA**
- `hdl/jpeg/jpeg_rx.sv`, `hdl/jpeg/jpeg_raster.sv`: JPEG front end and the raster buffer (16-row strips → row-order RGB565).
- `hdl/jpeg/core_jpeg/`: ultraembedded `core_jpeg` (Apache-2.0), with the local fixes and timing changes listed in its `README.md`.
- `hdl/esp32_spi/wb_esp_spi.sv` → **v2.2**:
  - JPEG mode, registers `DSCTRL` bits 2/3/9–11, `JPEGLEN`, `JPEGCNT`, `JPEGSIZE`;
  - a pixel FIFO for the display pass;
  - the `jp_pop` start-cycle fix.
- `scripts/swap_smartconnect.tcl`: replaces `microblaze_0_axi_periph` with `periph_ic` (area mode) and `mem_ic`, removes `axi_gpio_0`, and keeps every address.

**Simulation**
- `sim/jpeg/`: core and front-end testbenches, the Python reference decoder and test-image generator.
- `sim/esp32_spi/tb_wb_esp_spi.sv`: test 18 (JPEG pass 1 to the CNN, pass 2 to the CPU), now with preloaded file bytes.

**ESP32 and web page** (`PlatformIO/ESP32-image-uploader`)
- `web/src/jpeg.js`: a baseline 4:2:0 JPEG encoder; browsers' own `canvas.toBlob` can't force 4:2:0.
- Format choice and quality slider (default 95) on the page, plus the timing display.
- ESP32: the JPEG stream, the `SHOW` display pass, and serial timing lines.

**MicroBlaze**
- `sw/apps/test_mbwb_esp_image_freertos.c` and the `MBWB_ESPSPI` driver: JPEG receive (`ddr2_test`).
- `sw/apps/sw_cnn.c` / `.h`: the CNN in plain C99, bit-exact with the hardware.
- `sw/apps/sw_cnn_model.c` / `.h`: generated model tables. They come from `scripts/gen_sw_cnn_model.py` and are checked on the PC with `scripts/check_sw_cnn.py`.
- `sw/apps/test_mbwb_esp_image_swcnn_freertos.c`: the `software_CNN` app. It is the image app plus:
  - SW0 up: the software CNN classifies the input read back from the CNN's image RAM;
  - the hardware CNN still runs as a console check;
  - a start-up self-test on the 5 built-in images.

**Docs**
- `docs/camera-mode-plan.md`: the camera plan.

## Open

- **Record the software CNN times** (start-up self-test and SW0 uploads) and the speedup over the hardware CNN.
- **JPEG accuracy:** compare classes and scores at q95 and at low quality against raw uploads of the same photos.
- **Merge with the teammate's work.** Casey committed the JPEG work (`358cf0a`) and pulled. That pull merges teammate commit `7b808e2`, which:
  - decodes JPEGs in software on the MicroBlaze (TJpgDec, `sw/apps/tjpgd/`);
  - turns `PlatformIO/ESP32-image-uploader` into a submodule.

  It conflicts with this session's hardware decoder path: `README.md`, `sw/apps/test_mbwb_esp_image_freertos.c` and the uploader files.
  - **Casey aborted the merge.** `main` stays at `358cf0a` with the hardware decoder.
  - The teammate's commit is still on `origin/main`, to be reconciled on a separate branch.
  - `358cf0a` holds the code from this session (JPEG hardware, the software CNN, the `software_CNN` component, the camera plan). The README updates and this log come after it and are not committed yet.
- **Camera:** when the OV5640 board arrives, confirm the header labels, I/O voltage and oscillator, then follow [camera-mode-plan.md](camera-mode-plan.md). The SmartConnect swap it required is done; ~17.5k LUTs are free.
