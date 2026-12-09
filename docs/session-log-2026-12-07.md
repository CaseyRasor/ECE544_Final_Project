# Session log — 2026-12-07: cloud video to full rate, website draws the LCD

**Roles.** Casey set the goals (cloud video at the camera's ~25 fps in both
directions; the website's camera view should look like the LCD) and did the
board testing. Claude (AI assistant) wrote the code, ran the board testbench
and pushed the uploader submodule's `prod` branch at Casey's request.

The morning's fix (the "TCP window stall" was the ESP32's USB console
blocking; 32 KB receive window) is in
[session-log-2026-12-06.md](session-log-2026-12-06.md), section 5.

## 1. FPGA → website back to 26 fps (`prod` a649446)

With the 16 KB TCP send buffer from the morning build, each ~9 KB camera
frame waited ~200 ms for the server's delayed ACK of the one before, and the
stream fell to ~5 fps. **The send buffer must stay at 32 KB.** Healthy sign:
the ESP32's `[stream]` line shows `sent (avg ~10 ms)`. The stream is back to
**~26 fps**.

The ESP32's CRC-32 now uses the ROM's table-driven routine (~10× faster than
the bitwise loop).

## 2. Website camera view draws the LCD's bands

- **FPGA** (`final_application.c`): the `CAMJPEG` line now carries what the
  LCD shows around the picture: verdict (-2 classifying, -1 no animal,
  0..3), the four scores, zoom step and steps, CNN time and results/s (×10),
  and flags (CNN, test bars, CNN view, CPU path). `stx_head` grew to 128
  bytes.
- **ESP32/relay**: byte 10 of the `CAM1` header gives the length of the LCD
  info ahead of the JPEG (0 from older FPGA apps). Relay and viewer skip to
  the JPEG.
- **Web** (`5ad0572`): the header (path/LIVE, zoom), the green verdict, the
  scores, the CNN time and the button help are drawn at the LCD's 8 px
  character width.

## 3. Smooth playback in both directions

| Where | Change |
|---|---|
| Website viewer (`cb081d0`) | Decoded frames wait in a short play-out queue and go on screen one average interval apart. The queue depth steers the rate toward one waiting frame; the oldest frames are dropped past four. |
| Browser video sender (`cb081d0`, `2bf4df2`) | Captures on a clock at the receipt rate instead of whenever a slot frees up. Keeps the window full less one: over a slow route the pipeline needs most of the window. |
| Relay (`12296b9`) | Viewer window 6 → 12 frames: with a 250 ms round trip, 6 held viewers to 15 fps. |
| FPGA display task (`video_pace()`) | Browser video plays out on a clock as well: 4 DDR2 frame buffers (one drawn, one being received, two waiting; `video_display_init_n()` in `video_display.h`). Each frame is drawn one running-average interval after the last: 3% sooner with one frame waiting, 12% with two, 3% later with none. It sleeps whole RTOS ticks, because a finer busy wait cost ~10% of the frame rate. A pause over 250 ms restarts the clock. |
| FPGA stream pump | `stream_pump()` refills the 1 KB TX FIFO for up to 4 ms while the ESP32 keeps reading (it stops after 1 ms with no reads). Filled once per main-loop pass, it had carried ~200 KB/s, 13 fps at 15 KB frames. |

## Results

| Direction | fps |
|---|---|
| FPGA camera → website (hardware JPEG, ~9 KB frames) | **~26** |
| Website → FPGA (browser JPEG q60–75, ~14 KB frames, board testbench) | **18.1–18.7** |
| Website → FPGA, `board_test.py` `video_jpeg`, last run | 15.3 (40 frames, 9 in flight) |

Website → FPGA is limited by the FPGA handling one frame at a time
(~19 ms SPI paced by the hardware JPEG decoder, then the CNN and receipt).

## State at the end of the day

- **Uploader `prod` pushed** up to `2bf4df2`, and the parent repo's
  submodule pointer moved to it (not committed in the parent yet).
- **FPGA app changes** (sections 2 and 3, plus the 12-06/07 encoder resync and
  `jpeg_header()` resync): loaded over JTAG only. **Not committed, not in
  the QSPI flash.**
- **Bitstream** in `ddr2_final_platform/hw` = the 12-06 22:05 build with the
  `jpeg_enc.sv` FIFO-overflow fix: WNS **+0.129 ns**, WHS +0.016 ns (see the
  README for utilization).

## Open

- Overlap the CNN of one received frame with the SPI receive of the next
  (website → FPGA above ~18.5 fps).
- Relay: frames left after a dead session keep the ESP32 "in use" until they
  drain.
- ESP32 relay link drops about once per board-test run, with no
  `[cloud] disconnected` log.
- Heap assert (`multi_heap_free ... head != NULL`) seen once during a
  disconnect; temporary heap/TLS-wait logging still in the firmware.

## Addendum, 2026-12-09: teammate's stream changes merged

The teammate's uploader PR #2 (`0a723cd`, in `prod` `5fac046`) adds two
features. The ESP32 drops the *oldest* waiting camera frame when the upload
falls behind (queue depth 9). A slider on the watch page sets the stream's
JPEG quality (5–95%), which travels to the FPGA in the keep-alive
(`0x048QNNNN`).

The FPGA half came as `fpga/stream-quality.patch`, merged by hand into
`final_application.c` (3 small conflicts with the LCD-band header and
`jresync=`). A quality change stops the encoder and starts it again with new
tables. Each frame carries its own quality in the `CAMJPEG` line, and
`@state` shows `jq=`.

Checks: `final_application` builds with no warnings; the PC app test passes
all 6 scenarios (its jstream checks were stale since the 12-06 encoder
restart and were fixed, and a quality-30 step was added); the `camera_app`
test passes; `esp32s3_idf` builds with no warnings in `src/`; the web unit
tests pass (13/13). Not yet on the board.
