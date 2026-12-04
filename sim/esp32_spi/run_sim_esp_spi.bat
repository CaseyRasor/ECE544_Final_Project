@echo off
REM Run the wb_esp_spi and esp_downscale testbenches with the Vivado simulator (xsim).
REM Usage: run from the sim\esp32_spi directory:  run_sim_esp_spi.bat
set VIVADO_BIN=C:\AMDDesignTools\2026.1\Vivado\bin
set HDL=..\..\hdl

REM JPEG decoder (wb_esp_spi v2.2): the vendored core is Verilog-2001, one file per call.
REM Test 18 needs jpeg_test.hex / jpeg_test_565.hex: python make_jpeg_vectors.py
for %%f in (%HDL%\jpeg\core_jpeg\*.v) do call %VIVADO_BIN%\xvlog.bat %%f || exit /b 1
call %VIVADO_BIN%\xvlog.bat -sv ^
  %HDL%\jpeg\jpeg_raster.sv ^
  %HDL%\jpeg\jpeg_rx.sv ^
  %HDL%\lcd\lcd_fifo.sv ^
  %HDL%\esp32_spi\esp_spi_slave.sv ^
  %HDL%\esp32_spi\esp_downscale.sv ^
  %HDL%\esp32_spi\wb_esp_spi.sv ^
  tb_wb_esp_spi.sv ^
  tb_esp_downscale.sv || exit /b 1
call %VIVADO_BIN%\xelab.bat -debug typical tb_wb_esp_spi -s tb_wb_esp_spi_sim || exit /b 1
call %VIVADO_BIN%\xsim.bat tb_wb_esp_spi_sim -runall || exit /b 1
call %VIVADO_BIN%\xelab.bat tb_esp_downscale -s tb_esp_downscale_sim || exit /b 1
call %VIVADO_BIN%\xsim.bat tb_esp_downscale_sim -runall
