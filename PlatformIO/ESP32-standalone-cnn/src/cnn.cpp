// TensorFlow Lite Micro runner for the shared int8 MobileNetV1-0.25.
//
// Same network, weights and integer arithmetic as the FPGA accelerator: the
// FPGA RTL is verified bit-exact against the TFLite int8 interpreter, and TFLM
// (with or without ESP-NN) reproduces that interpreter, so both systems should
// return identical int8 scores.  The boot self-test checks that on the 5
// reference images the FPGA's CNN self-test uses.
#include "cnn.h"

#include <cstdio>
#include <cstring>

#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/schema/schema_generated.h"

#include "cnn_input_lut.h"
#include "cnn_test_images.h"
#include "model_data.h"

namespace {

const char* const kClassNames[4] = {"bird", "cat", "dog", "horse"};

// Activations and kernel scratch.  Internal RAM; the self-test prints how much
// is used, so this can be trimmed.
constexpr size_t kArenaBytes = 72 * 1024;   // self-test: 60,172 bytes used
alignas(16) uint8_t g_arena[kArenaBytes];

tflite::MicroMutableOpResolver<5> g_resolver;
tflite::MicroInterpreter* g_interp = nullptr;
const char* g_location = "none";
char g_summary[64] = "self-test not run";

// Raw RGB -> uint8 model input through the exported LUT (the graph's own
// QUANTIZE op then makes it int8, as on the FPGA).
void load_input(TfLiteTensor* in, const uint8_t* raw) {
  uint8_t* dst = in->data.uint8;
  for (size_t i = 0; i < kCnnInputBytes; ++i) dst[i] = cnn_input_lut[raw[i]];
}

bool run(tflite::MicroInterpreter& interp, const uint8_t* raw, CnnResult& r) {
  const int64_t t0 = esp_timer_get_time();
  load_input(interp.input(0), raw);
  const int64_t t1 = esp_timer_get_time();
  const uint32_t c0 = esp_cpu_get_cycle_count();
  const TfLiteStatus status = interp.Invoke();
  const uint32_t c1 = esp_cpu_get_cycle_count();
  const int64_t t2 = esp_timer_get_time();
  if (status != kTfLiteOk) return false;
  const int8_t* out = interp.output(0)->data.int8;
  r.cls = 0;
  for (int i = 0; i < 4; ++i) {
    r.scores[i] = out[i];
    if (out[i] > out[r.cls]) r.cls = i;
  }
  r.lut_us = t1 - t0;
  r.invoke_us = t2 - t1;
  r.invoke_cycles = c1 - c0;
  return true;
}

struct Trial {
  const char* name;
  const uint8_t* model;
  bool ok = false;
  int64_t first_us = 0, min_us = 0, sum_us = 0;
  uint32_t min_cycles = 0;
  int runs = 0, mismatches = 0;   // images whose 4 scores are not bit-exact
  int class_matches = 0;          // images classified as the reference does
  int max_diff = 0;               // largest |score - reference score|
  size_t arena_used = 0;
};

// Build an interpreter for the model at `model`, run every reference image
// `rounds` times and check the scores against the TFLite reference.
void run_trial(Trial& t, int rounds) {
  const tflite::Model* model = tflite::GetModel(t.model);
  if (model->version() != TFLITE_SCHEMA_VERSION) {
    printf("  %-14s model schema %lu, expected %d\n", t.name,
           (unsigned long)model->version(), TFLITE_SCHEMA_VERSION);
    return;
  }
  tflite::MicroInterpreter interp(model, g_resolver, g_arena, kArenaBytes);
  if (interp.AllocateTensors() != kTfLiteOk) {
    printf("  %-14s AllocateTensors failed (arena %u bytes)\n", t.name, (unsigned)kArenaBytes);
    return;
  }
  t.arena_used = interp.arena_used_bytes();
  for (int round = 0; round < rounds; ++round) {
    for (unsigned i = 0; i < CNN_TEST_IMAGE_COUNT; ++i) {
      CnnResult r;
      if (!run(interp, cnn_test_images[i], r)) {
        printf("  %-14s Invoke failed\n", t.name);
        return;
      }
      if (round == 0) {
        const signed char* ref = cnn_test_scores[i];
        int ref_cls = 0;
        for (int k = 1; k < 4; ++k) if (ref[k] > ref[ref_cls]) ref_cls = k;
        if (r.cls == ref_cls) ++t.class_matches;
        for (int k = 0; k < 4; ++k) {
          const int d = r.scores[k] > ref[k] ? r.scores[k] - ref[k] : ref[k] - r.scores[k];
          if (d > t.max_diff) t.max_diff = d;
        }
        if (memcmp(r.scores, ref, 4) != 0) ++t.mismatches;
        if (t.model == g_model)     // print the comparison once
          printf("  image %u: %-5s scores %4d %4d %4d %4d   reference %-5s %4d %4d %4d %4d\n", i,
                 cnn_class_name(r.cls), r.scores[0], r.scores[1], r.scores[2], r.scores[3],
                 cnn_class_name(ref_cls), ref[0], ref[1], ref[2], ref[3]);
        if (i == 0) t.first_us = r.invoke_us;
      }
      if (t.runs == 0 || r.invoke_us < t.min_us) t.min_us = r.invoke_us;
      if (t.runs == 0 || r.invoke_cycles < t.min_cycles) t.min_cycles = r.invoke_cycles;
      t.sum_us += r.invoke_us;
      ++t.runs;
      vTaskDelay(1);    // let the idle task run (plain C takes ~0.2 s per image)
    }
  }
  t.ok = true;
}

#ifndef CNN_TRACE_LAYERS
#define CNN_TRACE_LAYERS 0      // 1: print per-layer sums for scripts/compare_trace.py
#endif

#if CNN_TRACE_LAYERS
// Diagnostic: run reference image 0 keeping every intermediate tensor and
// print each one's byte sum and first values, to compare with the bundle's
// trace.npz (scripts/compare_trace.py) and find the first layer that differs.
void trace_layers(const uint8_t* model_data) {
  constexpr size_t kTraceArena = 2 * 1024 * 1024;
  uint8_t* arena = static_cast<uint8_t*>(heap_caps_aligned_alloc(16, kTraceArena, MALLOC_CAP_SPIRAM));
  if (!arena) return;
  {
    tflite::MicroInterpreter interp(tflite::GetModel(model_data), g_resolver, arena, kTraceArena,
                                    nullptr, nullptr, true);
    if (interp.AllocateTensors() == kTfLiteOk) {
      CnnResult r;
      run(interp, cnn_test_images[0], r);
      for (int idx = 58; idx <= 87; ++idx) {
        TfLiteEvalTensor* t = interp.GetTensor(idx);
        if (!t || !t->dims) continue;
        size_t n = 1;
        for (int d = 0; d < t->dims->size; ++d) n *= t->dims->data[d];
        const int8_t* v = t->data.int8;
        long sum = 0;
        for (size_t i = 0; i < n; ++i) sum += v[i];
        printf("trace tensor_%d n=%u sum=%ld first=%d,%d,%d,%d\n", idx, unsigned(n), sum,
               n > 0 ? v[0] : 0, n > 1 ? v[1] : 0, n > 2 ? v[2] : 0, n > 3 ? v[3] : 0);
      }
    }
  }
  heap_caps_free(arena);
}
#endif

}  // namespace

