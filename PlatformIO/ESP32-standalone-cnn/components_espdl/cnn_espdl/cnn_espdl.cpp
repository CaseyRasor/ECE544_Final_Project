// ESP-DL backend for cnn.h (env:esp32s3_espdl): the same network, quantized
// by Espressif's ESP-PPQ (scripts/espdl_convert.py) and run by ESP-DL.
//
// Not the FPGA's model: ESP-DL on the S3 uses per-tensor power-of-two scales,
// so the network was rebuilt in float from the FPGA's int8 weights and
// re-quantized (ReLU instead of ReLU6, cross-layer equalization, bias
// correction).  Classes can differ from the FPGA's; the self-test and
// scripts/compare_esp32_fpga.py report by how much.
#include <cstdio>
#include <cstring>

#include "cnn.h"
#include "cnn_test_images.h"
#include "dl_model_base.hpp"
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "espdl_input_lut.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

extern const uint8_t kModelStart[] asm("_binary_model_espdl_start");
extern const uint8_t kModelEnd[] asm("_binary_model_espdl_end");

namespace {

const char* const kClassNames[4] = {"bird", "cat", "dog", "horse"};

dl::Model* g_model = nullptr;
dl::runtime_mode_t g_mode = dl::RUNTIME_MODE_SINGLE_CORE;
uint8_t* g_model_copy = nullptr;    // 16-byte aligned copy of model.espdl
SemaphoreHandle_t g_lock = nullptr;
char g_location[64] = "none";
char g_summary[64] = "self-test not run";

bool run(dl::Model& m, dl::runtime_mode_t mode, const uint8_t* raw, CnnResult& r) {
  dl::TensorBase* in = m.get_input();
  dl::TensorBase* out = m.get_output();
  const int64_t t0 = esp_timer_get_time();
  int8_t* dst = static_cast<int8_t*>(in->data);
  for (size_t i = 0; i < kCnnInputBytes; ++i) dst[i] = espdl_input_lut[raw[i]];
  const int64_t t1 = esp_timer_get_time();
  const uint32_t c0 = esp_cpu_get_cycle_count();
  m.run(mode);
  const uint32_t c1 = esp_cpu_get_cycle_count();
  const int64_t t2 = esp_timer_get_time();
  const int8_t* o = static_cast<const int8_t*>(out->data);
  r.cls = 0;
  for (int i = 0; i < 4; ++i) {
    r.scores[i] = o[i];
    if (o[i] > o[r.cls]) r.cls = i;
  }
  r.lut_us = t1 - t0;
  r.invoke_us = t2 - t1;
  r.invoke_cycles = c1 - c0;
  return true;
}

struct Trial {
  const char* name;
  int max_internal;          // ESP-DL may put up to this many bytes of tensors in internal RAM
  dl::runtime_mode_t mode;
  int cores;
  bool ok = false;
  int64_t min_us = 0, sum_us = 0;
  uint32_t min_cycles = 0;
  int runs = 0, class_matches = 0;
  size_t internal_used = 0;
};

void run_trial(Trial& t, bool print) {
  const size_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  dl::Model m(reinterpret_cast<const char*>(g_model_copy), fbs::MODEL_LOCATION_IN_FLASH_RODATA,
              t.max_internal);
  t.internal_used = before - heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  dl::TensorBase* in = m.get_input();
  dl::TensorBase* out = m.get_output();
  if (!in || !out || in->get_size() != int(kCnnInputBytes) || in->exponent.get() != kEspdlInputExponent ||
      out->get_size() != 4) {
    printf("  ESP-DL model: unexpected input/output (input %d values, exponent %d; output %d)\n",
           in ? in->get_size() : -1, in ? in->exponent.get() : 0, out ? out->get_size() : -1);
    return;
  }
  for (int round = 0; round < 3; ++round) {
    for (unsigned i = 0; i < CNN_TEST_IMAGE_COUNT; ++i) {
      CnnResult r;
      run(m, t.mode, cnn_test_images[i], r);
      if (round == 0) {
        const signed char* ref = cnn_test_scores[i];
        int ref_cls = 0;
        for (int k = 1; k < 4; ++k) if (ref[k] > ref[ref_cls]) ref_cls = k;
        t.class_matches += r.cls == ref_cls;
        if (print)
          printf("  image %u: %-5s scores %4d %4d %4d %4d (2^%d)   FPGA %-5s\n", i, kClassNames[r.cls],
                 r.scores[0], r.scores[1], r.scores[2], r.scores[3], out->exponent.get(), kClassNames[ref_cls]);
      }
      if (t.runs == 0 || r.invoke_us < t.min_us) t.min_us = r.invoke_us;
      if (t.runs == 0 || r.invoke_cycles < t.min_cycles) t.min_cycles = r.invoke_cycles;
      t.sum_us += r.invoke_us;
      ++t.runs;
      vTaskDelay(1);
    }
  }
  t.ok = true;
}

}  // namespace

