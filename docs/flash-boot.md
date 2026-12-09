# Standalone boot from QSPI flash

With the flash programmed, the Nexys A7 runs the image classifier as soon as it
powers on: no PC, no Vivado and no Vitis. Any USB power source or the barrel
jack is enough.

Normal development doesn't change. You can still build the FreeRTOS app and
run or debug it over JTAG from Vitis. Loading over JTAG replaces the flash
contents in the FPGA until the next power cycle; it doesn't erase the flash.

## How it works

```
Power on
 └─ FPGA configures itself from the QSPI flash (JP1 = QSPI)
     ├─ the bitstream's local BRAM already holds the bootloader
     └─ MicroBlaze is held in reset until the MIG has calibrated DDR2
         └─ bootloader (flash_boot, standalone, in local BRAM)
             ├─ reads the application image from flash 0x0080_0000
             ├─ checks its header and CRC-32s, copies it into DDR2
             └─ writes the app's vectors and jumps to it
                 └─ the FreeRTOS app (final_application) runs as it does from Vitis
```

There are two programs, each built on its own Vitis domain:

| | Bootloader `flash_boot` | Application `final_application` |
|---|---|---|
| Source | `sw/apps/flash_bootloader.c` | `sw/apps/final_application.c`, the demo (or any DDR2 FreeRTOS app) |
| Vitis domain | **standalone** | **FreeRTOS** |
| Runs from | 32 KB local BRAM, merged into the bitstream | DDR2 (`0x8800_0000`) |
| Stored in flash | inside the bitstream, at `0x0` | app image, at `0x0080_0000` |

The bootloader can't be a FreeRTOS app. It has to fit in local BRAM and run
before anything is in DDR2, and it has to hand the processor over cleanly to
the app's own FreeRTOS.

### Flash layout (S25FL128S, 16 MB)

| Address | Contents |
|---|---|
| `0x0000_0000` | Bitstream with the bootloader (compressed, under 3.8 MB) |
| `0x0080_0000` | Application image (about 370 KB for `final_application`; up to 8 MB) |
| rest | unused (erased) |

### Hardware it relies on

| Part | Setting |
|---|---|
| AXI Quad SPI (`axi_quad_spi_0` in `mbc_wb_embsys.bd`) | `0x44A0_0000`, Quad mode, Spansion, AXI4-Lite (no XIP, no performance mode), FIFO 256, **STARTUP primitive inside the IP** |
| SPI clock | `ext_spi_clk` = block-design port `spi_clk` = `clk_wiz_0/clk_out3`, **50 MHz**. The frequency ratio is fixed at 2, so the flash runs at 25 MHz |
| Pins | `QSPI_DQ[3:0]` (K17, K18, L14, M14) and `QSPI_CSN` (L13) in `constraints/mbc_wb_nexys4DDR_lcd.xdc`. SCK is the configuration clock pin (CCLK), driven through STARTUPE2, so it has no pin constraint |
| Top level | `hdl/mbc_wb_nexys4DDR.sv`: one IOBUF per data line and chip select, because the block design is instantiated directly and its SPI signals come out as `_i/_o/_t` |
| Bitstream | `CONFIG_MODE SPIx4`, `SPI_BUSWIDTH 4`, `CONFIGRATE 33`, `COMPRESS TRUE` (top of the XDC) |
| Board | Mode jumper **JP1 = QSPI** for flash boot (JTAG still works in that position) |

### Image format

`scripts/make_flash_app_image.py` builds the application image from the ELF's
loadable segments. Everything is little endian:

