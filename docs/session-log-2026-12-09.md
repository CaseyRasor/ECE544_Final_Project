# Session log — 2026-12-09 (demo day): numbers checked, secrets scrubbed, teammate's stream changes merged

**Roles.** **Casey made the decisions in this session:**
- to check the timing and utilization figures and bring every README up to
  date before the demo;
- to scrub the leaked Wi-Fi credentials from the GitHub history now, and to
  add a repo-wide secrets rule to `.gitignore`;
- to merge the teammate's camera-stream changes on both the FPGA and the
  ESP32 side, and to make the stream's default JPEG quality 70%;
- the new phone-hotspot name and password; flashing the ESP32.

Claude (AI assistant) checked the reports, wrote the docs and the merge, ran
the builds and tests, rewrote and force-pushed the branch, and flashed the
ESP32 at Casey's request.

## 1. Timing and utilization checked

The bitstream in `ddr2_final_platform/hw`, the one inside
`mbc_wb_nexys4DDR.xsa` and `final_project.runs/impl_1` are byte-identical
(the 2026-12-06 22:05 build with the `jpeg_enc.sv` FIFO-overflow fix).

| | |
|---|---|
| WNS / WHS | **+0.129 ns** / +0.016 ns (worst path inside the CNN core, 150 MHz clock). The +0.001 ns remembered for it was the build before. |
| Slice LUTs | 48,222 / 63,400 (76.1%) |
| Registers | 41,589 / 126,800 (32.8%) |
| Slices | 15,052 / 15,850 (95.0%) |
| Block RAM tiles | 133 / 135 (98.5%) |
| DSP48E1 | 230 / 240 (95.8%) |
| Bonded IOB | 143 / 210 (68.1%) |
| On-chip power | 3.25 W (estimate) |

## 2. Documentation

- Root `README.md` rewritten around `final_application`: what the demo does,
  the switch and button map, the table above, cloud video and the
  `esp32s3_idf` firmware, JTAG loading, the board testbench, the removed
  Vitis apps, the app's memory size and a new open-items list.
- `docs/session-log-2026-12-07.md` (new); `docs/flash-boot.md` (default app
  `final_application`); `docs/camera-mode-plan.md` (status: on the board);
  the `final_application` and `flash_boot` Vitis READMEs.
- `PlatformIO/ESP32-standalone-cnn/README.md`: FPGA comparison now the 16×8
  core, 0.78 ms vs 32.3 ms (~41×, simulated cycle count).
- Uploader README (submodule): `esp32s3_idf`, wiring on Pmod JD, the camera
  stream, the quality slider and the drop-oldest queue.

## 3. Wi-Fi credentials leaked and scrubbed

Commit `25e1c0e` (pushed to `origin/lcd_speedup`, public repo) contained
`PlatformIO/ESP32-image-uploader.old/`, a 1,744-file leftover copy of the
uploader from before it became a submodule. It included `node_modules`,
`.pio` output and `include/secrets.h` with the home Wi-Fi and ESP32
access-point passwords. The uploader's own `.gitignore` only covers its own
folder, and the root `.gitignore` had no secrets rule, so `git add -A`
picked it up.

- `.gitignore`: repo-wide `secrets.*`, `*-secrets.*` (except
  `secrets.example.*`), `.env`; the `.old` folder, transcript exports and
  board-test output. Those files are untracked (`git rm --cached`) and stay
  on disk.
- History rewritten without the `.old` folder and the transcript, keeping
  authors, dates and messages: `25e1c0e` → `02ff4fc`, the teammate's
  `ce0748e` → `6ea3acd` (identical changes); Casey's blanking commit
  `23467bd` dropped (empty). Force-pushed with a lease on `23467bd`.
- GitHub still serves the old commits by hash until GitHub Support purges
  them. A local backup branch, `backup/lcd_speedup-before-scrub`, still
  holds them: delete it, never push it.
- Wi-Fi changed to a phone hotspot (`JV S25U`); `secrets.h` updated by
  Casey.

## 4. Teammate's camera-stream changes merged

Uploader PR #2 (`0a723cd`, `prod` `5fac046`, 2026-12-08):
- **Drop oldest:** when the upload to the relay falls behind, the ESP32 drops
  the oldest waiting frame, not the new one (queue depth 9, up to 11 PSRAM
  buffers; "evicted (oldest)" in the `[stream]` log).
