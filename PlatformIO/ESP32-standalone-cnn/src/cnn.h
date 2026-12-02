// The int8 MobileNetV1-0.25 (bird/cat/dog/horse) in TensorFlow Lite Micro:
// the same model.tflite, input LUT and 5x5 box downscale as the FPGA system.
#pragma once
#include <cstddef>
#include <cstdint>

constexpr int kImgW = 320, kImgH = 320;       // uploaded image
constexpr int kCnnW = 64;                     // CNN input: 64 x 64 x RGB
constexpr size_t kCnnInputBytes = kCnnW * kCnnW * 3;

struct CnnResult {
  int8_t scores[4];       // int8 logits, as the FPGA's CNN_LOGITS
  int cls;                // index of the highest score (first one on a tie)
  int64_t lut_us;         // raw RGB -> model input (LUT), into the input tensor
  int64_t invoke_us;      // the network itself (Invoke)
  uint32_t invoke_cycles; // CPU cycles of Invoke
};

// Run the boot self-test (5 reference images, model in flash and in PSRAM),
// print the results and keep the faster placement. False if it cannot run.
bool cnn_init();

// 320x320 RGB565 (high byte first) or RGB888 -> 64x64 raw RGB, averaging each
// 5x5 block exactly as test_mbwb_esp_image_freertos.c does on the FPGA side.
void cnn_downscale(const uint8_t* pixels, int depth, uint8_t out[kCnnInputBytes]);

// Classify one 64x64 raw RGB image.
bool cnn_classify(const uint8_t raw[kCnnInputBytes], CnnResult& result);

const char* cnn_class_name(int cls);
const char* cnn_kernels();          // "ESP-NN S3 vector" or "plain C"
const char* cnn_model_location();   // where the weights are read from
const char* cnn_selftest_summary(); // "self-test 5/5 match, CNN 28.1 ms"
