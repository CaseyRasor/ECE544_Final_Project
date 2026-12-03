@echo off
REM wb_cnn behind wb_cnn_cdc (100 MHz bus, 150 MHz CNN clock).
REM Run from this directory. Needs the CNN fixtures in
REM Verilog-MobileNet\build\fixtures (tools/compile_hardware.py).
if not defined VIVADO_BIN set VIVADO_BIN=C:\AMDDesignTools\2026.1\Vivado\bin
set CNN=..\..\Verilog-MobileNet\rtl

copy /y %CNN%\generated\*.mem . >nul || exit /b 1
call %VIVADO_BIN%\xvlog.bat -sv -d CNN_FAST_SIM -i %CNN%\generated ^
  %CNN%\cnn_ram.sv %CNN%\cnn_weights.sv %CNN%\cnn_core.sv %CNN%\wb_cnn.sv ^
  ..\..\hdl\wishbone\wb_cnn_cdc.sv tb_wb_cnn_cdc.sv || exit /b 1
call %VIVADO_BIN%\xelab.bat tb_wb_cnn_cdc -s tb_wb_cnn_cdc_sim || exit /b 1
call %VIVADO_BIN%\xsim.bat tb_wb_cnn_cdc_sim -runall -log xsim.log
findstr /c:"*** TEST PASSED ***" xsim.log >nul || exit /b 1
