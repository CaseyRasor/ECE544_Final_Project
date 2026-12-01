# Session log — 2026-11-27 (evening)

**Roles.** Casey did the design work and made every decision: moving program memory to
DDR2, the block-design and MicroBlaze configuration, which optimizations to pursue and in
what order, measuring one change at a time, and all Vivado/Vitis builds and board runs.
Claude (AI assistant) did the code editing under Casey's direction (HDL, constraints, C,
CNN RTL, scripts), ran simulations, and read reports and logs to diagnose problems.

## Decisions (Casey)
- Move MicroBlaze program memory from BRAM to the board's DDR2 (MIG), with I/D caches.
- Speed up the receive path: profile it, then `-O2`, then barrel shifter, multiplier,
  divider, write-back D-cache and 8-word cache lines.
- Speed up the CNN with both a pipelined MAC and 4 parallel lanes, integrated together.
- Overlap the CNN with the receive/display, and time the CNN separately from everything else.
- Leave weights-in-DDR2 and model changes (32×32, smaller/larger models) for later.

## Results
| Change | Result |
|---|---|
| DDR2 (MIG at `0x8800_0000`, 32K LMB, caches) | BRAM 130.5 → **80.5** / 135; WNS +0.236 ns |
| Caches enabled in software (`caches_enable()`) | Receive ~30 s → 642 ms |
| `-O2` | Receive 642 → **290 ms** |
| CNN pipelined MAC (submodule `f65ac82`) | 17.94 M → 5.03 M cycles (sim) |
| CNN 4 lanes + interleaved weights (`8e16a37`) | **1,423,506 cycles = 14.2 ms** (board), was 179.4 ms; CNN BRAM unchanged (64.5) |

## Code changes (by Claude, at Casey's direction)
- `hdl/mbc_wb_nexys4DDR.sv`: DDR2 ports, 200 MHz `clk_out2` to the MIG.
- `constraints/...lcd.xdc`: false path for `init_calib_complete` (reset via `aux_reset_in`).
- `sw/apps/test_mbwb_esp_image_freertos.c`: cache enable, receive timing breakdown,
  CNN rows loaded during receive, START right after the last row, CNN time stamped in the ISR,
  full timeline on the console. `test_mbwb_cnn_freertos.c`: cache enable.
- `Verilog-MobileNet` (local branch `cnn-speedup`, not pushed): pipelined + 4-lane
  `cnn_core.sv`, lane-interleaved ROM (`compile_hardware.py --rom-only`), TF-free fixtures
  (`tools/make_sim_fixtures.py`), testbench `+RECORD`. All five frames match byte for byte.

## Issues found
- FreeRTOS tick is AXI timer 1, sleep is timer 0 (counter 0 of each); stopwatch uses timer 0 counter 1.
- Caches are off until software enables them (cause of the ~50× slowdown from DDR2).
- CNN interrupt ~12 ms late: LCD FIFO full behind a 26 ms fill holds the bus ACK.
- MicroBlaze options showed no gain because `ddr2_test/build/CMakeCache.txt` kept the old
  CPU flags; build folder deleted, rebuild pending.

## Next
- Rebuild `ddr2_test`, confirm `-mxl-barrel-shift -mno-xl-soft-mul -mno-xl-soft-div`, re-measure.
- Casey to choose LCD options: drop "Classifying...", stop full-panel clears, faster LCD clock.
- Update the CNN self-test's expected cycles and ROM CRC for the new CNN.
- Main repo points at a local-only submodule commit: don't push until the submodule
  commits reach the teammate's repo (or reset the pointer to `6d0952f`).
