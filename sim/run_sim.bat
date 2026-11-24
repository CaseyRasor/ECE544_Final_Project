@echo off
REM Run the wb_lcd testbench with the Vivado simulator (xsim).
REM Usage: run from the sim directory:  run_sim.bat
if not defined VIVADO_BIN set VIVADO_BIN=C:\AMDDesignTools\2026.1\Vivado\bin
set HDL=..\hdl

copy /y ..\Verilog-MobileNet\rtl\generated\qparams.mem . >nul
copy /y ..\Verilog-MobileNet\rtl\generated\pixels.mem . >nul
copy /y ..\Verilog-MobileNet\rtl\generated\weights.mem . >nul
call %VIVADO_BIN%\xvlog.bat -sv -d CNN_FAST_SIM -i ..\Verilog-MobileNet\rtl\generated ^
  ..\Verilog-MobileNet\rtl\cnn_ram.sv ^
  ..\Verilog-MobileNet\rtl\cnn_weights.sv ^
  ..\Verilog-MobileNet\rtl\cnn_core.sv ^
  ..\Verilog-MobileNet\rtl\wb_cnn.sv ^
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
  %HDL%\esp\esp_uart_rx.sv ^
  %HDL%\esp\esp_uart_tx.sv ^
  %HDL%\esp\wb_esp.sv ^
  %HDL%\wishbone\wb_subsystem.sv ^
  tb_wb_lcd.sv || exit /b 1
call %VIVADO_BIN%\xvlog.bat %VIVADO_BIN%\..\data\verilog\src\glbl.v || exit /b 1
call %VIVADO_BIN%\xelab.bat -debug typical tb_wb_lcd glbl -s tb_wb_lcd_sim -L unisims_ver || exit /b 1
call %VIVADO_BIN%\xsim.bat tb_wb_lcd_sim -runall
