// TensorFlow Lite Micro runner for the shared int8 MobileNetV1-0.25 (128x128).
//
// Same model file, weights, input LUT and downscale as the FPGA accelerator.
// The FPGA RTL is bit-exact with TFLite's builtin kernels; TFLM with ESP-NN
// does the same integer arithmetic except for rounding in one place: it
// requantizes CONV_2D and FULLY_CONNECTED with TFLite's classic double
// rounding, where the FPGA (and TFLite's builtin kernels) round once.  Scores
// can therefore differ by a few counts; the boot self-test reports how far
// they are from the FPGA's on the 5 reference images, and
// scripts/compare_esp32_fpga.py measures class agreement on many more.
#include "cnn.h"

#include <cstdio>
#include <cstring>

#include "esp_cpu.h"
#include "esp_nn_multicore.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "tensorflow/lite/micro/kernels/conv.h"
#include "tensorflow/lite/micro/kernels/kernel_util.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/micro_profiler_interface.h"
#include "tensorflow/lite/micro/micro_allocator.h"
#include "tensorflow/lite/micro/schema/schema_generated.h"

#include "cnn_input_lut.h"
#include "arena_planner.h"
#include "dw_conv.h"
#include "cnn_test_images.h"
#include "model_data.h"

static_assert(sizeof(cnn_test_images[0]) == kCnnInputBytes, "fixtures are not 128x128 RGB");

