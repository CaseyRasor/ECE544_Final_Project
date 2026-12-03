// 320x320 upload -> 128x128 CNN input with the FPGA's area filter (shared by
// both CNN backends; see cnn.h).
#include <cstring>

#include "cnn.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

namespace {

// The filter's row buffers are static: one downscale at a time.
SemaphoreHandle_t down_lock() {
  static StaticSemaphore_t storage;
  static SemaphoreHandle_t lock = xSemaphoreCreateMutexStatic(&storage);   // thread-safe static init
  return lock;
}

}  // namespace

namespace {

uint8_t g_exp5[32], g_exp6[64];                  // RGB565 channel -> 8 bits
uint16_t g_hs[kCnnW * 3];                        // one source row, horizontal sums
uint16_t g_acc0[kCnnW * 3], g_acc1[kCnnW * 3];   // the two output rows of a group

// One 320-pixel source row -> 128 horizontal sums per channel: each 5 pixels
// p0..p4 give 2p0+2p1+p2 and p2+2p3+2p4 (the (2,2,1) / (1,2,2) weights).
void row_sums_565(const uint8_t* p, uint16_t* h) {
  for (int x = 0; x < kImgW; x += 5, p += 10, h += 6) {
    const uint32_t q0 = (uint32_t(p[0]) << 8) | p[1], q1 = (uint32_t(p[2]) << 8) | p[3],
                   q2 = (uint32_t(p[4]) << 8) | p[5], q3 = (uint32_t(p[6]) << 8) | p[7],
                   q4 = (uint32_t(p[8]) << 8) | p[9];
    const uint32_t r2 = g_exp5[q2 >> 11], g2 = g_exp6[(q2 >> 5) & 63], b2 = g_exp5[q2 & 31];
    h[0] = uint16_t(2 * (g_exp5[q0 >> 11] + g_exp5[q1 >> 11]) + r2);
    h[1] = uint16_t(2 * (g_exp6[(q0 >> 5) & 63] + g_exp6[(q1 >> 5) & 63]) + g2);
    h[2] = uint16_t(2 * (g_exp5[q0 & 31] + g_exp5[q1 & 31]) + b2);
    h[3] = uint16_t(r2 + 2 * (g_exp5[q3 >> 11] + g_exp5[q4 >> 11]));
    h[4] = uint16_t(g2 + 2 * (g_exp6[(q3 >> 5) & 63] + g_exp6[(q4 >> 5) & 63]));
    h[5] = uint16_t(b2 + 2 * (g_exp5[q3 & 31] + g_exp5[q4 & 31]));
  }
}

void row_sums_888(const uint8_t* p, uint16_t* h) {
  for (int x = 0; x < kImgW; x += 5, p += 15, h += 6)
    for (int c = 0; c < 3; ++c) {
      h[c] = uint16_t(2 * (p[c] + p[3 + c]) + p[6 + c]);
      h[3 + c] = uint16_t(p[6 + c] + 2 * (p[9 + c] + p[12 + c]));
    }
}

}  // namespace

void cnn_downscale(const uint8_t* pixels, int depth, uint8_t* out) {
  // 5 source rows -> 2 output rows with row weights (2,2,1,0,0) and
  // (0,0,1,2,2); each output is (sum of 25 weighted values + 12) / 25, done as
  // a multiply by 5243 and a shift by 17 (exact for sums up to 6375).  Sums
  // fit in 16 bits.
  if (g_exp5[31] == 0) {
    for (int v = 0; v < 32; ++v) g_exp5[v] = uint8_t((v << 3) | (v >> 2));
    for (int v = 0; v < 64; ++v) g_exp6[v] = uint8_t((v << 2) | (v >> 4));
  }
  constexpr int kN = kCnnW * 3;
  xSemaphoreTake(down_lock(), portMAX_DELAY);
  const size_t row_bytes = size_t(kImgW) * (depth == 24 ? 3 : 2);
  for (int g = 0; g < kImgH / 5; ++g) {
    for (int k = 0; k < 5; ++k) {
      const uint8_t* row = pixels + size_t(g * 5 + k) * row_bytes;
      if (depth == 24) row_sums_888(row, g_hs);
      else row_sums_565(row, g_hs);
      switch (k) {
        case 0: for (int i = 0; i < kN; ++i) g_acc0[i] = uint16_t(2 * g_hs[i]); break;
        case 1: for (int i = 0; i < kN; ++i) g_acc0[i] = uint16_t(g_acc0[i] + 2 * g_hs[i]); break;
        case 2: for (int i = 0; i < kN; ++i) { g_acc0[i] = uint16_t(g_acc0[i] + g_hs[i]); g_acc1[i] = g_hs[i]; } break;
        default: for (int i = 0; i < kN; ++i) g_acc1[i] = uint16_t(g_acc1[i] + 2 * g_hs[i]); break;
      }
    }
    uint8_t* o = out + size_t(2 * g) * kN;     // output rows 2g and 2g+1
    for (int i = 0; i < kN; ++i) o[i] = uint8_t(((uint32_t(g_acc0[i]) + 12) * 5243) >> 17);
    for (int i = 0; i < kN; ++i) o[kN + i] = uint8_t(((uint32_t(g_acc1[i]) + 12) * 5243) >> 17);
  }
  xSemaphoreGive(down_lock());
}