bool cnn_init() {
  g_resolver.AddQuantize();
  g_resolver.AddConv2D();
  g_resolver.AddDepthwiseConv2D();
  g_resolver.AddMean();
  g_resolver.AddFullyConnected();

  printf("\nCNN self-test: model.tflite %u bytes (SHA-256 %s...), %u MACs, kernels: %s\n",
         (unsigned)g_model_len, MODEL_SHA256_PREFIX, MODEL_MACS, cnn_kernels());

  // Weights straight from flash (through the cache), or copied to PSRAM.
  uint8_t* psram = static_cast<uint8_t*>(heap_caps_aligned_alloc(16, g_model_len, MALLOC_CAP_SPIRAM));
  if (psram) memcpy(psram, g_model, g_model_len);

  Trial trials[2];
  trials[0].name = "flash";
  trials[0].model = g_model;
  trials[1].name = "PSRAM";
  trials[1].model = psram;
  const int kRounds = 4;
  for (Trial& t : trials) {
    if (!t.model) { printf("  %-14s no memory\n", t.name); continue; }
    run_trial(t, kRounds);
  }

  printf("  %-8s %-12s %-10s %-10s %-10s %-12s %s\n", "weights", "scores", "first ms", "min ms",
         "avg ms", "min cycles", "arena");
  Trial* best = nullptr;
  for (Trial& t : trials) {
    if (!t.ok) continue;
    printf("  %-8s %-12s %-10.2f %-10.2f %-10.2f %-12lu %u bytes\n", t.name,
           t.mismatches ? "close" : "exact (5/5)", t.first_us / 1000.0, t.min_us / 1000.0,
           t.sum_us / 1000.0 / t.runs, (unsigned long)t.min_cycles, (unsigned)t.arena_used);
    if (!best || t.sum_us / t.runs < best->sum_us / best->runs) best = &t;
  }
  if (!best) return false;
#if CNN_TRACE_LAYERS
  if (best->mismatches) trace_layers(best->model);
#endif

  static const tflite::Model* model = tflite::GetModel(best->model);
  g_interp = new tflite::MicroInterpreter(model, g_resolver, g_arena, kArenaBytes);
  if (g_interp->AllocateTensors() != kTfLiteOk) return false;
  g_location = best->name;
  snprintf(g_summary, sizeof(g_summary), "%d/5 classes, scores +-%d, CNN %.1f ms",
           best->class_matches, best->max_diff, best->min_us / 1000.0);
  if (psram && best->model != psram) heap_caps_free(psram);
  printf("  using weights in %s; %d/5 classes as the FPGA, %d/5 bit-exact, scores within %d\n"
         "  (TFLM/ESP-NN requantize with double rounding; the reference and the FPGA use single\n"
         "   rounding for CONV_2D and FULLY_CONNECTED, so scores can differ by a few counts)\n\n",
         g_location, best->class_matches, 5 - best->mismatches, best->max_diff);
  return true;
}