| Offset | Field |
|---|---|
| `0x00` | magic `"BOOT"` |
| `0x04` | version `1` |
| `0x08` | entry point (`0x0`, the app's reset vector) |
| `0x0C` | number of segments (at most 8) |
| `0x10` | total image size, header included |
| `0x14` | CRC-32 of bytes `0x00–0x13` plus the segment table |
| `0x18` | segment table: `{ load address, file size, memory size, data offset, CRC-32 }` × n |
| … | segment data |

The bootloader checks every segment before loading any of them. A segment may
only target the vectors (`0x00–0x4F`) or DDR2. It zeroes each segment's
`memory size − file size` tail and checks each segment's CRC after copying.
If anything fails, it prints the reason on the UART and stops rather than
jumping.

## One-time setup

Do this once, and again whenever the block design changes.

### 1. Vivado: build the hardware
1. Open `final_project.xpr` and run *Generate Bitstream*.
2. Run *File → Export → Export Hardware*, including the bitstream, to `mbc_wb_nexys4DDR.xsa`.

Keep `final_project.runs/impl_1/mbc_wb_nexys4DDR.bit` and `.mmi`. The flash
script reads both.

### 2. Vitis: platform with two domains
1. Select the platform (`ddr2_final_platform`) and use **Update Hardware Specification** with the new `.xsa`.
2. Add a **standalone** domain on `microblaze_0`. Keep the existing `freertos_microblaze_0` domain.
3. Build the platform.

### 3. Vitis: the bootloader app
1. Create an *Empty Application* named **`flash_boot`** on the **standalone** domain. The script expects `flash_boot/build/flash_boot.elf`; to use another name, see *Script options*.
2. In `flash_boot/src/UserConfig.cmake`, add the source `../../sw/apps/flash_bootloader.c`.
3. In the same file, point the linker at the bootloader's script. Every section has to be in local BRAM, not DDR2:
   ```cmake
   set(USER_LINKER_SCRIPT "${CMAKE_SOURCE_DIR}/../../sw/apps/flash_bootloader_lscript.ld")
   ```
   Don't paste the script into `flash_boot/src/lscript.ld` instead: the Vitis IDE regenerates that file (for example when it reloads `UserConfig.cmake`), which silently puts the bootloader back in DDR2.
4. Set `USER_COMPILE_OPTIMIZATION_LEVEL` to `-Os` and build. The `.elf` must fit in the 32 KB local memory; the linker fails if it doesn't (the current bootloader is about 12 KB).
5. Check that the build output's memory map (or `mb-objdump -h flash_boot.elf`) puts `.text` below `0x8000`, not at `0x8800_0000`.

### 4. Vitis: the application
Rebuild `final_application` (FreeRTOS domain) against the updated platform, as usual.

### 5. Check the bootloader over JTAG (recommended)
Program the new bitstream and run `flash_boot` from Vitis, with a terminal
open on the USB-UART at 115200 baud. With nothing in flash yet, you should see:

```
[boot] QSPI flash bootloader
[boot] flash JEDEC ID 01 20 18
[boot] FAILED: no application image in flash (bad magic)
```

That failure is expected, and the ID line shows the flash link works.
`01 20 18` is the S25FL128S; other board revisions may show another ID. If it
prints `no response from the QSPI flash` instead, see *Troubleshooting*.

### 6. Build the flash files
In the Vivado Tcl console (the script finds the project folder from its own location, so the console's current directory does not matter; give the full path if the console is not in the project folder):

```tcl
cd C:/Users/casey/Vivado/final_project
source scripts/make_flash_mcs.tcl
```

Or from a shell: `vivado -mode batch -source scripts/make_flash_mcs.tcl`.

The script writes, in `flash/`:

| File | What it is |
|---|---|
| `mbc_wb_nexys4DDR_boot.bit` | The bitstream with the bootloader in local BRAM (`updatemem`) |
| `app_image.bin` | The application image |
| `flash_full.mcs` | Bitstream at `0x0` plus app at `0x0080_0000`: **program this the first time** |
| `flash_app_only.mcs` | App only: for application updates |

### 7. Program the flash
1. Vivado → *Open Hardware Manager* → *Open Target* → *Auto Connect*.
2. Right-click the FPGA (`xc7a100t_0`) → **Add Configuration Memory Device**.
3. Choose **`s25fl128sxxxxxx0-spi-x1_x2_x4`**. Check the part marking on the board's flash chip; newer board revisions may use a different part.
4. When asked, program it with **`flash/flash_full.mcs`**. Leave *Erase*, *Program* and *Verify* ticked. This takes about a minute.
5. Set **JP1 to QSPI** and power-cycle the board, or press PROG.

The UART shows the `[boot]` lines, then the app's own start-up output, and
the LCD comes up. After a power cycle the terminal misses those lines, because the
USB-UART's COM port only reappears once the board is powered and the boot is over;
press PROG to watch a boot.

Restart with **PROG** or a power cycle, not CPU RESET. CPU RESET jumps straight back
into the copy of the app already in DDR2, skipping the bootloader, so variables with
initial values aren't reloaded. The ESP32 can send images straight away.

## Updating

| What changed | Rebuild | Program |
|---|---|---|
| Application code only (`sw/apps/…`, drivers) | `final_application` in Vitis, then `source scripts/make_flash_mcs.tcl` | `flash_app_only.mcs` |
| Bootloader (`flash_bootloader.c`) | `flash_boot` in Vitis, then the script | `flash_full.mcs` |
| HDL, constraints or block design | Full setup steps 1–4, then the script | `flash_full.mcs` |

To program `flash_app_only.mcs`, right-click the configuration memory →
*Program Configuration Memory Device* and pick the `.mcs`. Keep the erase
option on **Configuration File Only** (Vivado's default), so only the app's
sectors are erased and the bitstream stays. *Entire Configuration Memory
Device* would erase the bitstream too.

When an address map, BRAM or memory change touches the bootloader's
assumptions (QSPI base `0x44A0_0000`, local BRAM `0x0–0x7FFF`, DDR2
`0x8800_0000`, 128 MB), update the constants at the top of
`flash_bootloader.c` and the checks in `make_flash_app_image.py` together.
The app offset `0x0080_0000` is in three places: `FLASH_APP_OFFSET` in the
bootloader, `app_offset` in `make_flash_mcs.tcl`, and `MAX_IMAGE` in
`make_flash_app_image.py` (the space left after it).

To go back to JTAG-only use, move JP1 back to JTAG. Nothing needs erasing.

## Script options

`scripts/make_flash_mcs.tcl` uses `flash_boot/build/flash_boot.elf` and
`final_application/build/final_application.elf` by default (since 2026-12-06; before that `software_CNN`, and `ddr2_test` until 2026-12-03). To use other ELFs:

```tcl
set flash_boot_elf C:/path/to/bootloader.elf
set flash_app_elf  C:/path/to/app.elf
source scripts/make_flash_mcs.tcl
```

or `vivado -mode batch -source scripts/make_flash_mcs.tcl -tclargs boot.elf app.elf`.

`scripts/make_flash_app_image.py` can be run on its own:
`python scripts/make_flash_app_image.py final_application/build/final_application.elf flash/app_image.bin`.
It prints each segment and refuses ELFs the bootloader would reject.

The script needs `updatemem` (part of Vivado) and Python 3 on `PATH`.

## Troubleshooting

| Symptom | Likely cause |
|---|---|
| Script: `updatemem` reports the ELF *is mapped to address range [88000000:…]* | The bootloader was linked into DDR2. Set `USER_LINKER_SCRIPT` as in setup step 3 and rebuild `flash_boot`. (It still runs over JTAG in that state, because Vitis loads it into DDR2, but it can't be merged into the bitstream.) |
| Boots after PROG, but not after a power cycle (blank screen) | Seen on this board, not yet resolved. Check the DONE LED after power-on. **Off:** the FPGA didn't configure. Retry with Vivado Hardware Manager and Vitis disconnected, or powered from a USB charger, since a connected `hw_server` can interrupt configuration at power-up. **On:** open the terminal and try an ESP32 upload; if the app answers, only the LCD failed on the cold start (start-up timing). No `[boot]` output is visible after a power cycle either way: the USB-UART's COM port only reappears after the boot has finished. |
| Nothing on the UART after power-on; DONE LED off | Bitstream not loaded from flash. Check JP1 = QSPI, that `flash_full.mcs` was programmed and verified, and that the configuration memory part matches the board's chip |
| DONE LED on, no `[boot]` output | The bitstream doesn't contain the bootloader. Program `flash_full.mcs`, not the plain `.bit` from `impl_1`. Also check the terminal is set to 115200 baud |
| `flash read error (header)` right after the JEDEC ID | Fixed 2026-12-03 in `flash_bootloader.c`. Bytes written to the QSPI TX FIFO straight after a FIFO reset were lost (the reset crosses into the 50 MHz SPI clock domain), so the address byte was taken as the command (status CMD_ERR). It appeared when the SmartConnect was replaced with the faster AXI Interconnect. The bootloader now waits for the FIFOs to empty after a reset and checks the TX FIFO count before each transfer. Rebuild `flash_boot` and program `flash_full.mcs` |
| `no response from the QSPI flash` | Flash link problem: check the AXI Quad SPI settings, that STARTUP is enabled, that `spi_clk` is connected, the IOBUFs in the top level, and the QSPI pins in the XDC |
| `no application image in flash (bad magic)` | The app region is empty or at the wrong offset: program `flash_full.mcs` or `flash_app_only.mcs` |
| `header CRC mismatch` / `segment CRC mismatch` | Flash contents corrupt or partly written: reprogram with *Verify* ticked. If it keeps happening, the flash link may be marginal; the SPI clock is 25 MHz and could be lowered |
| `segment load address outside vectors / DDR2` | The ELF isn't a DDR2 app (for example a standalone app linked into BRAM). The script reports this too |
| `[boot] starting application`, then nothing | The app was built for different hardware. Rebuild it against the platform from the same `.xsa` as the bitstream |
| The Tcl console reports `updatemem failed`, but updatemem printed no error | Seen 2026-12-03 when the script was sourced from the Vivado GUI (the same command worked from a terminal). Run it in batch mode from the project folder: `vivado -mode batch -nojournal -nolog -source scripts/make_flash_mcs.tcl` |
| Blank screen, no UART output to go on | Check over JTAG with `xsdb`: `connect`, `targets -set -filter {name =~ "MicroBlaze #0*"}`, `stop`, `rrd pc`. A PC below `0x8000` means the CPU is still in the bootloader; a breakpoint on `halt` (`bpadd -addr <halt address from mb-nm>`) followed by `rrd r5` gives the address of the error message. `con` resumes |
| Vitis/JTAG runs fine but flash boot doesn't | The app in flash is old: rerun the script after every rebuild and program the new `.mcs` |

## Files

| File | Role |
|---|---|
| `sw/apps/flash_bootloader.c` | Bootloader (standalone): AXI Quad SPI driver, image checks, load and jump |
| `sw/apps/flash_bootloader_lscript.ld` | Bootloader linker script: everything in local BRAM |
| `scripts/make_flash_app_image.py` | ELF → application image |
| `scripts/make_flash_mcs.tcl` | Bootloader into the bitstream (`updatemem`), then `.mcs` files (`write_cfgmem`) |
| `hdl/mbc_wb_nexys4DDR.sv` | QSPI ports, IOBUFs, 50 MHz `spi_clk` |
| `constraints/mbc_wb_nexys4DDR_lcd.xdc` | QSPI pins and flash-configuration bitstream settings |
| `flash/` | Generated output (not source) |
