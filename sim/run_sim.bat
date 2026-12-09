@echo off
REM Run the system testbench (wb_subsystem: LCD, ESP link, CNN, camera wiring) with xsim.
REM Usage: run from the sim directory:  run_sim.bat
if not defined VIVADO_BIN set VIVADO_BIN=C:\AMDDesignTools\2026.1\Vivado\bin
set HDL=..\hdl
set CNN=..\Verilog-MobileNet\rtl

REM The CNN ROM/table initialisers are read by $readmemh from the run directory.
copy /y %CNN%\generated\qparams.mem . >nul || exit /b 1
copy /y %CNN%\generated\pixels.mem  . >nul || exit /b 1
copy /y %CNN%\generated\weights.mem . >nul || exit /b 1
copy /y %CNN%\generated\biases.mem  . >nul || exit /b 1

REM wb_esp_spi includes the JPEG decoder (JPEG = 1 in wb_subsystem).
for %%f in (%HDL%\jpeg\core_jpeg\*.v) do call %VIVADO_BIN%\xvlog.bat %%f || exit /b 1

REM CNN_FAST_SIM selects the cycle-equivalent weight ROM model (see Verilog-MobileNet docs).
call %VIVADO_BIN%\xvlog.bat -sv -d CNN_FAST_SIM -i %CNN%\generated ^
  %CNN%\cnn_ram.sv ^
  %CNN%\cnn_weights.sv ^
  %CNN%\cnn_core.sv ^
  %CNN%\wb_cnn.sv ^
  %HDL%\wishbone\wb_cnn_cdc.sv ^
  %HDL%\cdc\sync_reset.sv ^
  %HDL%\boardio\rgbPWM.v ^
  %HDL%\boardio\wb_boardio.sv ^
  %HDL%\sevenseg\sevensegment.sv ^
  %HDL%\sevenseg\wb_sevenseg.sv ^
  %HDL%\wishbone\wb_err.sv ^
  %HDL%\wishbone\wb_mux.sv ^
  %HDL%\lcd\lcd_fifo.sv ^
  %HDL%\lcd\lcd_spi_engine.sv ^
  %HDL%\lcd\wb_lcd.sv ^
  %HDL%\esp32_spi\esp_spi_slave.sv ^
  %HDL%\esp32_spi\esp_downscale.sv ^
  %HDL%\jpeg\jpeg_raster.sv ^
  %HDL%\jpeg\jpeg_rx.sv ^
  %HDL%\esp32_spi\wb_esp_spi.sv ^
  %HDL%\camera\cam_dvp_rx.sv ^
  %HDL%\camera\cam_sccb.sv ^
  %HDL%\camera\cam_testpattern.sv ^
  %HDL%\camera\jpeg_enc_tables.sv ^
  %HDL%\camera\jpeg_enc.sv ^
  %HDL%\camera\wb_camera.sv ^
  %HDL%\wishbone\wb_subsystem.sv ^
  tb_wb_lcd.sv || exit /b 1
call %VIVADO_BIN%\xvlog.bat %VIVADO_BIN%\..\data\verilog\src\glbl.v || exit /b 1
call %VIVADO_BIN%\xelab.bat -debug typical tb_wb_lcd glbl -s tb_wb_lcd_sim -L unisims_ver || exit /b 1
call %VIVADO_BIN%\xsim.bat tb_wb_lcd_sim -runall
