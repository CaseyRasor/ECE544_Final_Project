# Session log — 2026-12-06 (and the night into 12-07): final application, hardware JPEG stream, ESP-IDF firmware

**Roles.** **Casey did the design work and made the decisions in this session:**
- one demo program, `final_application`, with the switch map, viewer count
  and CNN view; QSPI flash updated with it;
- the website camera stream, then FPGA-side JPEG encoding and quad SPI reads
  to speed it up;
- the 25 fps goal for both directions of cloud video, and the switch of the
  ESP32 firmware to an ESP-IDF build to get a larger TCP window;
- all bitstream builds until the evening (Claude ran the batch build of the
  encoder fix with Casey's approval); board testing and ESP32 flashing;
- removing the old Vitis apps and platforms; flashing the ESP32 over USB
  without the BOOT/RESET buttons.

Claude (AI assistant) wrote the code to Casey's direction, ran the
simulations, the board tests and the diagnosis over JTAG and USB, and
pushed the uploader submodule's `prod` branch at Casey's request.

The first part of the day (before the session ran out of credits) is only
summarised here; the evening is in more detail.

## 1. Earlier in the day (summary)

- **`final_application`** (`sw/apps/final_application.c`): camera mode,
  website video (JPEG through the hardware decoder, or raw RGB565), one
  display task, viewer count on the 7-segment display, CNN view (SW4).
  Switch map: SW0 software CNN, SW1 single SPI, SW2 software JPEG, SW3 caches
  off, SW4 CNN view, SW5 raw stream, SW13 LCD 25 MHz, SW14 stream off, SW15
  camera. Board testbench `scripts/board_test/board_test.py`: 27/27. Written
  to the QSPI flash.
- **OV5640 zoom**: 4 levels; only 1:1, 2:1 and 4:1 ISP scaling look clean.
- **LCD back to 50 MHz** (single clock).
- **Website camera stream**: FPGA sends camera frames to the ESP32, which
  JPEG-encodes and uploads them; the relay forwards them to viewers
  (`/api/watch`). ~7.6 fps, limited by the ESP32's encoder.
- **Hardware JPEG encoder** (`hdl/camera/jpeg_enc.sv`, `wb_camera` v1.1) and
  **quad SPI reads** (`wb_esp_spi` v2.4), so the ESP32 only forwards frames.
  Bit-exact against the Python model in simulation.

## 2. Hardware JPEG stream: two desync bugs

Symptom: with SW5 down (hardware JPEG) the website feed was garbage; SW5 up
was fine, SW1 made no difference. Frames pulled from DDR over JTAG decoded
as near-black or with impossible DC jumps.

| Cause | Fix |
|---|---|
| Length queue (4 entries) overflowed (`JPG_STATUS.LEN_OVF`): a lost length splits every later frame in the wrong place | `jpeg_drain()` restarts the encoder on LEN_OVF |
| **Output FIFO overflow:** the frame is flagged BAD, but `o_len` still counted the dropped bytes, so software read into the next frame and stayed out of step | **RTL** (`jpeg_enc.sv`): count words actually written (`fr_words`); report `o_done` two clocks after the last write; a bad frame's length = 4 × words written. Software also restarts the encoder after any BAD frame |

- New testbench case `+stall_clks=N` (`sim/jpeg_enc/tb_jpeg_enc.sv`): reads
  stop until the FIFO overflows; the BAD frame's length matches the FIFO and
  the next frame is exact. Camera simulation passes (44,065 scan bytes match).
- Bitstream rebuilt: WNS **+0.129 ns** (the earlier build was +0.001 ns; its
  critical paths are in the JPEG *decoder*, not the encoder).
- Board: 511 frames, 0 bad. `@state` now shows `jresync=`.

## 3. Cleanup

- Deleted Vitis components: `camera_app`, `ddr2_test`, `software_CNN`,
  `esp_screen_CNN`, `esp_screen_CNN_test`, `final_platform`,
  `esp_screen_test`, `esp_spi_test`, `lcd_platform`, `esp_test_standalone`,
  `lcd_test_standalone`. Kept: `ddr2_final_platform`, `final_application`,
  `flash_boot`. Untracked ones zipped to
  `../untracked_vitis_backup_2026-12-06.zip`. Not committed.
- `scripts/make_flash_mcs.tcl` / `make_flash_app_image.py` default to
  `final_application`.

## 4. Cloud video toward 25 fps (uploader submodule, pushed to `prod`)

- **Relay:** device window up to 12 (was 8), viewer window 6 (was 2).
  **Browser:** up to 12 frames in flight. Both work with old and new firmware.
- **Firmware:** 9 frame slots (was 6), 64-entry outbox (was 16; logs when
  full), 16 KB WebSocket buffer.
- **`env:esp32s3_idf`:** the same Arduino 2.0.17 code built as an ESP-IDF
  4.4.7 component, so `sdkconfig.defaults` can change lwIP/Wi-Fi settings
  (`CMakeLists.txt`, `src/CMakeLists.txt`, `src/idf_component.yml` for
  esp32-camera and littlefs). `env:esp32s3_n16r8` (prebuilt SDK) is kept.
- **Flashing without buttons:** Serial on the native USB port
  (`ARDUINO_USB_CDC_ON_BOOT=1`, TX timeout 0) and esptool 4.8.1 pinned for
  this environment (4.5.1 could not enter or leave download mode over
  USB-Serial/JTAG). Needs `intelhex` in PlatformIO's Python. Logs now
  appear on COM13.
- `components/tcp_transport`: a copy of the IDF component whose `ssl_read()`
  waits for the rest of a TLS record instead of failing.

**Results**

| Direction | Before | Now |
|---|---|---|
| FPGA → website (hardware JPEG, ~10 KB frames) | ~7.6 fps | **~22 fps** (220–226 frames / 10 s) |
| Website → FPGA, 5760-byte TCP window (ESP-IDF build) | 9–11 fps (browser JPEG) | same: 5.3 fps with 31 KB test frames |
| Website → FPGA, larger receive window | — | **fails**: incoming TCP data stalls > 10 s, then the link drops |

Ruled out for the stall: internal RAM (157 KB free throughout), PSRAM
network buffers, Wi-Fi block-ack/buffer counts, a lock deadlock. It happens
at 16 KB as well as 64 KB.

## 5. 12-07 morning: the "TCP window stall" was the USB console

- With SW15 down (Casey's idea) a 16 KB window passed once; the stall then
  showed up again, always right after the relay's 9 frames in flight. Each
  burst of late frames arrived ~0.9 s after a program opened COM13.
- Cause: `Serial.setTxTimeoutMs(0)` (added for USB flashing). In Arduino
  2.0.17 `HWCDC::write()` a 0 timeout wraps its retry counter, so with no
  host reading the port every print blocked until one appeared. The IDF's
  secondary USB log console blocked the same way. Fix: 1 ms timeout, no
  secondary USB console (IDF logs on UART0 only).
- First-frame failure: the ESP32's quad-read calibration ran while the FPGA
  was mid-frame and set FRAG. Calibration now waits for STATUS_IMAGE to
  clear. FPGA: `jpeg_header()` skips stale bytes up to the `JPEG` magic (a
  failed frame no longer desyncs the ones after it); failure messages name
  the stage and the SPI error flags; stale flags cleared before each frame.
- `board_test.py`: `JPEG_QUALITY=60` sends browser-sized frames.
- Pushed to `prod` (`1a8cf6b`): 32 KB receive / 16 KB send window.

| Website → FPGA (board test, no USB reader) | fps |
|---|---|
| q90, 31 KB frames | **14.5** (was 5.3) |
| q60/q75, 14 KB frames | **18.1–18.7** |
| q30, 9 KB frames | 18.6 |

Frame size no longer matters below ~14 KB: each frame is ~19 ms of SPI
(paced by the hardware JPEG decoder) + ~30 ms CNN, done one at a time.

## Open

- Website → FPGA above ~18.5 fps: overlap the CNN of one frame with the
  SPI receive of the next (or send the receipt before the CNN).
- Recheck the FPGA → website stream and the photo upload on the new firmware.
- Relay: frames left after a dead session keep the ESP32 "in use" until
  they drain; clear them.
- Heap assert (`multi_heap_free ... head != NULL`) seen once during a
  disconnect.
- Remove the temporary heap/TLS-wait logging; commit the FPGA-side work
  (encoder fix, app changes, cleanup) and update the QSPI flash.
