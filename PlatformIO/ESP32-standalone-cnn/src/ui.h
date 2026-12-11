// Screen layout, the same as the FPGA app (sw/apps/final_app/display_task.c),
// portrait 320 x 480:
//     y   0.. 79   image number | expected class
//     y  80..399   the 320 x 320 image; result bar over its bottom 64 rows
//     y 400..479   PASS/FAIL | receive & CNN ms | four scores
#pragma once
#include <cstdint>

void ui_init();                                       // LCD + "starting" screen
void ui_waiting(const char* url, const char* selftest, const char* kernels);
void ui_image_start(unsigned index, int expected);    // top band, "rx..."
void ui_state(const char* text, uint32_t color);      // bottom band, left part
void ui_image(const uint8_t* pixels, int depth);      // the 320x320 upload
void ui_result(int cls, int expected, double total_ms, double rx_ms, double cnn_ms,
               const int8_t scores[4]);
void ui_error(const char* text);
