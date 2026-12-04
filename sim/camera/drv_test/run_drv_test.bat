@echo off
REM Host unit test of the camera driver (sw/mbc_wb_drivers/source/MBWB_CAM*.c)
REM against a model of wb_camera + OV5640.  Uses the MinGW gcc shipped with Vitis.
REM Usage: run from the sim\camera\drv_test directory:  run_drv_test.bat
if not defined MINGW_BIN set "MINGW_BIN=C:\AMDDesignTools\2026.1\Vitis\tps\mingw\10.0.0\win64.o\nt\bin"
set "PATH=%MINGW_BIN%;%PATH%"
set DRV=..\..\..\sw\mbc_wb_drivers
gcc -std=c99 -Wall -Wextra -O1 -Istubs -I%DRV%\include test_cam_driver.c %DRV%\source\MBWB_CAM.c %DRV%\source\MBWB_CAM_OV5640.c -o test_cam_driver.exe || exit /b 1
.\test_cam_driver.exe
