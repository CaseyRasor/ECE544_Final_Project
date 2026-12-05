camera_app: sw/apps/test_mbwb_camera_freertos.c (Wi-Fi images + OV5640 camera,
hardware or software CNN) on the ddr2_final_platform FreeRTOS domain.
Sources are listed in UserConfig.cmake (relative to this folder).
Needs a bitstream with wb_camera (Wishbone region 6); see docs/camera-mode-plan.md.
