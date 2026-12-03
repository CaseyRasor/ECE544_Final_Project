// The int8 MobileNetV1-0.25 (bird/cat/dog/horse, 128x128 input) in TensorFlow
// Lite Micro: the same model.tflite, input LUT and 320x320 -> 128x128 area
// filter as the FPGA system (Verilog-MobileNet, mobilenet025-animals128-seed7).
#pragma once
#include <cstddef>
#include <cstdint>

constexpr int kImgW = 320, kImgH = 320;       // uploaded image
constexpr int kCnnW = 128;                    // CNN input: 128 x 128 x RGB
constexpr size_t kCnnInputBytes = size_t(kCnnW) * kCnnW * 3;

struct CnnResult {
  int8_t scores[4];       // int8 logits, as the FPGA's CNN_LOGITS
  int cls;                // index of the highest score (first one on a tie)
  int64_t lut_us;         // raw RGB -> model input (LUT), into the input tensor
  int64_t invoke_us;      // the network itself (Invoke)
  uint32_t invoke_cycles; // CPU cycles of Invoke
};

// Run the boot self-test (5 reference images; weights in flash or PSRAM,
// tensor arena in internal RAM or PSRAM), print the results and keep the
// fastest placement.  False if it cannot run.
bool cnn_init();

// 320x320 RGB565 (high byte first) or RGB888 -> 128x128 raw RGB with the
// FPGA's area filter (hdl/esp32_spi/esp_downscale.sv, bit-exact): every 5
// source pixels make 2 output pixels with weights (2,2,1) and (1,2,2) on each
// axis, then (sum + 12) / 25.  RGB565 channels expand as (v<<3)|(v>>2) and
// (v<<2)|(v>>4).
void cnn_downscale(const uint8_t* pixels, int depth, uint8_t* out);

// Classify one 128x128 raw RGB image (thread-safe: one inference at a time).
bool cnn_classify(const uint8_t* raw, CnnResult& result);

const char* cnn_class_name(int cls);
const char* cnn_kernels();          // "ESP-NN S3 vector" or "plain C"
const char* cnn_model_location();   // "weights flash, arena internal", ...
const char* cnn_selftest_summary(); // "5/5 classes, scores +-1, CNN 61.2 ms"
