# MobileNet integration and validation

The CNN RTL, fixed-profile compiler, real-image fixtures and self-checking
testbench are in the `Verilog-MobileNet` submodule. See its
[implementation contract](../Verilog-MobileNet/docs/rtl-implementation.md).
The main project instantiates `wb_cnn` in Wishbone region 5 at **0x80050000**.
`wb_irq3` connects to interrupt-controller input **6**, configured level-high.
Existing interrupt inputs keep their prior sensitivity. Processor RAM remains
256 KiB. The quantization table uses LUT ROM to conserve BRAM.

## Measured hardware acceptance

The complete XC7A100T-CSG324-1 system, including the existing peripherals and
256 KiB MicroBlaze RAM, was synthesized, placed, routed and exported with
Vivado 2026.1. The retained-request Wishbone mux and bridge STALL connection
are included in this build.

| Routed resource/check | Result |
| --- | --- |
| Slice LUTs | 8,330 / 63,400 (13.14%) |
| Slice registers | 4,626 / 126,800 (3.65%) |
| BRAM tiles | 130.5 / 135 (96.67%) |
| DSPs | 4 / 240 (1.67%) |
| Worst setup slack at 100 MHz | +0.142 ns |
| Worst hold slack | +0.030 ns |

BRAM is the limiting resource: 4.5 tiles remain. The immutable weight/bias ROM
uses 54 tiles with both read ports sharing the same storage. Retraining requires
regenerating the ROM and rebuilding the bitstream. Reports and source/artifact
hashes are preserved in [validation/cnn](validation/cnn/).

The connected Nexys A7 passed the autonomous FreeRTOS test on 2026-11-21:
all five images in both polling and interrupt modes matched the TFLite scores
and argmax, each used 17,938,797 core cycles, and exactly five CNN interrupts
were delivered. Full ROM readback CRC32 matched 0xc184bf5f. See the
[board transcript](validation/cnn/board_results.txt) and
[firmware hashes](validation/cnn/firmware.json). Direct JTAG reads also confirmed
ID 0x434e4e33, STATUS 0x8 (MODEL_VALID, idle), IRQ enable/status zero, ERROR zero,
class 3, and final scores [-71, -58, -35, 15]; see the
[register transcript](validation/cnn/board_registers.txt).

## Repeat the simulation

```powershell
Verilog-MobileNet/.venv/Scripts/python Verilog-MobileNet/tools/compile_hardware.py
powershell -NoProfile -ExecutionPolicy Bypass -File Verilog-MobileNet/sim/run.ps1 -VivadoBin E:/AMDDesignTools/2026.1/Vivado/bin
```

Default fixtures are the supplied raw image and bundled held-out CIFAR bird,
cat, dog and horse photographs. All **115,460 intermediate tensor bytes per
image**, all four final scores, constant readback and relevant Wishbone/IRQ
behavior are checked. Both ports of the physical banked ROM are separately
checked against every word; long image regressions use the cycle-equivalent
ROM model described in the submodule documentation. The final pipeline takes **17,938,797 core cycles** per
image in xsim (179.388 ms at 100 MHz), excluding host loading and readback.
This small regression corpus does not establish hardware classification accuracy.

The existing LCD/subsystem and 14-case ESP UART regressions also pass. Set
`VIVADO_BIN` before using their batch scripts. The subsystem test now checks the
CNN ID in region 5, delayed responses while the master address advances,
queued requests under STALL, and error responses in free regions 6 and 7.
The mux retains each accepted request until ACK and drives bridge STALL;
this is necessary because the actual bridge can advance its address before ACK.

## Build hardware

Vivado/Vitis 2026.1 were found at `E:/AMDDesignTools/2026.1`. The installed
Digilent board definition is Nexys A7-100T 1.2; the source IP was regenerated
against it. UART Lite uses its explicit custom interface and the repository XDC
supplies the pin constraints. The custom AXI/Wishbone bridge remains an external
IP dependency.

Vivado's IP upgrade tools fail on spaces in this workspace path. The validation
build used a temporary `subst` drive, which can be recreated as follows when R:
is free:

```powershell
subst R: 'D:\Git Repos\ECE544_Final_Project'
$env:MBC_WB_IP_REPO='E:/ECE_544/mbc_wb-v2.0.0/ip_repo'
$env:MBC_BOARD_REPO='C:/Users/devib/AppData/Roaming/Xilinx/Vivado/2022.2/xhub/board_store/xilinx_board_store/XilinxBoardStore/Vivado/2022.2/boards/Digilent'
& E:/AMDDesignTools/2026.1/Vivado/bin/vivado.bat -mode batch -source R:/scripts/cnn_system.tcl
```

Adjust these installation paths on another machine. This creates an isolated
project under `build/system` with copied/rebased IP sources; it does not require
editing generated IP outside the workspace. `scripts/cnn_rebuild.tcl` reuses
that project after RTL edits. Reports, checkpoints and the hardware export are
under `build/system`. A timing-acceptance record binds the accepted sources,
bitstream and XSA hashes; the board test rejects a changed or unaccepted build.

## FreeRTOS and JTAG test

The autonomous application is `sw/apps/test_mbwb_cnn_freertos.c`; its MMIO
header is `sw/mbc_wb_drivers/include/MBWB_CNN.h`. Vitis 2026.1 calls the OS
`freertos`. Generate fixtures first, then build with:

```powershell
$env:CNN_VITIS_WORKSPACE='R:/build/vitis_cnn_autonomous'
& E:/AMDDesignTools/2026.1/Vitis/bin/vitis.bat -s R:/scripts/build_cnn_freertos.py
```

The script creates or refreshes the selected workspace (default
`build/vitis_cnn_test`), generates its BSP from the combined XSA, and builds
`cnn_test.elf`. The validated build uses **172,584 bytes** of text/data/bss,
including five raw test images and their expected int8 scores. The application
contains no second model copy. It computes CRC32 over all 219,592 built-in ROM
bytes through MMIO and compares it with **0xc184bf5f**. It then loads and reads
back each image, runs all five in polling mode and all five in interrupt mode,
and verifies scores, lowest-index argmax, cycles and interrupt delivery count.
The ISR clears the peripheral's level interrupt and wakes the task through a
FreeRTOS notification. Results are retained in `cnn_test_report`; the test task
suspends after publishing completion.

The board script programs volatile FPGA configuration, resets/downloads the
MicroBlaze ELF, and lets FreeRTOS run the complete sequence autonomously. It
then halts the CPU and independently compares the report with the generated
TFLite goldens. This avoids debugger mailbox writes between inferences.
It writes `build/board_results.txt`. The register script additionally reads
CNN control registers and scores directly through JTAG.

```powershell
$env:CNN_ELF='R:/build/vitis_cnn_autonomous/cnn_test/build/cnn_test.elf'
# Obtain cnn_test_report whenever recompilation changes its address.
& E:/AMDDesignTools/2026.1/gnu/microblaze/nt/bin/mb-nm.exe $env:CNN_ELF | Select-String cnn_test_report
$env:CNN_REPORT='0x00018fa0' # Example only: use the current nm result.
# Start hw_server if it is not already listening on TCP port 3121.
& E:/AMDDesignTools/2026.1/Vitis/bin/xsdb.bat R:/scripts/cnn_board_test.tcl
& E:/AMDDesignTools/2026.1/Vitis/bin/xsdb.bat R:/scripts/cnn_read_registers.tcl
```

This programs RAM/FPGA configuration for the test; it does not program board
flash. For application use, the same driver/MMIO interface can load images from
the ESP32. The existing ESP32 text bridge still needs a binary image transport
protocol before it can provide that application workflow.
