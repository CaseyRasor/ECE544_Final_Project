/**
 * @file    sw_cnn.c
 * @brief   The FPGA's MobileNet CNN in plain C (see sw_cnn.h)
 *
 * Arithmetic, as the RTL requantizer (and scripts/fpga_reference.py):
 *   CONV_2D, FULLY_CONNECTED  acc = sum((x - iz) * w) + bias,
 *                             y = (acc * M + 2^(30+s)) >> (31+s)   (single rounding)
 *   DEPTHWISE_CONV_2D         h = (acc * M + 2^30) >> 31, then a rounding divide by 2^s
 *   MEAN (4x4)                (sum(x + 128) + 9) >> 4, minus 128
 *   then + output zero point and clamp.
 * Padding: the input is offset by pady/padx at the top/left; anything outside
 * it (top/left padding and the bottom/right overhang) contributes zero.
 * Activations are int8, height x width x channels (TFLite's NHWC).
 *
 * Written for clarity with the obvious loop-level care (no SIMD, no assembly):
 * this is the plain-software baseline the accelerator is compared against.
 * Signed right shifts are arithmetic (gcc).
 *
 * Glossary used below:
 *   iz / oz   input / output zero point (int8 quantization offset)
 *   M, s      per-channel requantization multiplier (Q31) and right shift,
 *             stored in swcnn_qmul[] / swcnn_qshift[] at index qbase + channel
 *   clo/chi   clamp limits after the zero point is added (fused ReLU6 range)
 *   ic / oc   input / output channel count
 */
#include "sw_cnn.h"

/*
 * Ping-pong activation buffers.  Each layer reads from one and writes to the
 * other, then the pointers swap, so the whole network needs only two buffers
 * sized for the largest activation tensor (SWCNN_ACT_MAX bytes each).  They are
 * static (in .bss, i.e. DDR2 on the MicroBlaze) rather than on the task stack.
 */
static int8_t buf_a[SWCNN_ACT_MAX];
static int8_t buf_b[SWCNN_ACT_MAX];

/*
 * Final step of every requantization: add the layer's output zero point and
 * saturate to its clamp range [clo, chi].  The clamp range also implements the
 * fused activation (ReLU / ReLU6) because TFLite folds it into these limits.
 */
static inline int32_t clamp(int32_t y, const SwCnnLayer *L)
{
    y += L->oz;
    if (y < L->clo) y = L->clo;
    if (y > L->chi) y = L->chi;
    return y;
}

/* CONV_2D / FULLY_CONNECTED: single rounding */
/*
 * Scales the 32-bit accumulator back to int8 for output channel q.  The product
 * acc * M is formed in 64 bits; adding 2^(30+s) before shifting right by (31+s)
 * rounds half-up in a single step (this matches the RTL requantizer exactly).
 */
static inline int8_t requant(int32_t acc, uint32_t q, const SwCnnLayer *L)
{
    const uint32_t s = swcnn_qshift[q];
    const int64_t prod = (int64_t)acc * swcnn_qmul[q];
    return (int8_t)clamp((int32_t)((prod + ((int64_t)1 << (30 + s))) >> (31 + s)), L);
}

/* DEPTHWISE_CONV_2D: TFLite's double rounding */
/*
 * The depthwise layers were quantized by TFLite's reference kernel, which rounds
 * twice: first a rounding Q31 multiply ("high"), then a rounding right shift by
 * s.  The second step is TFLite's RoundingDivideByPOT: the remainder (high &
 * mask) is compared against half the divisor, with the threshold nudged by one
 * for negative values so that ties round away from zero.  Reproducing this
 * exactly is what keeps the software scores bit-identical to the hardware.
 */
static inline int8_t requant_dw(int32_t acc, uint32_t q, const SwCnnLayer *L)
{
    const int32_t s = swcnn_qshift[q];
    const int32_t high = (int32_t)(((int64_t)acc * swcnn_qmul[q] + ((int64_t)1 << 30)) >> 31);
    const int32_t mask = (int32_t)((1U << s) - 1U);
    const int32_t y = (high >> s) + ((high & mask) > ((mask >> 1) + (high < 0)));
    return (int8_t)clamp(y, L);
}

