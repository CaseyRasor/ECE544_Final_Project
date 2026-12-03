// DEPTHWISE_CONV_2D for TFLM with ESP-NN, plus a strip-tiled, dual-core path
// for 3x3 layers with 8 channels.
//
// Based on esp-tflite-micro's kernels/esp_nn/depthwise_conv.cc (Apache-2.0),
// int8 only.  Every layer runs ESP-NN's own kernels, so results are
// bit-identical to the stock op.  The one difference is the 8-channel 3x3 case
// (this model's first depthwise layer, 64x64x8): ESP-NN converts the whole
// input to int16 (64 KB of scratch) and runs one core.  Here the same int16
// assembly kernel runs on strips of output rows: each strip converts only the
// input rows it needs (10 rows for 8 output rows) into a small tile, and the
// two halves of the image run on the two cores (ESP-NN's dual-core worker),
// each with its own tile.  Scratch: ~21 KB instead of ~67 KB.
#include "dw_conv.h"

#include <cstring>

#include "esp_nn.h"
#include "esp_nn_multicore.h"
#include "tensorflow/lite/micro/kernels/depthwise_conv.h"
#include "tensorflow/lite/micro/kernels/internal/reference/integer_ops/depthwise_conv.h"
#include "tensorflow/lite/micro/kernels/kernel_util.h"
#include "tensorflow/lite/micro/micro_log.h"

extern "C" {
// ESP-NN's S3 assembly (esp_nn_depthwise_conv_s16_mult1_3x3_esp32s3.S and
// esp_nn_common_functions_esp32s3.S); the prototypes are the ones ESP-NN's
// own esp_nn_depthwise_conv_s8_esp32s3.c declares.
void esp_nn_depthwise_conv_s16_mult1_3x3_esp32s3(
    const int16_t* input_data, const uint16_t input_wd, const uint16_t input_ht,
    const uint16_t channels, const uint16_t pad_wd, const uint16_t pad_ht,
    const uint16_t stride_wd, const uint16_t stride_ht, const int16_t* filter_data,
    const int32_t* bias, int8_t* out_data, const uint16_t out_wd, const uint16_t out_ht,
    const int32_t out_offset, const int32_t* out_shift, const int32_t* out_mult,
    const int32_t activation_min, const int32_t activation_max);
void esp_nn_s8_to_s16_esp32s3(const int8_t* src, int16_t* dst, const int size);
void esp_nn_aligned_s8_to_s16_with_offset_esp32s3(const int8_t* src, int16_t* dst,
                                                  const int size, const int32_t offset);
}

