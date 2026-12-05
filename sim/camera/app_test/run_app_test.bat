@echo off
REM Host test of sw/apps/test_mbwb_camera_freertos.c: the app and the real drivers
REM compiled for the PC against a register model of the whole system (app_model.c).
REM Usage: run from the sim\camera\app_test directory:  run_app_test.bat
if not defined MINGW_BIN set "MINGW_BIN=C:\AMDDesignTools\2026.1\Vitis\tps\mingw\10.0.0\win64.o\nt\bin"
set "PATH=%MINGW_BIN%;%PATH%"
set SW=..\..\..\sw
set D=%SW%\mbc_wb_drivers\source
gcc -std=gnu99 -O1 -w -Istubs -I..\drv_test\stubs -I%SW%\mbc_wb_drivers\include -I%SW%\apps -Dmain=app_main %SW%\apps\test_mbwb_camera_freertos.c -c -o app.o || exit /b 1
gcc -std=gnu99 -O1 -Wall -Wextra -Istubs -I..\drv_test\stubs -I%SW%\mbc_wb_drivers\include -I%SW%\apps app_model.c app.o %D%\MBWB_BIO.c %D%\MBWB_SSEG.c %D%\MBWB_LCD.c %D%\MBWB_LCD_font.c %D%\MBWB_ESPSPI.c %D%\MBWB_CAM.c %D%\MBWB_CAM_OV5640.c %SW%\apps\sw_cnn.c %SW%\apps\sw_cnn_model.c -o app_test.exe || exit /b 1
set FAIL=0
for %%s in (camera nocamera noperiph) do (
  .\app_test.exe %%s > app_test_%%s.log
  if errorlevel 1 set FAIL=1
  findstr /C:"*** APP TEST" app_test_%%s.log
  findstr /C:\"FAIL \" app_test_%%s.log
)
del app.o app_test.exe
exit /b %FAIL%
