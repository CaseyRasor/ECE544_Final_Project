/**
 * @file    sw_jpeg.c
 * @brief   Baseline JPEG decoder in plain C for the MicroBlaze (see sw_jpeg.h).
 *
 * @date    06-Dec-2026
 * @version 1.0
 *
 * @detail
 * Stages, per 8x8 block: Huffman decoding of the DC difference and the AC
 * run/size codes (9-bit lookup table, bit-serial beyond 9 bits), dequantise
 * into natural order, then the separable integer IDCT of libjpeg's
 * jidctint.c (13-bit constants, 2 extra bits between the passes).  Per MCU:
 * replicate the subsampled chroma and convert JFIF YCbCr to RGB565 with
 * 16-bit fixed-point factors.
 */
/* SPDX-License-Identifier: MIT */

#include <stdbool.h>
#include <string.h>
#include "sw_jpeg.h"

/* ---------------- tables and state ---------------- */

/* natural (row-major) index of zigzag position k */
static const u8 ZZ[64] = {
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63
};

#define LOOK_BITS 9

typedef struct {
    bool  defined;
    u8    look_len[1 << LOOK_BITS];     /* 0: code longer than LOOK_BITS */
    u8    look_val[1 << LOOK_BITS];
    s32   maxcode[18];                  /* largest code of each length, -1 if none */
    s32   valoff[17];                   /* vals index = code + valoff[len] */
    u8    vals[256];
} Huff;

typedef struct {
    u8  id, h, v, tq, td, ta;
    s32 pred;                           /* DC predictor */
} Comp;

static u16  qt[4][64];                  /* natural order */
static bool qt_defined[4];
static Huff hdc[4], hac[4];
static Comp comp[3];
static u32  ncomp, width, height, hmax, vmax, restart_interval;

/* MCU sample planes: up to 16 x 16 per component */
static u8 plane[3][256];

/* bit reader */
static const u8 *bp, *bend;
static u32 bitbuf;                      /* MSB-aligned */
static s32 bitcnt;
static bool at_marker;                  /* a marker was reached: feed zero bits */

static u32 (*clk)(void);

/* ---------------- bit reader ---------------- */

static void bits_fill(void)
{
    while (bitcnt <= 24) {
        u32 b = 0U;
        if (!at_marker && bp < bend) {
            b = *bp;
            if (b == 0xFFU) {
                const u32 next = (bp + 1 < bend) ? bp[1] : 0xD9U;
                if (next == 0x00U) bp += 2;             /* stuffed byte */
                else { at_marker = true; b = 0U; }
            } else {
                bp++;
            }
        }
        bitbuf |= b << (24 - bitcnt);
        bitcnt += 8;
    }
}

static inline u32 bits_get(u32 n)
{
    u32 v;
    if (n == 0U) return 0U;
    bits_fill();
    v = bitbuf >> (32U - n);
    bitbuf <<= n;
    bitcnt -= (s32)n;
    return v;
}

/* the decoded value of an n-bit magnitude field */
static inline s32 extend(u32 v, u32 n)
{
    return (n != 0U && v < (1U << (n - 1U))) ? (s32)v - (s32)(1U << n) + 1 : (s32)v;
}

/* one Huffman symbol, -1 on a bad code */
static s32 huff_decode(const Huff *h)
{
    bits_fill();
    const u32 look = bitbuf >> (32U - LOOK_BITS);
    const u32 len  = h->look_len[look];
    if (len != 0U) {
        bitbuf <<= len;
        bitcnt -= (s32)len;
        return h->look_val[look];
    }
    for (u32 l = LOOK_BITS + 1U; l <= 16U; l++) {
        const s32 code = (s32)(bitbuf >> (32U - l));
        if (code <= h->maxcode[l]) {
            bitbuf <<= l;
            bitcnt -= (s32)l;
            return h->vals[code + h->valoff[l]];
        }
    }
    return -1;
}

static bool huff_build(Huff *h, const u8 *counts, const u8 *vals, u32 nvals)
{
    u32 code = 0U, k = 0U;
    memset(h->look_len, 0, sizeof h->look_len);
    memcpy(h->vals, vals, nvals);
    for (u32 l = 1U; l <= 16U; l++) {
        h->valoff[l] = (s32)k - (s32)code;
        h->maxcode[l] = -1;
        for (u32 i = 0; i < counts[l - 1U]; i++, k++, code++) {
            if (code >= (1U << l)) return false;            /* over-subscribed */
            if (l <= LOOK_BITS) {
                const u32 first = code << (LOOK_BITS - l), n = 1U << (LOOK_BITS - l);
                for (u32 j = 0; j < n; j++) {
                    h->look_len[first + j] = (u8)l;
                    h->look_val[first + j] = vals[k];
                }
            }
            h->maxcode[l] = (s32)code;
        }
        code <<= 1;
    }
    h->maxcode[17] = 0x7FFFFFFF;
    h->defined = true;
    return true;
}