namespace {

using namespace tflite;

constexpr int kStripRows = 8;   // output rows per strip

struct NodeData {
  OpDataConv op_data;
  int buffer_idx;     // scratch (stock ESP-NN size, or filter + two tiles)
  bool strip;         // the strip-tiled 8-channel path
  int tile_bytes;     // one int16 tile (per core)
};

struct Geometry {
  int in_w, in_h, ch, out_w, out_h, stride_w, stride_h, pad_w, pad_h;
};

// 3x3, one filter per channel, 8 or 10 channels (ESP-NN's int16 route: below
// 12 channels it does not pad to 16), rows of whole 16-byte blocks so that
// every strip starts aligned.
bool use_strips(const TfLiteDepthwiseConvParams& p, int ch, int in_w, int fw, int fh) {
  return p.depth_multiplier == 1 && fw == 3 && fh == 3 && ch % 8 == 0 && ch < 12 &&
         p.dilation_width_factor == 1 && p.dilation_height_factor == 1 &&
         (in_w * ch) % 16 == 0;
}

int strip_in_rows(int stride_h) { return (kStripRows - 1) * stride_h + 3; }

struct StripJob {
  const Geometry* g;
  const int8_t* input;
  int32_t input_offset;
  const int16_t* filter16;
  const int32_t* bias;
  int8_t* output;
  const NodeData* data;
  int16_t* tile;
  int y_begin, y_end;   // output rows
};

void run_strips(const StripJob& j) {
  const Geometry& g = *j.g;
  const int row = g.in_w * g.ch;
  for (int y0 = j.y_begin; y0 < j.y_end; y0 += kStripRows) {
    const int y1 = y0 + kStripRows < j.y_end ? y0 + kStripRows : j.y_end;
    const int top = y0 * g.stride_h - g.pad_h;                 // first input row (may be < 0)
    const int r0 = top > 0 ? top : 0;
    int r1 = (y1 - 1) * g.stride_h - g.pad_h + 3;
    if (r1 > g.in_h) r1 = g.in_h;
    esp_nn_aligned_s8_to_s16_with_offset_esp32s3(j.input + r0 * row, j.tile, (r1 - r0) * row,
                                                 j.input_offset);
    // Rows above r0 (only for the first strip) are padding, as are rows at or
    // past r1 when r1 is the input's last row: the kernel skips taps outside
    // [0, input_ht), exactly as for the whole image.
    esp_nn_depthwise_conv_s16_mult1_3x3_esp32s3(
        j.tile, g.in_w, r1 - r0, g.ch, g.pad_w, r0 - top, g.stride_w, g.stride_h, j.filter16,
        j.bias, j.output + y0 * g.out_w * g.ch, g.out_w, y1 - y0,
        j.data->op_data.output_zero_point, j.data->op_data.per_channel_output_shift,
        j.data->op_data.per_channel_output_multiplier, j.data->op_data.output_activation_min,
        j.data->op_data.output_activation_max);
  }
}

void strip_worker(void* p) { run_strips(*static_cast<const StripJob*>(p)); }

void* Init(TfLiteContext* context, const char*, size_t) {
  return context->AllocatePersistentBuffer(context, sizeof(NodeData));
}

TfLiteStatus Prepare(TfLiteContext* context, TfLiteNode* node) {
  NodeData* data = static_cast<NodeData*>(node->user_data);
  const auto& params = *static_cast<const TfLiteDepthwiseConvParams*>(node->builtin_data);
  MicroContext* mc = GetMicroContext(context);
  TfLiteTensor* output = mc->AllocateTempOutputTensor(node, kDepthwiseConvOutputTensor);
  TfLiteTensor* input = mc->AllocateTempInputTensor(node, kDepthwiseConvInputTensor);
  TfLiteTensor* filter = mc->AllocateTempInputTensor(node, kDepthwiseConvWeightsTensor);
  TF_LITE_ENSURE(context, output && input && filter);
  TF_LITE_ENSURE_EQ(context, input->type, kTfLiteInt8);
  TF_LITE_ENSURE_EQ(context, filter->type, kTfLiteInt8);
  TF_LITE_ENSURE_EQ(context, input->dims->size, 4);
  TF_LITE_ENSURE_EQ(context, filter->dims->size, 4);
  TF_LITE_ENSURE_EQ(context, output->dims->size, 4);
  TF_LITE_ENSURE_EQ(context, filter->quantization.type, kTfLiteAffineQuantization);
  const int in_ch = input->dims->data[3];
  TF_LITE_ENSURE(context, params.depth_multiplier > 0);
  TF_LITE_ENSURE_EQ(context, filter->dims->data[3], in_ch * params.depth_multiplier);
  TF_LITE_ENSURE_EQ(context, output->dims->data[3], filter->dims->data[3]);

  const int in_w = input->dims->data[2], in_h = input->dims->data[1];
  const int fw = filter->dims->data[2], fh = filter->dims->data[1];
  const int out_w = output->dims->data[2], out_h = output->dims->data[1];
  const int channels = filter->dims->data[kDepthwiseConvQuantizedDimension];
  data->op_data.per_channel_output_multiplier = static_cast<int32_t*>(
      context->AllocatePersistentBuffer(context, channels * sizeof(int32_t)));
  data->op_data.per_channel_output_shift = static_cast<int32_t*>(
      context->AllocatePersistentBuffer(context, channels * sizeof(int32_t)));
  TF_LITE_ENSURE_STATUS(CalculateOpDataDepthwiseConv(context, node, params, in_w, in_h, fw, fh,
                                                     out_w, out_h, input->type, &data->op_data));

  data->strip = use_strips(params, in_ch, in_w, fw, fh);
  int scratch = 0;
  if (data->strip) {
    data->tile_bytes = strip_in_rows(params.stride_height) * in_w * in_ch * 2;
    scratch = 16 + ((9 * in_ch * 2 + 15) & ~15) + 2 * data->tile_bytes;
  } else {
    data_dims_t in_d = {in_w, in_h, in_ch, 1};
    data_dims_t out_d = {out_w, out_h, output->dims->data[3], 1};
    data_dims_t f_d = {fw, fh, filter->dims->data[3], 0};
    dw_conv_params_t cp = {0, 0, uint16_t(params.depth_multiplier),
                           {uint16_t(params.stride_width), uint16_t(params.stride_height)},
                           {uint16_t(data->op_data.padding.width), uint16_t(data->op_data.padding.height)},
                           {0, 0}, {-128, 127}};
    scratch = esp_nn_get_depthwise_conv_scratch_size(&in_d, &f_d, &out_d, &cp);
  }
  data->buffer_idx = -1;
  if (scratch > 0)
    TF_LITE_ENSURE_STATUS(context->RequestScratchBufferInArena(context, scratch, &data->buffer_idx));

  mc->DeallocateTempTfLiteTensor(input);
  mc->DeallocateTempTfLiteTensor(filter);
  mc->DeallocateTempTfLiteTensor(output);
  return kTfLiteOk;
}

TfLiteStatus Eval(TfLiteContext* context, TfLiteNode* node) {
  const auto& params = *static_cast<const TfLiteDepthwiseConvParams*>(node->builtin_data);
  const NodeData& data = *static_cast<const NodeData*>(node->user_data);
  TfLiteEvalTensor* output = micro::GetEvalOutput(context, node, kDepthwiseConvOutputTensor);
  const TfLiteEvalTensor* input = micro::GetEvalInput(context, node, kDepthwiseConvInputTensor);
  const TfLiteEvalTensor* filter = micro::GetEvalInput(context, node, kDepthwiseConvWeightsTensor);
  const TfLiteEvalTensor* bias =
      NumInputs(node) == 3 ? micro::GetEvalInput(context, node, kDepthwiseConvBiasTensor) : nullptr;

  const int8_t* in = micro::GetTensorData<int8_t>(input);
  int8_t* out = micro::GetTensorData<int8_t>(output);
  const int8_t* w = micro::GetTensorData<int8_t>(filter);
  const int32_t* b = micro::GetOptionalTensorData<int32_t>(bias);
  void* scratch = data.buffer_idx >= 0 ? context->GetScratchBuffer(context, data.buffer_idx) : nullptr;
  const Geometry g = {input->dims->data[2], input->dims->data[1], input->dims->data[3],
                      output->dims->data[2], output->dims->data[1], params.stride_width,
                      params.stride_height, data.op_data.padding.width, data.op_data.padding.height};
  TF_LITE_ENSURE_EQ(context, input->dims->data[0], 1);

  // The int16 kernel loads the input 16 bytes and stores the output 8 bytes
  // at a time; ESP-NN's own path makes the same demand.
  const bool aligned = (reinterpret_cast<uintptr_t>(in) & 15) == 0 &&
                       (reinterpret_cast<uintptr_t>(out) & 7) == 0;
  if (data.strip && aligned && scratch) {
    uint8_t* base = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(scratch) + 15) & ~uintptr_t(15));
    int16_t* filter16 = reinterpret_cast<int16_t*>(base);
    int16_t* tile0 = reinterpret_cast<int16_t*>(base + ((9 * g.ch * 2 + 15) & ~15));
    int16_t* tile1 = reinterpret_cast<int16_t*>(reinterpret_cast<uint8_t*>(tile0) + data.tile_bytes);
    esp_nn_s8_to_s16_esp32s3(w, filter16, 9 * g.ch);
    StripJob job = {&g, in, -data.op_data.input_zero_point, filter16, b, out, &data, tile0, 0, g.out_h};
    // Split at a strip boundary near the middle; the worker core takes the top.
    const int half = (g.out_h / 2 + kStripRows - 1) / kStripRows * kStripRows;
    if (g.out_h >= 2 * kStripRows && esp_nn_dual_core_begin()) {
      StripJob top = job;
      top.tile = tile1;
      top.y_end = half;
      if (esp_nn_dual_core_run(strip_worker, &top)) {
        job.y_begin = half;
        run_strips(job);
        esp_nn_dual_core_wait();
        esp_nn_dual_core_end();
        return kTfLiteOk;
      }
      esp_nn_dual_core_end();
    }
    run_strips(job);
    return kTfLiteOk;
  }
  if (data.strip) {
    // Unaligned tensors (never seen with this model): no ESP-NN scratch was
    // reserved for its int16 route, so use TFLite's reference kernel.
    micro::reference_integer_ops::DepthwiseConvPerChannel(
        micro::DepthwiseConvParamsQuantized(params, data.op_data), data.op_data.per_channel_output_multiplier,
        data.op_data.per_channel_output_shift, micro::GetTensorShape(input), in,
        micro::GetTensorShape(filter), w, micro::GetTensorShape(bias), b,
        micro::GetTensorShape(output), out);
    return kTfLiteOk;
  }

  esp_nn_set_depthwise_conv_scratch_buf(scratch);
  data_dims_t in_d = {uint16_t(g.in_w), uint16_t(g.in_h), uint16_t(g.ch), 1};
  data_dims_t out_d = {uint16_t(g.out_w), uint16_t(g.out_h), uint16_t(output->dims->data[3]), 1};
  data_dims_t f_d = {uint16_t(filter->dims->data[2]), uint16_t(filter->dims->data[1]),
                     uint16_t(filter->dims->data[3]), 0};
  dw_conv_params_t cp = {-data.op_data.input_zero_point, data.op_data.output_zero_point,
                         uint16_t(params.depth_multiplier),
                         {uint16_t(g.stride_w), uint16_t(g.stride_h)},
                         {uint16_t(g.pad_w), uint16_t(g.pad_h)}, {0, 0},
                         {data.op_data.output_activation_min, data.op_data.output_activation_max}};
  quant_data_t q = {data.op_data.per_channel_output_shift, data.op_data.per_channel_output_multiplier};
  esp_nn_depthwise_conv_s8(&in_d, in, &f_d, w, b, &out_d, out, &cp, &q);
  return kTfLiteOk;
}

}  // namespace

TFLMRegistration cnn_register_depthwise_conv() {
  return tflite::micro::RegisterOp(Init, Prepare, Eval);
}