/*
 * Standard (dense) convolution, used for the first 3x3 stride-2 layer and for
 * every 1x1 pointwise layer of MobileNet.
 *   Weights layout: [oc][kh][kw][ic] starting at swcnn_weights[L->woff].
 *   Input layout:   [ih][iw][ic] (NHWC), output layout [oh][ow][oc].
 */
static void conv(const SwCnnLayer *L, const int8_t *in, int8_t *out)
{
    const int8_t *const W = &swcnn_weights[L->woff];
    const int32_t ic = L->ic, iz = L->iz;
    int16_t xs[256];			/* one input pixel minus iz (1x1 layers) */

    if (L->kh == 1 && L->kw == 1 && L->stride == 1) {
        /* pointwise: every output pixel is ic -> oc dot products */
        /*
         * Fast path.  For a 1x1 kernel there is no spatial window or padding,
         * so each output pixel is just oc dot products against the same input
         * vector.  Subtracting the zero point once per pixel (into xs[]) instead
         * of once per multiply removes most of the inner-loop work.
         */
        const int32_t n = (int32_t)L->oh * L->ow;
        for (int32_t p = 0; p < n; p++) {
            const int8_t *x = &in[p * ic];
            for (int32_t c = 0; c < ic; c++) xs[c] = (int16_t)(x[c] - iz);
            const int8_t *w = W;
            for (int32_t o = 0; o < L->oc; o++) {
                /* Start from the bias, accumulate ic products, requantize. */
                int32_t acc = swcnn_bias[L->qbase + o];
                for (int32_t c = 0; c < ic; c++) acc += xs[c] * w[c];
                w += ic;            /* next output channel's weight row */
                *out++ = requant(acc, L->qbase + o, L);
            }
        }
        return;
    }

    /*
     * General path (kh x kw window with stride and padding).  Output pixels are
     * produced in raster order, all output channels of a pixel at a time, so
     * `out` simply advances sequentially in NHWC order.
     */
    for (int32_t oy = 0; oy < L->oh; oy++) {
        for (int32_t ox = 0; ox < L->ow; ox++) {
            for (int32_t o = 0; o < L->oc; o++) {
                int32_t acc = swcnn_bias[L->qbase + o];
                for (int32_t ky = 0; ky < L->kh; ky++) {
                    /* Input row under kernel row ky; skip rows in the padding. */
                    const int32_t iy = oy * L->stride + ky - L->pady;
                    if (iy < 0 || iy >= L->ih) continue;
                    for (int32_t kx = 0; kx < L->kw; kx++) {
                        /* Input column under kernel column kx; padding adds 0. */
                        const int32_t ix = ox * L->stride + kx - L->padx;
                        if (ix < 0 || ix >= L->iw) continue;
                        const int8_t *x = &in[(iy * L->iw + ix) * ic];
                        const int8_t *w = &W[((o * L->kh + ky) * L->kw + kx) * ic];
                        for (int32_t c = 0; c < ic; c++) acc += (x[c] - iz) * w[c];
                    }
                }
                *out++ = requant(acc, L->qbase + o, L);
            }
        }
    }
}

/*
 * Depthwise convolution: each channel c is filtered by its own kh x kw kernel
 * and never mixes with other channels (MobileNet's 3x3 "dw" layers).  Input and
 * output channel counts are equal (C = oc).
 *   Weights layout: [kh][kw][C], i.e. the channel index is fastest.
 */
static void depthwise(const SwCnnLayer *L, const int8_t *in, int8_t *out)
{
    const int8_t *const W = &swcnn_weights[L->woff];	/* [kh][kw][C] */
    const int32_t C = L->oc, iz = L->iz;

    for (int32_t oy = 0; oy < L->oh; oy++) {
        for (int32_t ox = 0; ox < L->ow; ox++) {
            for (int32_t c = 0; c < C; c++) {
                int32_t acc = swcnn_bias[L->qbase + c];
                for (int32_t ky = 0; ky < L->kh; ky++) {
                    /* Same window / padding rules as conv() above. */
                    const int32_t iy = oy * L->stride + ky - L->pady;
                    if (iy < 0 || iy >= L->ih) continue;
                    for (int32_t kx = 0; kx < L->kw; kx++) {
                        const int32_t ix = ox * L->stride + kx - L->padx;
                        if (ix < 0 || ix >= L->iw) continue;
                        acc += (in[(iy * L->iw + ix) * C + c] - iz) * W[(ky * L->kw + kx) * C + c];
                    }
                }
                /* Depthwise layers use TFLite's double-rounding requantizer. */
                *out++ = requant_dw(acc, L->qbase + c, L);
            }
        }
    }
}