/* ---------------- IDCT (libjpeg jidctint.c, "islow") ---------------- */

#define CONST_BITS  13
#define PASS1_BITS  2
#define FIX_0_298631336  2446
#define FIX_0_390180644  3196
#define FIX_0_541196100  4433
#define FIX_0_765366865  6270
#define FIX_0_899976223  7373
#define FIX_1_175875602  9633
#define FIX_1_501321110  12299
#define FIX_1_847759065  15137
#define FIX_1_961570560  16069
#define FIX_2_053119869  16819
#define FIX_2_562915447  20995
#define FIX_3_072711026  25172
#define DESCALE(x, n)    (((x) + (1 << ((n) - 1))) >> (n))

static inline u8 clamp8(s32 v) { return (u8)((v < 0) ? 0 : (v > 255) ? 255 : v); }

/* in: 64 dequantised coefficients, natural order; out: 8x8 samples at stride */
static void idct8x8(const s32 *in, u8 *out, u32 stride)
{
    s32 ws[64];

    /* pass 1: columns, results scaled up by 2^PASS1_BITS */
    for (u32 c = 0; c < 8U; c++) {
        const s32 *p = &in[c];
        s32 *w = &ws[c];
        if (p[8] == 0 && p[16] == 0 && p[24] == 0 && p[32] == 0 &&
            p[40] == 0 && p[48] == 0 && p[56] == 0) {
            const s32 dc = p[0] * (1 << PASS1_BITS);
            for (u32 r = 0; r < 8U; r++) w[r * 8U] = dc;
            continue;
        }
        s32 z2 = p[16], z3 = p[48];
        s32 z1 = (z2 + z3) * FIX_0_541196100;
        s32 tmp2 = z1 + z3 * (-FIX_1_847759065);
        s32 tmp3 = z1 + z2 * FIX_0_765366865;
        z2 = p[0]; z3 = p[32];
        s32 tmp0 = (z2 + z3) * (1 << CONST_BITS);
        s32 tmp1 = (z2 - z3) * (1 << CONST_BITS);
        const s32 tmp10 = tmp0 + tmp3, tmp13 = tmp0 - tmp3;
        const s32 tmp11 = tmp1 + tmp2, tmp12 = tmp1 - tmp2;

        tmp0 = p[56]; tmp1 = p[40]; tmp2 = p[24]; tmp3 = p[8];
        z1 = tmp0 + tmp3; z2 = tmp1 + tmp2;
        z3 = tmp0 + tmp2; s32 z4 = tmp1 + tmp3;
        const s32 z5 = (z3 + z4) * FIX_1_175875602;
        tmp0 *= FIX_0_298631336; tmp1 *= FIX_2_053119869;
        tmp2 *= FIX_3_072711026; tmp3 *= FIX_1_501321110;
        z1 *= -FIX_0_899976223; z2 *= -FIX_2_562915447;
        z3 *= -FIX_1_961570560; z4 *= -FIX_0_390180644;
        z3 += z5; z4 += z5;
        tmp0 += z1 + z3; tmp1 += z2 + z4;
        tmp2 += z2 + z3; tmp3 += z1 + z4;

        w[0]  = DESCALE(tmp10 + tmp3, CONST_BITS - PASS1_BITS);
        w[56] = DESCALE(tmp10 - tmp3, CONST_BITS - PASS1_BITS);
        w[8]  = DESCALE(tmp11 + tmp2, CONST_BITS - PASS1_BITS);
        w[48] = DESCALE(tmp11 - tmp2, CONST_BITS - PASS1_BITS);
        w[16] = DESCALE(tmp12 + tmp1, CONST_BITS - PASS1_BITS);
        w[40] = DESCALE(tmp12 - tmp1, CONST_BITS - PASS1_BITS);
        w[24] = DESCALE(tmp13 + tmp0, CONST_BITS - PASS1_BITS);
        w[32] = DESCALE(tmp13 - tmp0, CONST_BITS - PASS1_BITS);
    }

    /* pass 2: rows, remove the PASS1_BITS and the factor 8, level shift */
    for (u32 r = 0; r < 8U; r++) {
        const s32 *w = &ws[r * 8U];
        u8 *o = &out[r * stride];
        s32 z2 = w[2], z3 = w[6];
        s32 z1 = (z2 + z3) * FIX_0_541196100;
        s32 tmp2 = z1 + z3 * (-FIX_1_847759065);
        s32 tmp3 = z1 + z2 * FIX_0_765366865;
        s32 tmp0 = (w[0] + w[4]) * (1 << CONST_BITS);
        s32 tmp1 = (w[0] - w[4]) * (1 << CONST_BITS);
        const s32 tmp10 = tmp0 + tmp3, tmp13 = tmp0 - tmp3;
        const s32 tmp11 = tmp1 + tmp2, tmp12 = tmp1 - tmp2;

        tmp0 = w[7]; tmp1 = w[5]; tmp2 = w[3]; tmp3 = w[1];
        z1 = tmp0 + tmp3; z2 = tmp1 + tmp2;
        z3 = tmp0 + tmp2; s32 z4 = tmp1 + tmp3;
        const s32 z5 = (z3 + z4) * FIX_1_175875602;
        tmp0 *= FIX_0_298631336; tmp1 *= FIX_2_053119869;
        tmp2 *= FIX_3_072711026; tmp3 *= FIX_1_501321110;
        z1 *= -FIX_0_899976223; z2 *= -FIX_2_562915447;
        z3 *= -FIX_1_961570560; z4 *= -FIX_0_390180644;
        z3 += z5; z4 += z5;
        tmp0 += z1 + z3; tmp1 += z2 + z4;
        tmp2 += z2 + z3; tmp3 += z1 + z4;

        const int sh = CONST_BITS + PASS1_BITS + 3;
        o[0] = clamp8(DESCALE(tmp10 + tmp3, sh) + 128);
        o[7] = clamp8(DESCALE(tmp10 - tmp3, sh) + 128);
        o[1] = clamp8(DESCALE(tmp11 + tmp2, sh) + 128);
        o[6] = clamp8(DESCALE(tmp11 - tmp2, sh) + 128);
        o[2] = clamp8(DESCALE(tmp12 + tmp1, sh) + 128);
        o[5] = clamp8(DESCALE(tmp12 - tmp1, sh) + 128);
        o[3] = clamp8(DESCALE(tmp13 + tmp0, sh) + 128);
        o[4] = clamp8(DESCALE(tmp13 - tmp0, sh) + 128);
    }
}