bool cnn_init() {
  g_lock = xSemaphoreCreateMutex();
  const size_t len = size_t(kModelEnd - kModelStart);
  printf("\nCNN self-test (ESP-DL): model.espdl %u bytes from scripts/espdl_convert.py,\n"
         "  ESP-PPQ int8 (power-of-two scales) of the FPGA's network, 128x128 input\n",
         unsigned(len));
  g_model_copy = static_cast<uint8_t*>(heap_caps_aligned_alloc(16, len, MALLOC_CAP_SPIRAM));
  if (!g_model_copy) return false;
  memcpy(g_model_copy, kModelStart, len);

  Trial trials[5] = {
      {"PSRAM", 0, dl::RUNTIME_MODE_SINGLE_CORE, 1},
      {"internal", 120 * 1024, dl::RUNTIME_MODE_SINGLE_CORE, 1},
      {"PSRAM", 0, dl::RUNTIME_MODE_MULTI_CORE, 2},
      {"internal", 120 * 1024, dl::RUNTIME_MODE_MULTI_CORE, 2},
      {"int<=96K", 96 * 1024, dl::RUNTIME_MODE_MULTI_CORE, 2},   // fits beside Wi-Fi
  };
  bool printed = false;
  for (Trial& t : trials) {
    run_trial(t, !printed);
    printed = printed || t.ok;
  }
  // Same rule as the TFLM backend: Wi-Fi and the web server need ~96 KB of
  // internal RAM after the CNN takes its share.
  constexpr size_t kKeepInternal = 96 * 1024;
  const size_t free_now = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  printf("  %-9s %-6s %-9s %-9s %-11s %s\n", "tensors", "cores", "min ms", "avg ms", "min cycles",
         "internal RAM used");
  Trial* best = nullptr;
  for (Trial& t : trials) {
    if (!t.ok) continue;
    printf("  %-9s %-6d %-9.2f %-9.2f %-11lu %u\n", t.name, t.cores, t.min_us / 1000.0,
           t.sum_us / 1000.0 / t.runs, (unsigned long)t.min_cycles, unsigned(t.internal_used));
    if (free_now < t.internal_used + kKeepInternal) continue;
    if (!best || t.sum_us / t.runs < best->sum_us / best->runs) best = &t;
  }
  if (!best) return false;
  g_model = new dl::Model(reinterpret_cast<const char*>(g_model_copy), fbs::MODEL_LOCATION_IN_FLASH_RODATA,
                          best->max_internal);
  g_mode = best->mode;
  snprintf(g_location, sizeof(g_location), "tensors %s, %d core%s", best->name, best->cores,
           best->cores == 2 ? "s" : "");
  snprintf(g_summary, sizeof(g_summary), "%d/5 classes as FPGA, CNN %.1f ms", best->class_matches,
           best->min_us / 1000.0);
  printf("  using %s: %d/5 classes as the FPGA (a re-quantized model, not the FPGA's)\n\n", g_location,
         best->class_matches);
  return true;
}

bool cnn_classify(const uint8_t* raw, CnnResult& result) {
  if (!g_model) return false;
  xSemaphoreTake(g_lock, portMAX_DELAY);
  const bool ok = run(*g_model, g_mode, raw, result);
  xSemaphoreGive(g_lock);
  return ok;
}

const char* cnn_class_name(int cls) { return (cls >= 0 && cls < 4) ? kClassNames[cls] : "?"; }
const char* cnn_kernels() { return "ESP-DL (ESP-PPQ int8)"; }
const char* cnn_model_location() { return g_location; }
const char* cnn_selftest_summary() { return g_summary; }
