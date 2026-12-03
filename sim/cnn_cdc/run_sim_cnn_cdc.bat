@echo off
setlocal
REM wb_cnn behind wb_cnn_cdc (100 MHz bus, 150 MHz CNN clock).
REM Needs the CNN fixtures in
REM Verilog-MobileNet\build\fixtures (tools/compile_hardware.py).
if not defined VIVADO_BIN set "VIVADO_BIN=C:\AMDDesignTools\2026.1\Vivado\bin"
set "WORK=%~dp0..\..\build\cnn_cdc"
if not exist "%WORK%" mkdir "%WORK%"
pushd "%WORK%" || exit /b 1
set "CNN=..\..\Verilog-MobileNet\rtl"

copy /y %CNN%\generated\*.mem . >nul || goto failed
call "%VIVADO_BIN%\xvlog.bat" -sv -d CNN_FAST_SIM -i %CNN%\generated ^
  %CNN%\cnn_ram.sv %CNN%\cnn_weights.sv %CNN%\cnn_core.sv %CNN%\wb_cnn.sv ^
  ..\..\hdl\wishbone\wb_cnn_cdc.sv ..\..\sim\cnn_cdc\tb_wb_cnn_cdc.sv || goto failed
call "%VIVADO_BIN%\xelab.bat" tb_wb_cnn_cdc -s tb_wb_cnn_cdc_sim || goto failed
call "%VIVADO_BIN%\xsim.bat" tb_wb_cnn_cdc_sim -runall -log xsim.log || goto failed
findstr /c:"*** TEST PASSED ***" xsim.log >nul || goto failed
popd
exit /b 0

:failed
popd
exit /b 1