/* ---------------- blocks and MCUs ---------------- */

static inline u32 now(void) { return clk ? clk() : 0U; }

static bool decode_block(Comp *c, u8 *out, u32 stride, SwJpegTimes *t)
{
    s32 coef[64];
    const u16 *q = qt[c->tq];
    const u32 t0 = now();

    memset(coef, 0, sizeof coef);
    s32 s = huff_decode(&hdc[c->td]);
    if (s < 0 || s > 11) return false;
    c->pred += extend(bits_get((u32)s), (u32)s);
    coef[0] = c->pred * q[0];
    for (u32 k = 1; k < 64U; ) {
        const s32 rs = huff_decode(&hac[c->ta]);
        if (rs < 0) return false;
        const u32 r = (u32)rs >> 4, sz = (u32)rs & 15U;
        if (sz == 0U) {
            if (r != 15U) break;            /* end of block */
            k += 16U;
            continue;
        }
        k += r;
        if (k > 63U) return false;
        const u32 n = ZZ[k];
        coef[n] = extend(bits_get(sz), sz) * q[n];
        k++;
    }
    const u32 t1 = now();
    idct8x8(coef, out, stride);
    if (t) { t->entropy += t1 - t0; t->idct += now() - t1; }
    return true;
}

/* JFIF YCbCr -> RGB565 for one MCU at sample (x0, y0) */
static void mcu_color(u16 *out, u32 outw, u32 x0, u32 y0)
{
    const u32 mw = 8U * hmax, mh = 8U * vmax;
    const u32 sx1 = (hmax / comp[1 % ncomp].h) >> 1, sy1 = (vmax / comp[1 % ncomp].v) >> 1;
    const u32 sx2 = (hmax / comp[2 % ncomp].h) >> 1, sy2 = (vmax / comp[2 % ncomp].v) >> 1;
    const u32 w0 = 8U * comp[0].h, w1 = 8U * comp[1 % ncomp].h, w2 = 8U * comp[2 % ncomp].h;
    const u32 sx0 = (hmax / comp[0].h) >> 1, sy0 = (vmax / comp[0].v) >> 1;

    for (u32 py = 0; py < mh && y0 + py < height; py++) {
        u16 *o = &out[(y0 + py) * outw + x0];
        const u8 *ry  = &plane[0][(py >> sy0) * w0];
        const u8 *rcb = &plane[1][(py >> sy1) * w1];
        const u8 *rcr = &plane[2][(py >> sy2) * w2];
        for (u32 px = 0; px < mw && x0 + px < width; px++) {
            const s32 y = ry[px >> sx0];
            s32 r, g, b;
            if (ncomp == 1U) {
                r = g = b = y;
            } else {
                const s32 cb = (s32)rcb[px >> sx1] - 128, cr = (s32)rcr[px >> sx2] - 128;
                r = y + ((91881 * cr + 32768) >> 16);
                g = y - ((22554 * cb + 46802 * cr + 32768) >> 16);
                b = y + ((116130 * cb + 32768) >> 16);
            }
            const u32 R = clamp8(r), G = clamp8(g), B = clamp8(b);
            o[px] = (u16)(((R & 0xF8U) << 8) | ((G & 0xFCU) << 3) | (B >> 3));
        }
    }
}

