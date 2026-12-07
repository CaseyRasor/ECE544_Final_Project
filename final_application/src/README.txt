final_application: sw/apps/final_application.c, the final program on the
ddr2_final_platform FreeRTOS domain.  SW15 down: Wi-Fi photos and live browser
video from the ESP32 web uploader (local page or cloud relay); SW15 up: the
OV5640 camera (live view + CNN, capture, zoom).  Hardware or software CNN and
JPEG decoder for photos (SW0, SW2).
Sources are listed in UserConfig.cmake (relative to this folder).
Needs a bitstream with wb_camera (Wishbone region 6); see docs/camera-mode-plan.md.
