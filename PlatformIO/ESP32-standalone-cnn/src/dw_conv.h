// DEPTHWISE_CONV_2D with ESP-NN's kernels and a strip-tiled, dual-core path
// for 8-channel 3x3 layers (see dw_conv.cpp).
#pragma once
#include "tensorflow/lite/micro/micro_common.h"

TFLMRegistration cnn_register_depthwise_conv();
