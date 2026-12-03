#include "ui.h"

#include <cstdio>

#include "cnn.h"
#include "lcd.h"

namespace {

constexpr int kPanelH = 80;                 // top and bottom bands
constexpr int kImgY = kPanelH;              // image at y 80..399
constexpr int kBottomY = kImgY + kImgH;     // 400
constexpr int kBarH = 64;                   // result bar over the image bottom
constexpr int kBarY = kImgY + kImgH - kBarH;
constexpr int kStateW = 120, kTimesX = kStateW, kTimesW = 100;
constexpr int kScoresX = kTimesX + kTimesW, kScoresW = kLcdW - kScoresX;

constexpr uint32_t kBg = kBlack, kText = kWhite, kDim = kCyan, kBusy = kYellow, kGood = kGreen,
                   kBad = kRed;

}  // namespace

void ui_init() {
  if (!lcd_init()) {
    printf("LCD: not initialized\n");
    return;
  }
  lcd_text_box(0, 200, kLcdW, 40, "Starting...", kBusy, kBg, 2);
  lcd_text_box(0, 240, kLcdW, 24, "ESP32-S3 standalone CNN", kDim, kBg, 1);
}

void ui_waiting(const char* url, const char* selftest, const char* kernels) {
  if (!lcd_ok()) return;
  lcd_fill(0, 0, kLcdW, kLcdH, kBg);
  lcd_text_box(0, 150, kLcdW, 40, "Waiting for images", kBusy, kBg, 2);
  lcd_text_box(0, 200, kLcdW, 24, url, kText, kBg, 1);
  lcd_text_box(0, 250, kLcdW, 24, selftest, kDim, kBg, 1);
  lcd_text_box(0, 274, kLcdW, 24, kernels, kDim, kBg, 1);
}

void ui_image_start(unsigned index, int expected) {
  if (!lcd_ok()) return;
  char num[12];
  snprintf(num, sizeof(num), "%u", index);
  const int half = kLcdW / 2;
  lcd_fill(0, 0, kLcdW, kPanelH, kBg);
  lcd_text_box(0, 6, half, 20, "IMAGE", kDim, kBg, 1);
  lcd_text_box(0, 26, half, 50, num, kText, kBg, 3);
  if (expected >= 0 && expected < 4) {
    lcd_text_box(half, 6, half, 20, "expected", kDim, kBg, 1);
    lcd_text_box(half, 30, half, 40, cnn_class_name(expected), kText, kBg, 2);
  }
  ui_state("rx...", kBusy);
}

void ui_state(const char* text, uint32_t color) {
  if (!lcd_ok()) return;
  lcd_fill(0, kBottomY, kLcdW, kPanelH, kBg);
  lcd_text_box(0, kBottomY, kStateW, kPanelH, text, color, kBg, 2);
}

void ui_image(const uint8_t* pixels, int depth) {
  lcd_image(0, kImgY, pixels, depth, kImgW, kImgH);
}

void ui_result(int cls, int expected, double total_ms, double rx_ms, double cnn_ms,
               const int8_t scores[4]) {
  if (!lcd_ok()) return;
  const bool known = expected >= 0 && expected < 4;
  const uint32_t color = !known ? kText : (cls == expected) ? kGood : kBad;
  char l1[40], l2[40], s[24];

  // "Classified as dog" / "in 123.4 ms" over the bottom of the image
  snprintf(l1, sizeof(l1), "Classified as %s", cnn_class_name(cls));
  snprintf(l2, sizeof(l2), "in %.1f ms", total_ms);
  lcd_text_box(0, kBarY, kImgW, kBarH / 2, l1, color, kBg, 2);
  lcd_text_box(0, kBarY + kBarH / 2, kImgW, kBarH / 2, l2, kText, kBg, 2);

  ui_state(!known ? "-" : (cls == expected) ? "PASS" : "FAIL", color);
  lcd_text_box(kTimesX, kBottomY + 4, kTimesW, 16, "receive", kDim, kBg, 1);
  snprintf(s, sizeof(s), rx_ms < 100.0 ? "%.1f ms" : "%.0f ms", rx_ms);
  lcd_text_box(kTimesX, kBottomY + 20, kTimesW, 16, s, kText, kBg, 1);
  lcd_text_box(kTimesX, kBottomY + 42, kTimesW, 16, "CNN", kDim, kBg, 1);
  snprintf(s, sizeof(s), "%.1f ms", cnn_ms);
  lcd_text_box(kTimesX, kBottomY + 58, kTimesW, 16, s, kText, kBg, 1);
  for (int i = 0; i < 4; ++i) {
    snprintf(s, sizeof(s), "%s %d", cnn_class_name(i), scores[i]);
    lcd_text_box(kScoresX, kBottomY + 4 + 18 * i, kScoresW, 18, s, kText, kBg, 1);
  }
}

void ui_error(const char* text) {
  if (!lcd_ok()) return;
  ui_state("FAILED", kBad);
  lcd_text_box(0, kBarY, kImgW, kBarH, text, kBad, kBg, 1);
}
