# Session log — 2026-11-28

**Roles.** Casey did the design work and made every decision: integrating the teammate's
Wi-Fi uploader, booting standalone from flash with a bootloader, the AXI Quad SPI block
design and clocking, the bring-up order, and all Vivado/Vitis/PlatformIO builds and board
tests. Claude (AI assistant) wrote the low-level code and scripts under Casey's direction,
checked them offline, and diagnosed build problems.

## Decisions (Casey)
- Use the teammate's `ESP32-image-uploader` for Wi-Fi input; move it to `PlatformIO/`.
- Keep the teammate's Feather ESP32 V2 setup and add one for our ESP32-S3 N16R8 next to it.
  Keep his Arduino framework.
- Accept 24-bit (RGB888) images on the FPGA.
- Boot standalone: bitstream plus a bootloader in local BRAM, with the app in flash, copied to DDR2.
- Add an AXI Quad SPI to the block design (quad, Spansion, STARTUP inside the IP), with a
  50 MHz `clk_out3` for its SPI clock (flash at 25 MHz).

## Results
| Item | Result |
|---|---|
| Uploader on ESP32-S3 (`esp32s3_n16r8`) | Builds (845 KB of 4 MB); uploads work on the board |
| RGB888 receiver | Compiles cleanly; 24-bit not yet confirmed on the board |
| Bitstream with Quad SPI | WNS **+0.064 ns**, STARTUPE2 in place |
| Bootloader over JTAG | Flash ID `01 20 18` (S25FL128S); "no image" as expected |
| Flash image | Bootloader 12 KB in BRAM; bitstream 3.19 MB at 0x0; app 60,902 B at 0x80_0000 (`.mcs` checked byte for byte) |
| Boot from flash | **Works after PROG.** A cold power-on leaves a blank screen until PROG |

## Code changes (by Claude, at Casey's direction)
- `PlatformIO/ESP32-image-uploader` (separate repo): `env:esp32s3_n16r8`, `partitions_16MB.csv`,
  `default_envs` (Feather stays the default), README.
- `sw/apps/test_mbwb_esp_image_freertos.c`: teammate's RGB888 patch merged by hand (it no
  longer applied): depth byte in the mailbox, 960-byte rows, raw RGB888 into the CNN, `0x0008` status bit.
- `hdl/mbc_wb_nexys4DDR.sv`: QSPI ports and IOBUFs, `spi_clk`. XDC: QSPI pins, SPIx4, 33 MHz, compression.
- New: `sw/apps/flash_bootloader.c` (checks CRCs, copies the app to DDR2, jumps) and
  `flash_bootloader_lscript.ld`; `scripts/make_flash_app_image.py`; `scripts/make_flash_mcs.tcl`.
- Docs: `docs/flash-boot.md`, `README.md` brought up to date.

## Issues found
- Vitis regenerates `flash_boot/src/lscript.ld`, which put the bootloader back in DDR2.
  Fixed by pointing `USER_LINKER_SCRIPT` at `sw/apps/flash_bootloader_lscript.ld`.
- `updatemem` reports success even when it fails; the script now checks its output file.
- `bash` in PowerShell is the WSL launcher; run the uploader's scripts through Git Bash.
- CPU RESET skips the bootloader, so the app's initialized variables aren't reloaded. Use PROG or a power cycle.

## Next
- Cold power-on: check the DONE LED. If it's off, retry with Vivado/Vitis disconnected or on a
  USB charger. If it's on, test with an ESP32 upload (possibly LCD start-up timing).
- Confirm 24-bit uploads on the board.
- Decide how to track `ESP32-image-uploader` (submodule or ignore); send the teammate the S3 changes.
- Still open from 11-27: CNN self-test expectations, local-only submodule pointer, LCD redraw options.
- Nothing committed today.