/*
 * Global average pool over the final 4x4 feature map (TFLite MEAN).
 * Each int8 value is shifted to unsigned (+128) so the sum is non-negative,
 * then divided by 16 (>> 4) with the same rounding constant (+9) the model's
 * reference output uses, and shifted back to int8 (-128).
 */
static void mean(const SwCnnLayer *L, const int8_t *in, int8_t *out)
{
    const int32_t C = L->ic, n = (int32_t)L->ih * L->iw;
    for (int32_t c = 0; c < C; c++) {
        int32_t s = 0;
        for (int32_t p = 0; p < n; p++) s += in[p * C + c] + 128;
        out[c] = (int8_t)(((s + 9) >> 4) - 128);
    }
}

/*
 * Classifier head: a dense layer from the pooled feature vector (ic values) to
 * the 4 class logits.  Weights are stored row-major as [oc][ic].
 */
static void fully_connected(const SwCnnLayer *L, const int8_t *in, int8_t *out)
{
    const int8_t *w = &swcnn_weights[L->woff];	/* [oc][ic] */
    for (int32_t o = 0; o < L->oc; o++) {
        int32_t acc = swcnn_bias[L->qbase + o];
        for (int32_t c = 0; c < L->ic; c++) acc += (in[c] - L->iz) * w[c];
        w += L->ic;
        out[o] = requant(acc, L->qbase + o, L);
    }
}

/*
 * Run the whole network on one 128x128 RGB888 image.
 *   1. Convert each 8-bit pixel channel to the model's int8 input through a
 *      256-entry LUT (this is the hardware's "layer 0").
 *   2. Walk the generated layer table, dispatching on layer kind and swapping
 *      the ping-pong buffers after each layer.
 *   3. Copy out the 4 logits and return the index of the first maximum (ties go
 *      to the lower class index, matching the hardware's argmax).
 * If a clock callback and tick array are supplied, a timestamp is recorded
 * after each step for per-layer profiling (see SWCNN_TICKS in sw_cnn.h).
 */
uint32_t sw_cnn_run(const uint8_t *rgb, int8_t scores[SWCNN_CLASSES],
                    SwCnnClock now, uint32_t *ticks)
{
    int8_t *x = buf_a, *y = buf_b;   /* x = current input, y = current output */

    if (now && ticks) ticks[0] = now();
    for (uint32_t i = 0; i < SWCNN_INPUT_BYTES; i++)	/* layer 0: LUT + quantize */
        x[i] = swcnn_pixel_lut[rgb[i]];
    if (now && ticks) ticks[1] = now();

    for (uint32_t n = 0; n < SWCNN_LAYERS; n++) {
        const SwCnnLayer *L = &swcnn_layers[n];
        /* kind codes come from sw_cnn_model.h: 1 conv, 2 dw, 3 mean, 4 FC */
        switch (L->kind) {
        case 1:  conv(L, x, y);            break;
        case 2:  depthwise(L, x, y);       break;
        case 3:  mean(L, x, y);            break;
        default: fully_connected(L, x, y); break;
        }
        /* This layer's output becomes the next layer's input. */
        int8_t *t = x; x = y; y = t;
        if (now && ticks) ticks[n + 2] = now();
    }

    /* After the swap, x holds the final layer's output: the class logits. */
    uint32_t best = 0;
    for (uint32_t i = 0; i < SWCNN_CLASSES; i++) {
        scores[i] = x[i];
        if (x[i] > x[best]) best = i;   /* strict '>' keeps the first maximum */
    }
    return best;
}
