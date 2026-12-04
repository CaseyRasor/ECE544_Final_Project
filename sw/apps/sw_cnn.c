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
 */
#include "sw_cnn.h"

static int8_t buf_a[SWCNN_ACT_MAX];
static int8_t buf_b[SWCNN_ACT_MAX];

static inline int32_t clamp(int32_t y, const SwCnnLayer *L)
{
    y += L->oz;
    if (y < L->clo) y = L->clo;
    if (y > L->chi) y = L->chi;
    return y;
}

/* CONV_2D / FULLY_CONNECTED: single rounding */
static inline int8_t requant(int32_t acc, uint32_t q, const SwCnnLayer *L)
{
    const uint32_t s = swcnn_qshift[q];
    const int64_t prod = (int64_t)acc * swcnn_qmul[q];
    return (int8_t)clamp((int32_t)((prod + ((int64_t)1 << (30 + s))) >> (31 + s)), L);
}

/* DEPTHWISE_CONV_2D: TFLite's double rounding */
static inline int8_t requant_dw(int32_t acc, uint32_t q, const SwCnnLayer *L)
{
    const int32_t s = swcnn_qshift[q];
    const int32_t high = (int32_t)(((int64_t)acc * swcnn_qmul[q] + ((int64_t)1 << 30)) >> 31);
    const int32_t mask = (int32_t)((1U << s) - 1U);
    const int32_t y = (high >> s) + ((high & mask) > ((mask >> 1) + (high < 0)));
    return (int8_t)clamp(y, L);
}

static void conv(const SwCnnLayer *L, const int8_t *in, int8_t *out)
{
    const int8_t *const W = &swcnn_weights[L->woff];
    const int32_t ic = L->ic, iz = L->iz;
    int16_t xs[256];			/* one input pixel minus iz (1x1 layers) */

    if (L->kh == 1 && L->kw == 1 && L->stride == 1) {
        /* pointwise: every output pixel is ic -> oc dot products */
        const int32_t n = (int32_t)L->oh * L->ow;
        for (int32_t p = 0; p < n; p++) {
            const int8_t *x = &in[p * ic];
            for (int32_t c = 0; c < ic; c++) xs[c] = (int16_t)(x[c] - iz);
            const int8_t *w = W;
            for (int32_t o = 0; o < L->oc; o++) {
                int32_t acc = swcnn_bias[L->qbase + o];
                for (int32_t c = 0; c < ic; c++) acc += xs[c] * w[c];
                w += ic;
                *out++ = requant(acc, L->qbase + o, L);
            }
        }
        return;
    }

    for (int32_t oy = 0; oy < L->oh; oy++) {
        for (int32_t ox = 0; ox < L->ow; ox++) {
            for (int32_t o = 0; o < L->oc; o++) {
                int32_t acc = swcnn_bias[L->qbase + o];
                for (int32_t ky = 0; ky < L->kh; ky++) {
                    const int32_t iy = oy * L->stride + ky - L->pady;
                    if (iy < 0 || iy >= L->ih) continue;
                    for (int32_t kx = 0; kx < L->kw; kx++) {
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

static void depthwise(const SwCnnLayer *L, const int8_t *in, int8_t *out)
{
    const int8_t *const W = &swcnn_weights[L->woff];	/* [kh][kw][C] */
    const int32_t C = L->oc, iz = L->iz;

    for (int32_t oy = 0; oy < L->oh; oy++) {
        for (int32_t ox = 0; ox < L->ow; ox++) {
            for (int32_t c = 0; c < C; c++) {
                int32_t acc = swcnn_bias[L->qbase + c];
                for (int32_t ky = 0; ky < L->kh; ky++) {
                    const int32_t iy = oy * L->stride + ky - L->pady;
                    if (iy < 0 || iy >= L->ih) continue;
                    for (int32_t kx = 0; kx < L->kw; kx++) {
                        const int32_t ix = ox * L->stride + kx - L->padx;
                        if (ix < 0 || ix >= L->iw) continue;
                        acc += (in[(iy * L->iw + ix) * C + c] - iz) * W[(ky * L->kw + kx) * C + c];
                    }
                }
                *out++ = requant_dw(acc, L->qbase + c, L);
            }
        }
    }
}

static void mean(const SwCnnLayer *L, const int8_t *in, int8_t *out)
{
    const int32_t C = L->ic, n = (int32_t)L->ih * L->iw;
    for (int32_t c = 0; c < C; c++) {
        int32_t s = 0;
        for (int32_t p = 0; p < n; p++) s += in[p * C + c] + 128;
        out[c] = (int8_t)(((s + 9) >> 4) - 128);
    }
}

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

uint32_t sw_cnn_run(const uint8_t *rgb, int8_t scores[SWCNN_CLASSES],
                    SwCnnClock now, uint32_t *ticks)
{
    int8_t *x = buf_a, *y = buf_b;

    if (now && ticks) ticks[0] = now();
    for (uint32_t i = 0; i < SWCNN_INPUT_BYTES; i++)	/* layer 0: LUT + quantize */
        x[i] = swcnn_pixel_lut[rgb[i]];
    if (now && ticks) ticks[1] = now();

    for (uint32_t n = 0; n < SWCNN_LAYERS; n++) {
        const SwCnnLayer *L = &swcnn_layers[n];
        switch (L->kind) {
        case 1:  conv(L, x, y);            break;
        case 2:  depthwise(L, x, y);       break;
        case 3:  mean(L, x, y);            break;
        default: fully_connected(L, x, y); break;
        }
        int8_t *t = x; x = y; y = t;
        if (now && ticks) ticks[n + 2] = now();
    }

    uint32_t best = 0;
    for (uint32_t i = 0; i < SWCNN_CLASSES; i++) {
        scores[i] = x[i];
        if (x[i] > x[best]) best = i;
    }
    return best;
}
