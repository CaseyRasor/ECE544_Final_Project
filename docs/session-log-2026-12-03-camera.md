# Session log — 2026-12-03 (night): OV5640 camera mode

**Roles.** **Casey did the design work for the camera mode:**
- the camera-mode concept: live view on the LCD, one button to capture and
  classify, the result screen, then back to live view;
- the architecture: the camera goes on the FPGA (Pmods JC/JD), not on the
  ESP32, because the project is about what the FPGA can do;
- the system-level prerequisite of freeing FPGA resources first (the
  SmartConnect swap) before adding the camera;
- the controls: SW15 camera mode, BTNC capture, BTNU back to live view;
- approving the plan (peripheral, driver, app) and setting the method:
  compile and simulate each part before moving to the next;
- choosing and researching the hardware (Waveshare OV5640 board (B)) and
  collecting its documentation (`camera_datasheets/`), and the PWDN resistor
  check before wiring.

Claude (AI assistant) wrote the low-level code to Casey's design: the
SystemVerilog, the C driver and app, the testbenches and models. Claude also
ran the simulations and builds listed below. The camera had not arrived, so
nothing here has been on the board.

## What was built

| Part | Files |
|---|---|
| Peripheral (Wishbone region 6, `0x8006_0000`, ID "CAM5") | `hdl/camera/wb_camera.sv`, `cam_dvp_rx.sv`, `cam_sccb.sv`, `cam_testpattern.sv` |
| Hooks in the existing design | `wb_lcd.sv` (external pixel port into the LCD FIFO), `wb_esp_spi.sv` (`CTRL.DS_OWN`: the camera feeds the downscaler), `wb_mux.sv`, `wb_subsystem.sv`, `mbc_wb_nexys4DDR.sv`, `mbc_wb_nexys4DDR_lcd.xdc` (JC/JD pins) |
| Driver | `MBWB_CAM.h/.c`, `MBWB_CAM_OV5640.c`, register map in `MBWB_HW.h` |
| App | `sw/apps/test_mbwb_camera_freertos.c` (the software-CNN app plus camera mode), Vitis component `camera_app/` |
| Tests | `sim/camera/` (HDL testbench + OV5640 model, driver test, app test), camera checks added to `sim/tb_wb_lcd.sv` |

Design details and the bring-up checklist are in
[camera-mode-plan.md](camera-mode-plan.md) ("What was built").

## Verification

| Check | Result |
|---|---|
| `sim/camera/run_sim_camera.bat` (13 tests against the OV5640 model) | TEST PASSED; full 320×320 frame into the downscaler, 12,288 CNN words, 0 errors |
| `sim/esp32_spi/run_sim_esp_spi.bat` (regression after the `DS_OWN` change) | TEST PASSED |
| `sim/run_sim.bat` (system, with camera wiring checks) | TEST PASSED; camera ID, 6 live-view frames to the LCD, capture into the downscaler (192 words) |
| `sim/camera/drv_test` (drivers on the PC, register model) | PASSED; 25.1 / 24.6 / 24.1 / 23.4 / 22.0 fps at zoom 0-4 with 116 µs lines |
| `sim/camera/app_test` (whole app on the PC: camera, no camera, no peripheral) | all 3 PASSED |
| `camera_app` built with the Vitis builder (`empyro build_app`) | 0 warnings; text 574,296 B |
| `wb_camera` out-of-context synthesis, xc7a100t, 100 MHz | 624 LUTs, 928 FFs, 1 BRAM36, 0 DSP; WNS +3.7 ns |

Bugs found by the simulations and fixed:
- The capture reports done when the camera's last pixel arrives; the downscaler emits its last word ~8 clocks later. The app read DSCOUNT straight away and could reject a good capture. It now re-reads the count (up to 100 times); the system testbench and the app's PC model cover this.
- `LASTSIZE` reported a height of 0: the line counter was already cleared when the frame start was seen (`cur_lines` register added).
- The SCCB model counted the START condition's SCL fall as a data bit (testbench bug).

## Not done / for Casey

- Add the four `hdl/camera/*.sv` files to the Vivado project and build. Not done here; the `.xpr` is not edited by Claude.
- Measure camera header pin 18 (PWDN) to GND before wiring.
- LCD SPI at 50 MHz has never been tried on this module; SW2 up selects 25 MHz (~12 fps).
- The colour/exposure tuning for the CNN can only be done with the camera.

## Later the same night

The flash-boot work (the `software_CNN` app in flash and the bootloader fix) is in [session-log-2026-12-04.md](session-log-2026-12-04.md).