/* the entropy-coded scan after an SOS segment */
static int decode_scan(u16 *out, u32 outw, SwJpegTimes *t)
{
    const u32 mcux = (width + 8U * hmax - 1U) / (8U * hmax);
    const u32 mcuy = (height + 8U * vmax - 1U) / (8U * vmax);
    u32 todo = restart_interval;

    bitbuf = 0U; bitcnt = 0; at_marker = false;
    for (u32 i = 0; i < ncomp; i++) comp[i].pred = 0;

    for (u32 my = 0; my < mcuy; my++) {
        for (u32 mx = 0; mx < mcux; mx++) {
            if (restart_interval != 0U) {
                if (todo == 0U) {
                    /* drop the padding bits, skip the RSTn marker, reset DC */
                    bitbuf = 0U; bitcnt = 0; at_marker = false;
                    while (bp + 1 < bend && !(bp[0] == 0xFFU && bp[1] >= 0xD0U && bp[1] <= 0xD7U)) bp++;
                    if (bp + 1 >= bend) return SWJPEG_ERR_DATA;
                    bp += 2;
                    for (u32 i = 0; i < ncomp; i++) comp[i].pred = 0;
                    todo = restart_interval;
                }
                todo--;
            }
            for (u32 i = 0; i < ncomp; i++) {
                Comp *c = &comp[i];
                const u32 stride = 8U * c->h;
                for (u32 v = 0; v < c->v; v++)
                    for (u32 h = 0; h < c->h; h++)
                        if (!decode_block(c, &plane[i][v * 8U * stride + h * 8U], stride, t))
                            return SWJPEG_ERR_DATA;
            }
            const u32 t0 = now();
            mcu_color(out, outw, mx * 8U * hmax, my * 8U * vmax);
            if (t) t->color += now() - t0;
        }
    }
    return SWJPEG_OK;
}

/* ---------------- markers ---------------- */

static inline u32 rd16(const u8 *p) { return ((u32)p[0] << 8) | p[1]; }

