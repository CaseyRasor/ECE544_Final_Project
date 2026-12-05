# Session log — 2026-12-03 night / 2026-12-04: flash boot with the software CNN

**Roles.** **Casey did the design work and made the decisions in this session:**
- boot the most up-to-date application, `software_CNN` (hardware **and**
  software CNN on one switch), from the QSPI flash;
- all Vitis builds of `software_CNN` and `flash_boot`, programming the flash
  and testing on the board; Casey found the blank-screen failure on the board;
- the camera wiring plan with the six wire colours on hand;
- the question of whether the application could run from BRAM without the
  hardware CNN, which led to the size analysis below.

Claude (AI assistant) wrote the low-level code to Casey's direction: the
script change and the bootloader fix. Claude also diagnosed the boot failure
over JTAG and produced the size and wiring tables.

The camera work from earlier the same night is in
[session-log-2026-12-03-camera.md](session-log-2026-12-03-camera.md).

## 1. Flash boots the software-CNN app

- `scripts/make_flash_mcs.tcl` now builds the flash image from
  `software_CNN/build/software_CNN.elf` by default (it was `ddr2_test`). The
  bootloader is independent of the application, so `flash_boot` needed no
  change for this.
- The image is 559,942 bytes (was ~75 KB); the flash app region holds 8 MB.

## 2. Two failures, and the fixes

**Script: "updatemem failed".** The script was sourced from the Vivado GUI's
Tcl console. updatemem started, wrote its log header and stopped without a
message. The same command, run from a terminal, worked with the same inputs.
Running the script in batch mode produced every file:
```
vivado -mode batch -nojournal -nolog -source scripts/make_flash_mcs.tcl
```

**Board: blank screen after programming.** Diagnosed over JTAG (`xsdb`),
without reprogramming anything:

| Check | Result |
|---|---|
| Where is the CPU? | PC `0x4bc`: the bootloader's `halt()` (error stop) |
| Which error? | caller `main`, message "flash read error (header)" |
| Is the flash image good? | Yes: read back over JTAG, header "BOOT", version 1, 559,942 bytes |
| QSPI registers at the failure | SR `0x417`: CMD_ERR set, bytes left in the TX FIFO |

**Cause:** for every transfer the bootloader resets the QSPI FIFOs and then
writes the command bytes. The FIFO reset crosses into the 50 MHz SPI clock
domain and takes a few clocks. Bytes written before it completes are lost, so
the core takes the address byte as the command and raises CMD_ERR. Behind the
old AXI SmartConnect, every register access was slow enough to hide this; the
AXI Interconnect that replaced it (2026-12-03) is fast enough to hit it. So
`ddr2_test` would have failed the same way: the app change only coincided
with it.

**Fix** (`sw/apps/flash_bootloader.c`): `qspi_settle()` waits until both
FIFOs read empty after a reset (and after the core's software reset), and
`qspi_xfer()` checks the TX FIFO count before it starts a transfer.

**Verified:** the rebuilt `flash_boot` (14.5 KB, all in local BRAM, no
warnings) was loaded over JTAG. It read the application from flash and
started it: the CPU ran from DDR2 (`0x8800_baac`). The flash images were then
regenerated; `flash_full.mcs` is needed because the bootloader is part of the
bitstream.

The long-standing "blank screen after a cold power-on" may be the same bug.
It needs a retest.

## 3. Camera wiring (six colours)

Red 3.3V, black GND, white D0-D3 (JC top row), green D4-D7 (JC bottom row),
yellow VSYNC/HREF/XCLK/PCLK, blue SIOC/SIOD/RESET/PWDN. Both Pmods' VCC and
GND go to perf-board rails, then one short wire each to the camera. Full pin
table: [camera-mode-plan.md](camera-mode-plan.md).

## 4. Could the application run from BRAM?

No, with or without the hardware CNN:

| App | Code + constants | Zeroed RAM | Total |
|---|---|---|---|
| `ddr2_test` (hardware CNN) | 73 KB | 335 KB | 408 KB |
| `software_CNN` | 559 KB | 515 KB | 1,075 KB |
| `camera_app` | 574 KB | 515 KB | 1,090 KB |

- The XC7A100T has 135 BRAM tiles: 540 KB at most as 32-bit memory. MicroBlaze
  local memory must be a power of two: 512 KB (128 tiles) at most.
- Largest items in `software_CNN`: self-test images 240 KB, software CNN
  weights and tables 230 KB, frame buffer 200 KB, activation buffers 128 KB,
  the two 128×128 inputs 96 KB, FreeRTOS heap 64 KB, code ~90 KB.
- A software-only build without the test images and frame buffer is still
  about 500 KB: all 128 tiles of a 512 KB local memory, leaving too few for
  the LCD, ESP32 link and camera FIFOs.
- The hardware-CNN app alone would fit in 256 KB (64 tiles) without the frame
  buffer, but the CNN itself needs 102 tiles.

DDR2 with the 8 KB caches stays the right place for the program.

## Open

- Program `flash/flash_full.mcs` (with the fixed bootloader), then test PROG
  and a cold power-on.
- Commit the camera work, the script default and the bootloader fix (local
  branch `camera`, not pushed).
