final_application: sw/apps/final_app/ (14 files, 8 FreeRTOS tasks), the demo
program, on the ddr2_final_platform FreeRTOS domain (also the app in the
QSPI flash). Tasks, interrupts, files: sw/apps/final_app/README.md.
  SW15 down: Wi-Fi photos and live browser video from the ESP32 web uploader
             (local page or the Cloudflare relay), classified by the CNN.
  SW15 up:   the OV5640 camera: live view + continuous CNN, BTNC capture,
             zoom, and the camera stream to the website (hardware JPEG
             encoder in wb_camera v1.1; SW5 up = raw frames, SW14 up = off).
  SW0/SW2:   software CNN / software JPEG decoder for photos and shots.
Switch map: sw/apps/final_app/app_config.h and the root README.md
("Switches and controls").
Sources are listed in UserConfig.cmake (relative to this folder).
Needs the bitstream in ddr2_final_platform/hw (wb_camera v1.1 with jpeg_enc).
Load over JTAG: xsdb scripts/board_test/load_app.tcl
Board testbench: py -3 scripts/board_test/board_test.py