int sw_jpeg_decode(const u8 *Data, u32 Len, u16 *Out, u32 OutW, u32 OutH,
                   u32 (*Clock)(void), SwJpegTimes *Times)
{
    const u8 *p = Data, *const end = Data + Len;
    bool have_frame = false;

    clk = Clock;
    if (Times) memset(Times, 0, sizeof *Times);
    memset(qt_defined, 0, sizeof qt_defined);
    for (u32 i = 0; i < 4U; i++) { hdc[i].defined = false; hac[i].defined = false; }
    restart_interval = 0U;

    if (Len < 4U || p[0] != 0xFFU || p[1] != 0xD8U) return SWJPEG_ERR_FORMAT;
    p += 2;

    for (;;) {
        while (p < end && *p != 0xFFU) p++;             /* to the next marker */
        while (p < end && *p == 0xFFU) p++;             /* fill bytes */
        if (p >= end) return SWJPEG_ERR_FORMAT;
        const u32 m = *p++;
        if (m == 0xD8U || (m >= 0xD0U && m <= 0xD7U) || m == 0x01U) continue;  /* no length */
        if (m == 0xD9U) return SWJPEG_ERR_FORMAT;       /* EOI before the scan */
        if (p + 2 > end) return SWJPEG_ERR_FORMAT;
        const u32 seglen = rd16(p);
        const u8 *seg = p + 2, *const segend = p + seglen;
        if (seglen < 2U || segend > end) return SWJPEG_ERR_FORMAT;

        switch (m) {
        case 0xC0U: case 0xC1U: {                       /* baseline / extended Huffman */
            if (seglen < 8U || seg[0] != 8U) return SWJPEG_ERR_UNSUPPORTED;
            height = rd16(seg + 1);
            width  = rd16(seg + 3);
            ncomp  = seg[5];
            if (ncomp != 1U && ncomp != 3U) return SWJPEG_ERR_UNSUPPORTED;
            if (seglen < 8U + 3U * ncomp) return SWJPEG_ERR_FORMAT;
            hmax = vmax = 1U;
            for (u32 i = 0; i < ncomp; i++) {
                comp[i].id = seg[6 + 3 * i];
                comp[i].h  = (ncomp == 1U) ? 1U : seg[7 + 3 * i] >> 4;
                comp[i].v  = (ncomp == 1U) ? 1U : seg[7 + 3 * i] & 15U;
                comp[i].tq = seg[8 + 3 * i] & 3U;
                if (comp[i].h < 1U || comp[i].h > 2U || comp[i].v < 1U || comp[i].v > 2U)
                    return SWJPEG_ERR_UNSUPPORTED;
                if (comp[i].h > hmax) hmax = comp[i].h;
                if (comp[i].v > vmax) vmax = comp[i].v;
            }
            if (width != OutW || height != OutH) return SWJPEG_ERR_SIZE;
            have_frame = true;
            break;
        }
        case 0xC4U: {                                   /* DHT */
            const u8 *q = seg;
            while (q < segend) {
                if (q + 17 > segend) return SWJPEG_ERR_FORMAT;
                const u32 tc = q[0] >> 4, th = q[0] & 15U;
                u32 n = 0U;
                for (u32 i = 1; i <= 16U; i++) n += q[i];
                if (tc > 1U || th > 3U || n > 256U || q + 17 + n > segend) return SWJPEG_ERR_FORMAT;
                if (!huff_build(tc ? &hac[th] : &hdc[th], q + 1, q + 17, n)) return SWJPEG_ERR_FORMAT;
                q += 17 + n;
            }
            break;
        }
        case 0xDBU: {                                   /* DQT */
            const u8 *q = seg;
            while (q < segend) {
                const u32 pq = q[0] >> 4, tq = q[0] & 15U;
                if (pq > 1U || tq > 3U || q + 1 + 64 * (pq + 1U) > segend) return SWJPEG_ERR_FORMAT;
                for (u32 k = 0; k < 64U; k++)
                    qt[tq][ZZ[k]] = pq ? (u16)rd16(q + 1 + 2 * k) : q[1 + k];
                qt_defined[tq] = true;
                q += 1 + 64 * (pq + 1U);
            }
            break;
        }
        case 0xDDU:                                     /* DRI */
            if (seglen < 4U) return SWJPEG_ERR_FORMAT;
            restart_interval = rd16(seg);
            break;
        case 0xDAU: {                                   /* SOS: decode and finish */
            if (!have_frame) return SWJPEG_ERR_FORMAT;
            if (seg[0] != ncomp) return SWJPEG_ERR_UNSUPPORTED;     /* one interleaved scan */
            for (u32 i = 0; i < ncomp; i++) {
                const u32 id = seg[1 + 2 * i], tables = seg[2 + 2 * i];
                if (id != comp[i].id) return SWJPEG_ERR_UNSUPPORTED;
                comp[i].td = (u8)(tables >> 4);
                comp[i].ta = (u8)(tables & 15U);
                if (comp[i].td > 3U || comp[i].ta > 3U || !hdc[comp[i].td].defined ||
                    !hac[comp[i].ta].defined || !qt_defined[comp[i].tq])
                    return SWJPEG_ERR_FORMAT;
            }
            bp = segend;
            bend = end;
            return decode_scan(Out, OutW, Times);
        }
        case 0xC2U: case 0xC3U: case 0xC5U: case 0xC6U: case 0xC7U:
        case 0xC9U: case 0xCAU: case 0xCBU: case 0xCDU: case 0xCEU: case 0xCFU:
            return SWJPEG_ERR_UNSUPPORTED;              /* progressive, lossless, arithmetic */
        default:
            break;                                      /* APPn, COM, ...: skip */
        }
        p = segend;
    }
}

const char *sw_jpeg_error(int Code)
{
    switch (Code) {
    case SWJPEG_OK:              return "ok";
    case SWJPEG_ERR_FORMAT:      return "not a valid JPEG";
    case SWJPEG_ERR_UNSUPPORTED: return "unsupported JPEG (not baseline 8-bit, or odd sampling)";
    case SWJPEG_ERR_SIZE:        return "wrong image size";
    case SWJPEG_ERR_DATA:        return "bad or truncated image data";
    default:                     return "error";
    }
}