void cnn_downscale(const uint8_t* pixels, int depth, uint8_t out[kCnnInputBytes]) {
  constexpr int kBlock = kImgW / kCnnW;   // 5
  uint32_t acc[kCnnW * 3];
  const uint32_t n = kBlock * kBlock, half = n / 2;
  for (int by = 0; by < kCnnW; ++by) {
    memset(acc, 0, sizeof(acc));
    for (int y = by * kBlock; y < (by + 1) * kBlock; ++y) {
      if (depth == 24) {
        const uint8_t* p = pixels + static_cast<size_t>(y) * kImgW * 3;
        for (int x = 0; x < kImgW; ++x, p += 3) {
          uint32_t* a = &acc[(x / kBlock) * 3];
          a[0] += p[0]; a[1] += p[1]; a[2] += p[2];
        }
      } else {
        const uint8_t* p = pixels + static_cast<size_t>(y) * kImgW * 2;
        for (int x = 0; x < kImgW; ++x, p += 2) {
          const uint32_t px = (uint32_t(p[0]) << 8) | p[1];   // RGB565, high byte first
          const uint32_t r5 = px >> 11, g6 = (px >> 5) & 0x3F, b5 = px & 0x1F;
          uint32_t* a = &acc[(x / kBlock) * 3];
          a[0] += (r5 << 3) | (r5 >> 2);
          a[1] += (g6 << 2) | (g6 >> 4);
          a[2] += (b5 << 3) | (b5 >> 2);
        }
      }
    }
    uint8_t* o = out + static_cast<size_t>(by) * kCnnW * 3;
    for (int i = 0; i < kCnnW * 3; ++i) o[i] = static_cast<uint8_t>((acc[i] + half) / n);
  }
}

bool cnn_classify(const uint8_t raw[kCnnInputBytes], CnnResult& result) {
  return g_interp && run(*g_interp, raw, result);
}

const char* cnn_class_name(int cls) { return (cls >= 0 && cls < 4) ? kClassNames[cls] : "?"; }

const char* cnn_kernels() {
#if CONFIG_NN_OPTIMIZED
  return "ESP-NN S3 vector";
#else
  return "plain C (ESP-NN ANSI)";
#endif
}

const char* cnn_model_location() { return g_location; }

const char* cnn_selftest_summary() { return g_summary; }
