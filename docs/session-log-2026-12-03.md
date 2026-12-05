# Session log — 2026-12-03

**Roles.** Casey set the direction and the rules, and made the calls: which comparisons to run and the "same model, same accuracy" requirement. Casey also asked for each step to be flashed and checked on the board. Claude (AI assistant) wrote the code, flashed the board and ran the measurements, under Casey's direction.

## Decisions (Casey)
- **Review before changing:** a teammate moved the FPGA CNN to a 128x128 input. Casey had the changes reviewed read-only first, including whether the MicroBlaze app needed updates, before anything was rebuilt.
- **Rebuild the ESP32 baseline on the new model:** the standalone ESP32-S3 had to run the FPGA's exact 128x128 model (Verilog-MobileNet 9a02349), on the new board at COM14.
  - **Rule:** accuracy must match the FPGA's. Only the speed may differ.
- **Push the ESP32 as far as it goes:** Casey asked whether it could be faster, then chose to do all five proposed steps, one at a time, each flashed and checked:
  1. per-layer profile
  2. both cores
  3. remove the depthwise extra copy
  4. tuning: PSRAM 120 MHz, `-O3`, frequently used weights in internal RAM
  5. ESP-DL as a separate data point
- **Accuracy rule applied to the results:**
  - ESP-DL needs its own re-quantization, so it is recorded only as a side result.
  - Options that need Wi-Fi's RAM or experimental settings stay optional.
- **Where the limit is:** Casey reasoned that two vector units could in theory reach single-digit ms. They concluded the gap comes from keeping the units fed, not from the number of units. Comparing that with the FPGA's dedicated datapath is the point for the write-up.

## Results
| Item | Result |
|---|---|
| Same class as the FPGA | **112/112** images, with the scores within 4 counts. The 128x128 CNN input is bit-identical to the FPGA downscaler's (CRC-checked) |
| ESP32 CNN, start | 47.4 ms, one core |
| + both cores | 35.4 ms |
| + strip-wise depthwise, smaller arena (158 → 126 KB) | **32.3 ms**, or 33.0 ms average with Wi-Fi up. Now the default build |
| PSRAM at 120 MHz | 31.0 ms, optional (experimental in ESP-IDF) |
| `-O3` | no gain |
| Frequently used weights in internal RAM | 30.5 ms, measurement only: it needs the RAM Wi-Fi uses |
| ESP-DL | 30.5 ms, but its re-quantized model gets only **99/112** right; the FPGA's gets 112/112 |
| FPGA, 128x128 core | **11.2 ms** (simulated cycle count at 150 MHz), **3.0x faster** than the ESP32 (was 4.3x) |
| Internal RAM free with Wi-Fi up | 46 KB, up from 19 KB |

## Code changes (by Claude)
All in `PlatformIO/ESP32-standalone-cnn`; details in its README.
- **Model:** the 128x128 model is built from the pinned submodule commit.
- **Comparison tools:**
  - `scripts/fpga_reference.py`: bit-exact model of the FPGA core.
  - `scripts/compare_esp32_fpga.py` and the USB test link (`src/test_link.cpp`).
- **Speed-ups:**
  - dual-core ESP-NN
  - `src/dw_conv.cpp` (depthwise layers)
  - `src/arena_planner.cpp` (smaller tensor memory)
  - per-layer profiling
- **Builds:**
  - `env:esp32s3_cnn_psram120`
  - `env:esp32s3_espdl` (`components_espdl/`, `scripts/espdl_convert.py`)
- **Results:** `results/esp32_vs_fpga.md`, `results/espdl_vs_fpga.md`.

## Open
- **FPGA time on the board:** time the 128x128 FPGA build on the board; 11.2 ms is the simulated cycle count.
- **Faster ESP32:** only custom assembly kernels are left (estimate: low 20s ms). The 18.7 ms image downscale is now the easier target.
- **Commits:** nothing is committed. `espdl/` holds ~2.3 MB of conversion leftovers; only `model.espdl` is needed.
