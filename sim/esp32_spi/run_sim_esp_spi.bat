@echo off
REM Run the wb_esp_spi and esp_downscale testbenches with the Vivado simulator (xsim).
REM Usage: run from the sim\esp32_spi directory:  run_sim_esp_spi.bat
set VIVADO_BIN=C:\AMDDesignTools\2026.1\Vivado\bin
set HDL=..\..\hdl

call %VIVADO_BIN%\xvlog.bat -sv ^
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
