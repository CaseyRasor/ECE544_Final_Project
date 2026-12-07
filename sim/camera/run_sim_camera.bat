@echo off
REM Run the wb_camera testbench (camera + LCD + downscaler) with the Vivado simulator (xsim).
REM Usage: run from the sim\camera directory:  run_sim_camera.bat
if not defined VIVADO_BIN set VIVADO_BIN=C:\AMDDesignTools\2026.1\Vivado\bin
set HDL=..\..\hdl

REM wb_esp_spi references the JPEG decoder (not used here: JPEG = 0).
for %%f in (%HDL%\jpeg\core_jpeg\*.v) do call %VIVADO_BIN%\xvlog.bat %%f || exit /b 1
call %VIVADO_BIN%\xvlog.bat -sv ^
  %HDL%\jpeg\jpeg_raster.sv ^
  %HDL%\jpeg\jpeg_rx.sv ^
  %HDL%\lcd\lcd_fifo.sv ^
  %HDL%\lcd\lcd_spi_engine.sv ^
  %HDL%\lcd\wb_lcd.sv ^
  %HDL%\esp32_spi\esp_spi_slave.sv ^
  %HDL%\esp32_spi\esp_downscale.sv ^
  %HDL%\esp32_spi\wb_esp_spi.sv ^
  %HDL%\camera\cam_dvp_rx.sv ^
  %HDL%\camera\cam_sccb.sv ^
  %HDL%\camera\cam_testpattern.sv ^
  %HDL%\camera\jpeg_enc_tables.sv ^
  %HDL%\camera\jpeg_enc.sv ^
  %HDL%\camera\wb_camera.sv ^
  ov5640_model.sv ^
  tb_wb_camera.sv || exit /b 1
REM lcd_spi_engine v2.0 drives SCLK with an ODDR: Xilinx unisim library + glbl.
call %VIVADO_BIN%\xvlog.bat %VIVADO_BIN%\..\data\verilog\src\glbl.v || exit /b 1
call %VIVADO_BIN%\xelab.bat -debug typical tb_wb_camera glbl -s tb_wb_camera_sim -L unisims_ver || exit /b 1
call %VIVADO_BIN%\xsim.bat tb_wb_camera_sim -runall
REM test 14: the encoder's scan against the bit-exact model
python ..\jpeg_enc\jpeg_enc_model.py check jenc_pix.hex jenc_scan.hex 50
