# Integration session log — 2026-11-26

**Roles.** Casey did the design work: the system architecture, the ESP32 SPI and LCD
peripherals, the integration plan and order of steps, every design decision, all Vivado
block-design and project work, builds, and board testing. Claude (AI assistant) made
the low-level code edits Casey directed, ran simulations, and checked reports.

## Starting point
- `casey`: Casey's working ESP32 SPI link (region 4) and SPI LCD (region 3).
- `MobileNet-Implementation`: teammate's CNN, built on the older UART ESP link.
- BRAM 130.5/135 tiles. Casey chose to stream images (ESP32 → LCD and CNN) instead of
  buffering frames, so DDR2 isn't needed.

## Decisions (Casey)
- Rebuild `integration` from `casey` and add the CNN one verified step at a time. A first
  full merge was discarded because of board-file (1.2 vs 1.3) and path mismatches in the
  teammate's project.
- Keep 256 KiB MicroBlaze memory and board files 1.3.
- Add an LCD display to the CNN test, in landscape with a status line above the image.

## Steps (all on `integration`)
| Step | Commit | Change | Verified |
|---|---|---|---|
| 1 | `4d3e041` | `wb_mux` holds each request until ACK and drives bridge STALL (teammate's fix) | sim, board (existing apps) |
| 2 | `841a5d1` | `wb_cnn` in region 5 (`0x80050000`); `Verilog-MobileNet` submodule at `6d0952f` | sim; BRAM 130.5/135, WNS +0.151 ns |
| 3 | `e73d468` | CNN IRQ → INTC input 6, level-high (`C_KIND_OF_INTR = 0xFFFFFFBC`); Casey edited the block design | WNS +0.310 ns, WHS +0.030 ns |
| 4 | `e73d468` | `MBWB_CNN.h`, CNN base and IRQ in `MBWB_HW.h`, FreeRTOS CNN test, fixture generator | board: CNN test passes |
| 5 | uncommitted | CNN test shows each image, "Classifying..." / "Classified as X in Y ms", scores, PASS/FAIL | compiles; layout under board review |

## Notes
- `scripts/make_cnn_test_images.py` regenerates `sw/apps/cnn_test_images.h` without
  TensorFlow. It checks the images against the teammate's recorded hashes and the ROM
  CRC (`0xc184bf5f`).
- Inference takes 17,938,797 cycles (179.4 ms at 100 MHz).
- Vitis app `esp_screen_CNN`: freertos platform `final_platform`; includes
  `sw/mbc_wb_drivers/include` and `sw/apps`.
- Next: ESP32 → SPI → LCD streaming with on-the-fly 64×64 downscale into the CNN. The
  teammate needs to decide the resize method (box average or bilinear).
