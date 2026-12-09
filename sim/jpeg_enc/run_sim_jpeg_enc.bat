@echo off
REM Simulate hdl/camera/jpeg_enc.sv against the bit-exact model (xsim).
REM Usage (in sim\jpeg_enc):  run_sim_jpeg_enc.bat [png] [quality]
REM Camera timing: set XARGS=-testplusarg "line_clks=5600"   (quoted: cmd splits arguments at =)
set VIVADO_BIN=C:\AMDDesignTools\2026.1\Vivado\bin
set HDL=..\..\hdl
set PNG=%1
if "%PNG%"=="" set PNG=..\..\PlatformIO\ESP32_bridge\images\preview\00_bird_1.png
set Q=%2
if "%Q%"=="" set Q=70
python jpeg_enc_model.py vectors %PNG% %Q% || exit /b 1
call %VIVADO_BIN%\xvlog.bat -sv %HDL%\camera\jpeg_enc_tables.sv %HDL%\lcd\lcd_fifo.sv %HDL%\camera\jpeg_enc.sv tb_jpeg_enc.sv || exit /b 1
call %VIVADO_BIN%\xelab.bat -debug typical tb_jpeg_enc -s tb_jpeg_enc_sim || exit /b 1
call %VIVADO_BIN%\xsim.bat tb_jpeg_enc_sim -runall %XARGS%