namespace {

const char* const kClassNames[4] = {"bird", "cat", "dog", "horse"};

tflite::MicroMutableOpResolver<5> g_resolver;
tflite::MicroInterpreter* g_interp = nullptr;
SemaphoreHandle_t g_lock = nullptr;          // one inference at a time
char g_location[64] = "none";
char g_summary[64] = "self-test not run";

// Raw RGB -> uint8 model input through the exported LUT (the graph's own
// QUANTIZE op then subtracts 128, giving exactly the FPGA's pixels.mem).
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

// One placement of the weights (flash or a PSRAM copy) and the tensor arena
// (internal RAM or PSRAM).
struct Trial {
  const char* weights;
  const uint8_t* model;
  const char* arena_name;
  uint8_t* arena;
  size_t arena_bytes;
  int cores;                      // 1, or 2 with ESP-NN's dual-core worker
  bool ok = false;
  int64_t first_us = 0, min_us = 0, sum_us = 0;
  uint32_t min_cycles = 0;
  int runs = 0, mismatches = 0;   // images whose 4 scores are not bit-exact
  int class_matches = 0;          // images classified as the FPGA does
  int max_diff = 0;               // largest |score - FPGA score|
  size_t arena_used = 0;
};

// Build an interpreter, run every reference image `rounds` times and compare
// the scores with the FPGA's (the fixtures are the FPGA's golden scores).
void run_trial(Trial& t, int rounds, bool print_scores) {
  const tflite::Model* model = tflite::GetModel(t.model);
  if (model->version() != TFLITE_SCHEMA_VERSION) {
    printf("  model schema %lu, expected %d\n", (unsigned long)model->version(), TFLITE_SCHEMA_VERSION);
    return;
  }
  ArenaPlanner planner;
  tflite::MicroInterpreter interp(model, g_resolver,
                                  tflite::MicroAllocator::Create(t.arena, t.arena_bytes, &planner));
  if (interp.AllocateTensors() != kTfLiteOk) {
    printf("  %s/%s: AllocateTensors failed (arena %u bytes)\n", t.weights, t.arena_name,
           (unsigned)t.arena_bytes);
    return;
  }
  t.arena_used = interp.arena_used_bytes();
  for (int round = 0; round < rounds; ++round) {
    for (unsigned i = 0; i < CNN_TEST_IMAGE_COUNT; ++i) {
      CnnResult r;
      if (!run(interp, cnn_test_images[i], r)) {
        printf("  %s/%s: Invoke failed\n", t.weights, t.arena_name);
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
        if (print_scores)
          printf("  image %u: %-5s scores %4d %4d %4d %4d   FPGA %-5s %4d %4d %4d %4d\n", i,
                 cnn_class_name(r.cls), r.scores[0], r.scores[1], r.scores[2], r.scores[3],
                 cnn_class_name(ref_cls), ref[0], ref[1], ref[2], ref[3]);
        if (i == 0) t.first_us = r.invoke_us;
      }
      if (t.runs == 0 || r.invoke_us < t.min_us) t.min_us = r.invoke_us;
      if (t.runs == 0 || r.invoke_cycles < t.min_cycles) t.min_cycles = r.invoke_cycles;
      t.sum_us += r.invoke_us;
      ++t.runs;
      vTaskDelay(1);    // let the idle task run (plain C takes ~1 s per image)
    }
  }
  t.ok = true;
}

// Arena size the model needs: allocate once in a generous PSRAM arena.
size_t measure_arena(const uint8_t* model_data) {
  constexpr size_t kProbe = 1024 * 1024;
  uint8_t* probe = static_cast<uint8_t*>(heap_caps_aligned_alloc(16, kProbe, MALLOC_CAP_SPIRAM));
  if (!probe) return 0;
  size_t used = 0;
  {
    ArenaPlanner planner;
    tflite::MicroInterpreter interp(tflite::GetModel(model_data), g_resolver,
                                    tflite::MicroAllocator::Create(probe, kProbe, &planner));
    if (interp.AllocateTensors() == kTfLiteOk) used = interp.arena_used_bytes();
  }
  heap_caps_free(probe);
  return used;
}

// CONV_2D is ESP-NN's op, wrapped for one measurement: with g_hot_weights
// set, each conv's weights (8 KB or more, within g_hot_budget) are copied to
// internal RAM on first use and the op reads them from there.
TFLMRegistration g_conv_stock;
bool g_hot_weights = false;
size_t g_hot_budget = 0, g_hot_used = 0, g_hot_peak = 0;
int g_hot_layers = 0;
void* g_hot_bufs[48];

TfLiteStatus conv_invoke(TfLiteContext* context, TfLiteNode* node) {
  if (g_hot_weights) {
    auto* f = const_cast<TfLiteEvalTensor*>(tflite::micro::GetEvalInput(context, node, 1));
    if (f && f->data.data && !esp_ptr_internal(f->data.data)) {
      size_t n = 1;
      for (int d = 0; d < f->dims->size; ++d) n *= size_t(f->dims->data[d]);
      if (n >= 8192 && g_hot_used + n <= g_hot_budget && g_hot_layers < 48) {
        void* p = heap_caps_aligned_alloc(16, n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (p) {
          memcpy(p, f->data.data, n);
          f->data.data = p;
          g_hot_bufs[g_hot_layers++] = p;
          g_hot_used += n;
          if (g_hot_used > g_hot_peak) g_hot_peak = g_hot_used;
        }
      }
    }
  }
  return g_conv_stock.invoke(context, node);
}

void hot_weights_free() {
  for (int i = 0; i < g_hot_layers; ++i) heap_caps_free(g_hot_bufs[i]);
  g_hot_used = 0;
}

// Per-layer CPU cycles: TFLM calls BeginEvent/EndEvent around every operator.
class LayerProfiler : public tflite::MicroProfilerInterface {
 public:
  static constexpr int kMax = 64;
  uint32_t BeginEvent(const char* tag) override {
    if (n_ >= kMax) return kMax;
    tags_[n_] = tag;
    start_[n_] = esp_cpu_get_cycle_count();
    return uint32_t(n_++);
  }
  void EndEvent(uint32_t h) override {
    if (h < uint32_t(kMax)) cycles_[h] = esp_cpu_get_cycle_count() - start_[h];
  }
  void reset() { n_ = 0; }
  int count() const { return n_; }
  const char* tag(int i) const { return tags_[i]; }
  uint32_t cycles(int i) const { return cycles_[i]; }

 private:
  int n_ = 0;
  const char* tags_[kMax] = {};
  uint32_t start_[kMax] = {}, cycles_[kMax] = {};
};

LayerProfiler g_profiler;

// Run reference image 0 once with the profiler and print every operator:
// shapes from the flatbuffer, MACs, cycles and share of the total.
void profile_layers(const uint8_t* model_data, uint8_t* arena, size_t arena_bytes) {
  const tflite::Model* model = tflite::GetModel(model_data);
  ArenaPlanner planner;
  tflite::MicroInterpreter interp(model, g_resolver,
                                  tflite::MicroAllocator::Create(arena, arena_bytes, &planner), nullptr,
                                  &g_profiler);
  if (interp.AllocateTensors() != kTfLiteOk) return;
  CnnResult r;
  run(interp, cnn_test_images[0], r);    // warm the caches
  g_profiler.reset();
  run(interp, cnn_test_images[0], r);
  const auto* sg = model->subgraphs()->Get(0);
  const auto* ops = sg->operators();
  auto dims = [&](int t, int* d) {
    const auto* sh = sg->tensors()->Get(t)->shape();
    int n = sh ? int(sh->size()) : 0;
    for (int i = 0; i < 4; ++i) d[i] = i < n ? sh->Get(i) : 1;
    return n;
  };
  uint64_t total = 0;
  for (int i = 0; i < g_profiler.count(); ++i) total += g_profiler.cycles(i);
  printf("  per-layer profile (image 0, %lu cycles in Invoke, %llu in operators):\n"
         "   #  op                 input        output       filter      MACs      cycles    ms     %%   cyc/MAC\n",
         (unsigned long)r.invoke_cycles, (unsigned long long)total);
  for (int i = 0; i < g_profiler.count() && i < int(ops->size()); ++i) {
    const auto* op = ops->Get(i);
    int in[4], out[4], f[4] = {1, 1, 1, 1};
    dims(op->inputs()->Get(0), in);
    dims(op->outputs()->Get(0), out);
    if (op->inputs()->size() > 1) dims(op->inputs()->Get(1), f);
    const char* tag = g_profiler.tag(i);
    uint32_t macs = 0;
    if (!strcmp(tag, "CONV_2D")) macs = uint32_t(out[1]) * out[2] * out[3] * f[1] * f[2] * f[3];
    else if (!strcmp(tag, "DEPTHWISE_CONV_2D")) macs = uint32_t(out[1]) * out[2] * out[3] * f[1] * f[2];
    else if (!strcmp(tag, "FULLY_CONNECTED")) macs = uint32_t(f[0]) * f[1];
    const uint32_t c = g_profiler.cycles(i);
    printf("  %2d  %-18s %3dx%3dx%-3d  %3dx%3dx%-3d  %dx%dx%-4d %8lu  %9lu  %5.2f  %4.1f  %s",
           i, tag, in[1], in[2], in[3], out[1], out[2], out[3], f[1], f[2], f[3],
           (unsigned long)macs, (unsigned long)c, c / 240000.0, 100.0 * c / total, macs ? "" : "-\n");
    if (macs) printf("%.2f\n", double(c) / macs);
  }
}

#ifndef CNN_TRACE_LAYERS
#define CNN_TRACE_LAYERS 0      // 1: print per-layer sums for scripts/compare_trace.py
#endif

#if CNN_TRACE_LAYERS
// Diagnostic: run reference image 0 keeping every intermediate tensor and
// print each one's byte sum and first values.
void trace_layers(const uint8_t* model_data) {
  constexpr size_t kTraceArena = 4 * 1024 * 1024;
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
  g_lock = xSemaphoreCreateMutex();
  g_resolver.AddQuantize();
  g_conv_stock = tflite::Register_CONV_2D();
  TFLMRegistration conv = g_conv_stock;
  conv.invoke = conv_invoke;
  g_resolver.AddConv2D(conv);
  g_resolver.AddDepthwiseConv2D(cnn_register_depthwise_conv());   // dw_conv.cpp
  g_resolver.AddMean();
  g_resolver.AddFullyConnected();

  printf("\nCNN self-test: Verilog-MobileNet %s, model.tflite %u bytes (SHA-256 %s...),\n"
         "  %u MACs per image, %dx%d input, kernels: %s\n",
         MODEL_COMMIT, (unsigned)g_model_len, MODEL_SHA256_PREFIX, MODEL_MACS, kCnnW, kCnnW,
         cnn_kernels());

  const size_t used = measure_arena(g_model);
  if (!used) {
    printf("  could not size the tensor arena\n");
    return false;
  }
  const size_t arena_bytes = (used + 1024 + 15) & ~size_t(15);

  // Weights straight from flash (through the cache), or copied to PSRAM.
  // Arena in internal RAM (if it fits) or in PSRAM.
  uint8_t* psram_model = static_cast<uint8_t*>(heap_caps_aligned_alloc(16, g_model_len, MALLOC_CAP_SPIRAM));
  if (psram_model) memcpy(psram_model, g_model, g_model_len);
  uint8_t* arena_int = static_cast<uint8_t*>(
      heap_caps_aligned_alloc(16, arena_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  uint8_t* arena_ext = static_cast<uint8_t*>(heap_caps_aligned_alloc(16, arena_bytes, MALLOC_CAP_SPIRAM));
  printf("  tensor arena %u bytes (%s in internal RAM; internal free after it %u, largest block %u)\n",
         unsigned(arena_bytes), arena_int ? "fits" : "does NOT fit",
         unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
         unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));

  Trial trials[8] = {
      {"flash", g_model, "internal", arena_int, arena_bytes, 1},
      {"PSRAM", psram_model, "internal", arena_int, arena_bytes, 1},
      {"flash", g_model, "PSRAM", arena_ext, arena_bytes, 1},
      {"PSRAM", psram_model, "PSRAM", arena_ext, arena_bytes, 1},
      {"flash", g_model, "internal", arena_int, arena_bytes, 2},
      {"PSRAM", psram_model, "internal", arena_int, arena_bytes, 2},
      {"flash", g_model, "PSRAM", arena_ext, arena_bytes, 2},
      {"PSRAM", psram_model, "PSRAM", arena_ext, arena_bytes, 2},
  };
  const int kRounds = 3;
  bool printed = false;
  for (Trial& t : trials) {
    if (!t.model || !t.arena) {
      printf("  weights %s, arena %s: no memory\n", t.weights, t.arena_name);
      continue;
    }
    // ESP-NN's worker runs on the other core from the caller (cnn_init runs
    // on core 1, like every later inference, so the worker is on core 0).
    if (t.cores == 2 && !esp_nn_dual_core_active()) {
      esp_nn_dual_core_enable();
      // ESP-NN grows the worker's private scratch on demand, internal RAM
      // first; it needs ~27 KB here, which internal RAM is short of once
      // Wi-Fi runs.  Asking once for more than any free internal block puts
      // it in PSRAM, and every later request fits in that buffer.
      const size_t kWorkerScratch = 32 * 1024;
      const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
      esp_nn_dual_core_scratch(int(largest + 16 > kWorkerScratch ? largest + 16 : kWorkerScratch));
      if (!esp_nn_dual_core_active()) {
        printf("  dual core: ESP-NN worker could not start\n");
        break;
      }
    }
    run_trial(t, kRounds, !printed);
    printed = printed || t.ok;
  }

  // Measurement only: the same as "PSRAM, internal, 2 cores" but with the
  // larger CONV_2D weights copied into internal RAM, as far as it has room
  // now, before Wi-Fi.  Once Wi-Fi runs there is no room for this, so it is
  // never kept; it shows what internal-RAM weights would be worth.
  Trial hot = {"PSRAM+int", psram_model, "internal", arena_int, arena_bytes, 2};
  if (psram_model && arena_int && esp_nn_dual_core_active()) {
    g_hot_budget = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) > 32 * 1024
                       ? heap_caps_get_free_size(MALLOC_CAP_INTERNAL) - 32 * 1024 : 0;
    g_hot_weights = true;
    run_trial(hot, kRounds, false);
    g_hot_weights = false;
    hot_weights_free();
  }

  printf("  %-8s %-9s %-6s %-12s %-9s %-9s %-9s %-11s %s\n", "weights", "arena", "cores", "scores",
         "first ms", "min ms", "avg ms", "min cycles", "arena used");
  // Wi-Fi, lwIP and the web server still need internal RAM after this
  // (measured with the 126 KB arena and both cores: 46 KB free once
  // everything runs, 15 KB at the low point): an internal arena is only kept if
  // this much stays free; otherwise the fastest PSRAM-arena placement is used.
  constexpr size_t kKeepInternal = 96 * 1024;
  const size_t internal_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  const bool internal_ok = arena_int && internal_free >= kKeepInternal;
  Trial* best = nullptr;
  for (Trial& t : trials) {
    if (!t.ok) continue;
    printf("  %-8s %-9s %-6d %-12s %-9.2f %-9.2f %-9.2f %-11lu %u\n", t.weights, t.arena_name,
           t.cores, t.mismatches ? "close" : "exact (5/5)", t.first_us / 1000.0, t.min_us / 1000.0,
           t.sum_us / 1000.0 / t.runs, (unsigned long)t.min_cycles, (unsigned)t.arena_used);
    if (t.arena == arena_int && !internal_ok) continue;
    if (!best || t.sum_us / t.runs < best->sum_us / best->runs) best = &t;
  }
  if (hot.ok)
    printf("  %-8s %-9s %-6d %-12s %-9.2f %-9.2f %-9.2f %-11lu %u   (measurement only: %u KB of conv "
           "weights in internal RAM, %d layers; no room once Wi-Fi runs)\n",
           hot.weights, hot.arena_name, hot.cores, hot.mismatches ? "close" : "exact (5/5)",
           hot.first_us / 1000.0, hot.min_us / 1000.0, hot.sum_us / 1000.0 / hot.runs,
           (unsigned long)hot.min_cycles, (unsigned)hot.arena_used, unsigned(g_hot_peak / 1024),
           g_hot_layers);
  if (!best) return false;
  if (arena_int && !internal_ok)
    printf("  internal arena not kept: only %u bytes of internal RAM would stay free (need %u)\n",
           unsigned(internal_free), unsigned(kKeepInternal));
#if CNN_TRACE_LAYERS
  if (best->mismatches) trace_layers(best->model);
#endif

  if (best->cores == 1) esp_nn_dual_core_disable();
  profile_layers(best->model, best->arena, best->arena_bytes);

  // Keep the fastest placement; free the rest.
  static const tflite::Model* model = tflite::GetModel(best->model);
  static ArenaPlanner planner;
  g_interp = new tflite::MicroInterpreter(
      model, g_resolver, tflite::MicroAllocator::Create(best->arena, best->arena_bytes, &planner));
  if (g_interp->AllocateTensors() != kTfLiteOk) return false;
  if (psram_model && best->model != psram_model) heap_caps_free(psram_model);
  if (arena_int && best->arena != arena_int) heap_caps_free(arena_int);
  if (arena_ext && best->arena != arena_ext) heap_caps_free(arena_ext);
  snprintf(g_location, sizeof(g_location), "weights %s, arena %s, %d core%s", best->weights,
           best->arena_name, best->cores, best->cores == 2 ? "s" : "");
  snprintf(g_summary, sizeof(g_summary), "%d/5 classes as FPGA, scores +-%d, CNN %.1f ms",
           best->class_matches, best->max_diff, best->min_us / 1000.0);
  printf("  using %s: %d/5 classes as the FPGA, %d/5 scores bit-exact, scores within %d\n"
         "  (TFLM/ESP-NN requantize CONV_2D and FULLY_CONNECTED with double rounding; the FPGA\n"
         "   and TFLite's builtin kernels round once, so scores can differ by a few counts)\n\n",
         g_location, best->class_matches, 5 - best->mismatches, best->max_diff);
  return true;
}

bool cnn_classify(const uint8_t* raw, CnnResult& result) {
  if (!g_interp) return false;
  xSemaphoreTake(g_lock, portMAX_DELAY);
  const bool ok = run(*g_interp, raw, result);
  xSemaphoreGive(g_lock);
  return ok;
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

