// Test channel over the USB-Serial-JTAG port (the console port), used by
// scripts/compare_esp32_fpga.py to classify many images without Wi-Fi.
//
// PC -> ESP32: "CNNT", cmd, depth, label, 0, then for cmd 1 the 320x320 image
//              (RGB565 high byte first for depth 16, RGB888 for depth 24).
//                cmd 0  ping
//                cmd 1  classify the image that follows
// ESP32 -> PC: one console line "CNNRES {json}" per command.  The JSON has the
//              int8 scores, the class, the timings and the CRC-32 of the
//              128x128 CNN input (so the PC can check the downscale).
#pragma once

// Install the USB-Serial-JTAG driver and route the console through it.  Call
// first in app_main.
void test_link_init();

// Start the task that serves the test channel (after cnn_init).
void test_link_start();