- **Quality slider** on the watch page (5–95%, for everyone watching): relay
  packet `[8, q, 0]` → ESP32 → FPGA keep-alive `0x048QNNNN` (bits 16–22).

FPGA side: the teammate's `fpga/stream-quality.patch` was written against the
committed `final_application.c` and was merged by hand into the current one.
The three conflicts kept both sides: the `CAMJPEG` line keeps the LCD bands
and carries each frame's own quality; `@state` shows `jresync=` and `jq=`. A
new quality stops the encoder and starts it with new tables.

**Default quality 70%** (was 60): `STREAM_DEFAULT_QUALITY` in
`platformio.ini` and `CloudCamera.cpp`, `STREAM_QUALITY` in
`final_application.c` (used until the ESP32 sends one), and the slider's
start in `web/src/cameraStream.js`.

**PC app test** (`sim/camera/app_test`):
- It no longer built: the 12-07 four-buffer display queue uses
  `uxQueueMessagesWaiting`, which the FreeRTOS stand-in lacked. The host
  queue model now tells the queues apart by item size and holds up to 8
  buffers.
- Three jstream checks had been stale since the 12-06 encoder restart after a
  bad frame (exact table-write counts; `@state` ending in `jbad=1`). Checked
  on the pre-merge app: same 3 failures. Now relative.
- New step: a quality-30 keep-alive (`0x049E0001`). The encoder reloads its
  tables (luma DC reciprocal 2427; 6554 at the default 70), frames arrive
  labelled 30, none bad, `@state` shows `jq=30`.

| Check | Result |
|---|---|
| `final_application` (mb-gcc `-Wall -Wextra`) | builds, no warnings |
| App test, `final_application` | 6/6 scenarios |
| App test, `camera_app` | 3/3 scenarios |
| `esp32s3_idf` firmware | builds, no warnings in `src/` |
| Web unit tests | 13/13 |

The ESP32 was flashed over COM13 (twice: the merge, then the 70% default).
Boot log: `[stream] 11 frame buffers, queue depth 9 (drop oldest)`. At first
it fell back to its own access point because the hotspot was not visible
(an iPhone advertises it only with Personal Hotspot open; it needs
"Maximize Compatibility" for 2.4 GHz). Casey then reported everything
working.

## 5. QSPI flash updated

`scripts/make_flash_mcs.tcl` (Vivado batch) rebuilt `flash/flash_full.mcs`
from the current bitstream, `flash_boot` and today's `final_application`.
Programmed into the S25FL128S with `program_hw_cfgmem` (erase, program,
verify: successful, 1 min 30 s), then `boot_hw_device`. The board booted
from flash: `@state` shows `jq=70` and `jresync=`, the camera came up and the
live CNN ran.

## 6. Notes

- The live website (`prod`, deployed by Cloudflare) already had the slider.
  The page shows it only when the ESP32 reports a quality, so old firmware
  shows "fixed JPEG quality" instead. A relay connection from before a
  flash stays "live" with no frames until it times out.
- USB: the PC (Dell XPS 8930) has an Intel USB 3.0 controller (ESP32 on it)
  and an ASMedia USB 3.1 Gen 2 controller (Nexys A7 on it), no USB4. Both
  boards are USB 2.0 devices. Windows does not measure per-port current;
  use an inline USB meter, or the barrel jack (JP3) if the Nexys browns out.

## 7. Software vs hardware CNN, measured

`final_application` with SW0 up, one photo (dog, PASS), console on COM12:

- Software CNN on the MicroBlaze: **3,144.7 ms** (input LUT 9.3, first conv 238.4, depthwise 992.1, pointwise 1,903.8, pool + FC 1.1 ms).
- Hardware CNN: 116,974 cycles = **0.78 ms**, the same count as the RTL simulation. The console reports the hardware 3,945x faster.
- Scores identical (`-18 -25 65 22`).

## Open

- Uploader changes (70% default, README) are uncommitted in the submodule:
  push them to `prod` before pointing the parent repo at them.
- Ask GitHub Support to purge `25e1c0e`, `ce0748e`, `23467bd`; delete
  `backup/lcd_speedup-before-scrub`.
- From earlier: website → FPGA video limited to ~18.5 fps (one frame at a
  time); occasional relay link drop; heap assert seen once on a disconnect.
