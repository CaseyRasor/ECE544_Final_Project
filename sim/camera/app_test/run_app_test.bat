@echo off
REM Host test of sw/apps/test_mbwb_camera_freertos.c: the app and the real drivers
REM compiled for the PC against a register model of the whole system (app_model.c).
REM Usage: run from the sim\camera\app_test directory:  run_app_test.bat
REM (set APP=final_application.c first to test the final application)
if not defined APP set APP=test_mbwb_camera_freertos.c
REM final_application has the LCD-speed switch on SW13 (camera_app: SW14)
set MODEL_DEFS=
if "%APP%"=="final_application.c" set MODEL_DEFS=-DFINAL_APP
if not defined MINGW_BIN set "MINGW_BIN=C:\AMDDesignTools\2026.1\Vitis\tps\mingw\10.0.0\win64.o\nt\bin"
set "PATH=%MINGW_BIN%;%PATH%"
set SW=..\..\..\sw
set D=%SW%\mbc_wb_drivers\source
gcc -std=gnu99 -O1 -w -Istubs -I..\drv_test\stubs -I%SW%\mbc_wb_drivers\include -I%SW%\apps -Dmain=app_main %SW%\apps\%APP% -c -o app.o || exit /b 1
gcc -std=gnu99 -O1 -Wall -Wextra -Istubs -I..\drv_test\stubs -I%SW%\mbc_wb_drivers\include -I%SW%\apps %MODEL_DEFS% app_model.c app.o %D%\MBWB_BIO.c %D%\MBWB_SSEG.c %D%\MBWB_LCD.c %D%\MBWB_LCD_font.c %D%\MBWB_ESPSPI.c %D%\MBWB_CAM.c %D%\MBWB_CAM_OV5640.c %SW%\apps\sw_cnn.c %SW%\apps\sw_cnn_model.c %SW%\apps\sw_jpeg.c -o app_test.exe || exit /b 1
set FAIL=0
set SCENARIOS=camera nocamera noperiph
REM the camera stream, the CNN view and the board-test console are final_application's only
if "%APP%"=="final_application.c" set SCENARIOS=camera stream jstream cnnview nocamera noperiph
for %%s in (%SCENARIOS%) do (
  .\app_test.exe %%s > app_test_%%s.log
  if errorlevel 1 set FAIL=1
  findstr /C:"*** APP TEST" app_test_%%s.log
  findstr /C:\"FAIL \" app_test_%%s.log
)
del app.o app_test.exe
exit /b %FAIL%
