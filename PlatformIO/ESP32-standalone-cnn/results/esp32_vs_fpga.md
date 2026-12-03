# ESP32-S3 vs FPGA: the same 128x128 MobileNet

Model: Verilog-MobileNet 9a02349, `mobilenet025-animals128-seed7`, SHA-256 9a1128ab01852c3c..., 13,315,072 MACs per image.
ESP32: ESP-NN S3 vector, weights PSRAM, arena internal, 2 cores, 240 MHz. FPGA: 8-lane `cnn_core`, 150 MHz.

112 images: the 8 demo photos, 12 variants of each (RGB565), and each original as RGB888.

| | ESP32-S3 | FPGA |
|---|---|---|
| Correct class (of 112) | 112 | 112 |
| CNN time per image | 33.02 ms (min 32.73, max 33.48) | 11.19 ms (1,678,363 cycles) |
| Speed-up | 1x | 3.0x |

- Same class on both: **112/112**
- Identical int8 scores: 2/112; largest score difference 4 (count by max |diff|: 0: 2, 1: 59, 2: 42, 3: 6, 4: 3)
- ESP32 CNN input identical to the FPGA downscaler's (CRC-32): 112/112
- ESP32 downscale 18.69 ms (RGB565), input LUT 1.48 ms

Scores can differ by a few counts because TFLM/ESP-NN requantize CONV_2D and
FULLY_CONNECTED with double rounding, where the FPGA (like TFLite's builtin kernels) rounds once.

| Image | Variant | Label | FPGA | FPGA scores | ESP32 | ESP32 scores | ESP32 ms |
|---|---|---|---|---|---|---|---|
| bird 1.jpg | original | bird | bird | [76, -73, -52, -38] | bird | [78, -74, -51, -38] | 33.03 |
| bird 1.jpg | mirror | bird | bird | [74, -88, -44, -31] | bird | [76, -88, -44, -33] | 33.38 |
| bird 1.jpg | crop-center | bird | bird | [84, -64, -49, -48] | bird | [84, -63, -49, -49] | 32.87 |
| bird 1.jpg | crop-tl | bird | bird | [93, -55, -52, -38] | bird | [94, -53, -52, -38] | 32.95 |
| bird 1.jpg | crop-tr | bird | bird | [84, -67, -71, -31] | bird | [84, -67, -71, -30] | 32.96 |
| bird 1.jpg | crop-bl | bird | bird | [79, -64, -52, -31] | bird | [79, -64, -52, -30] | 32.82 |
| bird 1.jpg | crop-br | bird | bird | [69, -62, -64, -29] | bird | [69, -61, -64, -31] | 32.94 |
| bird 1.jpg | bright-0.8 | bird | bird | [79, -75, -49, -41] | bird | [82, -76, -49, -42] | 33.10 |
| bird 1.jpg | bright-1.2 | bird | bird | [72, -70, -46, -32] | bird | [72, -71, -46, -33] | 33.20 |
| bird 1.jpg | rotate-8 | bird | bird | [83, -72, -64, -48] | bird | [84, -72, -64, -49] | 33.05 |
| bird 1.jpg | rotate+8 | bird | bird | [74, -57, -43, -32] | bird | [73, -56, -43, -32] | 32.79 |
| bird 1.jpg | mirror-crop | bird | bird | [78, -88, -50, -31] | bird | [77, -89, -49, -30] | 33.03 |
| bird 1.jpg | contrast-0.8 | bird | bird | [72, -69, -50, -40] | bird | [72, -69, -49, -40] | 33.01 |
| bird 1.jpg | rgb888 | bird | bird | [76, -73, -52, -38] | bird | [78, -74, -51, -38] | 32.97 |
| bird 2.jpg | original | bird | bird | [70, -48, -33, -102] | bird | [70, -47, -32, -102] | 33.19 |
| bird 2.jpg | mirror | bird | bird | [83, -66, -29, -115] | bird | [84, -67, -29, -115] | 32.88 |
| bird 2.jpg | crop-center | bird | bird | [29, -36, -24, -113] | bird | [31, -38, -25, -113] | 32.80 |
| bird 2.jpg | crop-tl | bird | bird | [54, -35, -23, -118] | bird | [53, -36, -23, -119] | 32.79 |
| bird 2.jpg | crop-tr | bird | bird | [73, -52, -41, -114] | bird | [73, -52, -41, -116] | 33.03 |
| bird 2.jpg | crop-bl | bird | bird | [44, -48, -46, -128] | bird | [44, -49, -46, -128] | 33.11 |
| bird 2.jpg | crop-br | bird | bird | [56, -48, -47, -128] | bird | [56, -48, -47, -128] | 33.30 |
| bird 2.jpg | bright-0.8 | bird | bird | [54, -51, -23, -99] | bird | [55, -50, -24, -101] | 33.29 |
| bird 2.jpg | bright-1.2 | bird | bird | [72, -47, -34, -98] | bird | [71, -46, -35, -98] | 32.96 |
| bird 2.jpg | rotate-8 | bird | bird | [54, -59, -36, -119] | bird | [55, -59, -36, -119] | 32.79 |
| bird 2.jpg | rotate+8 | bird | bird | [56, -49, -30, -117] | bird | [58, -49, -31, -118] | 32.93 |
| bird 2.jpg | mirror-crop | bird | bird | [40, -40, -25, -127] | bird | [40, -40, -26, -128] | 32.89 |
| bird 2.jpg | contrast-0.8 | bird | bird | [53, -47, -18, -86] | bird | [53, -47, -17, -84] | 32.79 |
| bird 2.jpg | rgb888 | bird | bird | [70, -48, -33, -102] | bird | [70, -47, -32, -102] | 32.77 |
| cat 1.jpg | original | cat | cat | [-83, 64, 35, -53] | cat | [-82, 65, 35, -53] | 32.93 |
| cat 1.jpg | mirror | cat | cat | [-79, 71, 39, -51] | cat | [-79, 70, 38, -50] | 33.05 |
| cat 1.jpg | crop-center | cat | cat | [-92, 57, 54, -46] | cat | [-89, 55, 54, -43] | 33.43 |
| cat 1.jpg | crop-tl | cat | cat | [-62, 61, 24, -50] | cat | [-62, 61, 26, -50] | 33.23 |
| cat 1.jpg | crop-tr | cat | cat | [-66, 81, 27, -53] | cat | [-65, 81, 26, -53] | 33.04 |
| cat 1.jpg | crop-bl | cat | cat | [-49, 51, 37, -63] | cat | [-52, 52, 40, -64] | 33.08 |
| cat 1.jpg | crop-br | cat | cat | [-67, 69, 50, -72] | cat | [-65, 70, 49, -71] | 32.98 |
| cat 1.jpg | bright-0.8 | cat | cat | [-87, 68, 34, -56] | cat | [-85, 67, 34, -57] | 32.88 |
| cat 1.jpg | bright-1.2 | cat | cat | [-95, 68, 41, -46] | cat | [-95, 67, 41, -46] | 32.94 |
| cat 1.jpg | rotate-8 | cat | cat | [-63, 74, 25, -68] | cat | [-62, 74, 25, -67] | 32.94 |
| cat 1.jpg | rotate+8 | cat | cat | [-67, 63, 39, -54] | cat | [-66, 63, 39, -54] | 33.06 |
| cat 1.jpg | mirror-crop | cat | cat | [-87, 68, 52, -58] | cat | [-84, 67, 49, -58] | 33.09 |
| cat 1.jpg | contrast-0.8 | cat | cat | [-88, 70, 36, -49] | cat | [-88, 70, 36, -49] | 33.13 |
| cat 1.jpg | rgb888 | cat | cat | [-83, 64, 35, -53] | cat | [-82, 65, 35, -53] | 33.48 |
| cat 2.jpg | original | cat | cat | [-63, 75, 19, -36] | cat | [-63, 74, 18, -37] | 32.85 |
| cat 2.jpg | mirror | cat | cat | [-55, 66, 9, -31] | cat | [-56, 65, 9, -31] | 32.86 |
| cat 2.jpg | crop-center | cat | cat | [-70, 64, 11, -28] | cat | [-71, 64, 12, -27] | 33.03 |
| cat 2.jpg | crop-tl | cat | cat | [-75, 51, 9, -32] | cat | [-73, 51, 9, -34] | 32.95 |
| cat 2.jpg | crop-tr | cat | cat | [-75, 50, 8, -41] | cat | [-77, 50, 8, -41] | 32.89 |
| cat 2.jpg | crop-bl | cat | cat | [-61, 60, 10, -32] | cat | [-61, 59, 10, -31] | 32.73 |
| cat 2.jpg | crop-br | cat | cat | [-71, 57, 14, -30] | cat | [-71, 57, 14, -31] | 33.20 |
| cat 2.jpg | bright-0.8 | cat | cat | [-57, 68, 14, -23] | cat | [-56, 67, 14, -22] | 33.28 |
| cat 2.jpg | bright-1.2 | cat | cat | [-65, 75, 19, -40] | cat | [-66, 74, 18, -40] | 33.34 |
| cat 2.jpg | rotate-8 | cat | cat | [-79, 58, 10, -42] | cat | [-79, 59, 10, -44] | 32.79 |
| cat 2.jpg | rotate+8 | cat | cat | [-74, 68, 16, -41] | cat | [-73, 67, 16, -41] | 32.96 |
| cat 2.jpg | mirror-crop | cat | cat | [-47, 59, -4, -41] | cat | [-47, 58, -3, -39] | 32.84 |
| cat 2.jpg | contrast-0.8 | cat | cat | [-50, 68, 12, -31] | cat | [-51, 67, 13, -29] | 32.97 |
| cat 2.jpg | rgb888 | cat | cat | [-63, 75, 19, -36] | cat | [-63, 74, 18, -37] | 32.92 |
| dog 1.webp | original | dog | dog | [26, -12, 32, -8] | dog | [25, -12, 33, -7] | 32.93 |
| dog 1.webp | mirror | dog | dog | [22, -3, 38, -10] | dog | [22, -3, 38, -9] | 33.10 |
| dog 1.webp | crop-center | dog | dog | [1, -21, 45, 14] | dog | [1, -19, 45, 10] | 32.98 |
| dog 1.webp | crop-tl | dog | dog | [5, -5, 48, -4] | dog | [7, -5, 48, -4] | 33.21 |
| dog 1.webp | crop-tr | dog | dog | [20, -22, 29, 17] | dog | [19, -22, 29, 18] | 33.18 |
| dog 1.webp | crop-bl | dog | dog | [6, 1, 34, -18] | dog | [4, 1, 35, -18] | 32.95 |
| dog 1.webp | crop-br | dog | dog | [-8, -2, 32, -5] | dog | [-9, -1, 33, -3] | 32.82 |
| dog 1.webp | bright-0.8 | dog | dog | [17, -11, 40, -3] | dog | [19, -11, 38, -4] | 33.04 |
| dog 1.webp | bright-1.2 | dog | dog | [19, -8, 35, -13] | dog | [18, -7, 36, -13] | 32.92 |
| dog 1.webp | rotate-8 | dog | dog | [-1, -27, 45, 16] | dog | [0, -27, 46, 15] | 33.22 |
| dog 1.webp | rotate+8 | dog | dog | [6, -2, 34, -18] | dog | [6, -1, 32, -19] | 33.23 |
| dog 1.webp | mirror-crop | dog | dog | [-6, -10, 53, 2] | dog | [-5, -8, 54, 2] | 33.16 |
| dog 1.webp | contrast-0.8 | dog | dog | [11, -14, 40, -11] | dog | [12, -15, 41, -9] | 32.95 |
| dog 1.webp | rgb888 | dog | dog | [26, -12, 32, -8] | dog | [25, -12, 33, -7] | 33.00 |
| dog 2.avif | original | dog | dog | [-80, -12, 85, 19] | dog | [-80, -12, 86, 20] | 33.08 |
| dog 2.avif | mirror | dog | dog | [-83, -21, 62, 11] | dog | [-82, -20, 62, 10] | 33.04 |
| dog 2.avif | crop-center | dog | dog | [-72, -11, 96, 19] | dog | [-70, -12, 97, 21] | 32.89 |
| dog 2.avif | crop-tl | dog | dog | [-84, -21, 81, 30] | dog | [-84, -21, 81, 31] | 33.08 |
| dog 2.avif | crop-tr | dog | dog | [-71, -18, 78, 10] | dog | [-75, -19, 78, 9] | 32.87 |
| dog 2.avif | crop-bl | dog | dog | [-72, -19, 76, 16] | dog | [-71, -19, 77, 15] | 32.91 |
| dog 2.avif | crop-br | dog | dog | [-74, -16, 81, 8] | dog | [-74, -16, 80, 10] | 33.00 |
| dog 2.avif | bright-0.8 | dog | dog | [-89, -13, 84, 9] | dog | [-88, -11, 83, 9] | 33.38 |
| dog 2.avif | bright-1.2 | dog | dog | [-87, -5, 69, 0] | dog | [-86, -6, 67, 0] | 33.11 |
| dog 2.avif | rotate-8 | dog | dog | [-76, -22, 85, 12] | dog | [-77, -21, 86, 11] | 33.00 |
| dog 2.avif | rotate+8 | dog | dog | [-73, -16, 82, 9] | dog | [-71, -15, 81, 9] | 33.00 |
| dog 2.avif | mirror-crop | dog | dog | [-69, -10, 81, 14] | dog | [-71, -9, 81, 14] | 33.02 |
| dog 2.avif | contrast-0.8 | dog | dog | [-87, -8, 82, 16] | dog | [-87, -9, 83, 17] | 33.02 |
| dog 2.avif | rgb888 | dog | dog | [-80, -12, 85, 19] | dog | [-80, -12, 86, 20] | 32.99 |
| horse 1.jpg | original | horse | horse | [-7, -68, 7, 50] | horse | [-8, -68, 7, 50] | 33.00 |
| horse 1.jpg | mirror | horse | horse | [-17, -57, 19, 54] | horse | [-16, -57, 18, 54] | 32.94 |
| horse 1.jpg | crop-center | horse | horse | [-40, -75, 7, 61] | horse | [-41, -74, 8, 60] | 32.84 |
| horse 1.jpg | crop-tl | horse | horse | [-20, -51, 3, 50] | horse | [-21, -52, 3, 51] | 32.92 |
| horse 1.jpg | crop-tr | horse | horse | [-47, -45, 23, 70] | horse | [-45, -45, 22, 68] | 32.88 |
| horse 1.jpg | crop-bl | horse | horse | [-8, -80, -8, 46] | horse | [-6, -82, -10, 46] | 33.04 |
| horse 1.jpg | crop-br | horse | horse | [-12, -74, 4, 55] | horse | [-10, -74, 5, 57] | 33.14 |
| horse 1.jpg | bright-0.8 | horse | horse | [-6, -66, -1, 37] | horse | [-6, -65, -1, 36] | 33.25 |
| horse 1.jpg | bright-1.2 | horse | horse | [-21, -62, 17, 51] | horse | [-21, -64, 17, 52] | 33.26 |
| horse 1.jpg | rotate-8 | horse | horse | [-47, -36, 29, 51] | horse | [-50, -36, 29, 51] | 33.01 |
| horse 1.jpg | rotate+8 | horse | horse | [-2, -71, -13, 31] | horse | [-2, -72, -14, 30] | 32.88 |
| horse 1.jpg | mirror-crop | horse | horse | [-30, -55, 14, 61] | horse | [-29, -56, 11, 57] | 33.06 |
| horse 1.jpg | contrast-0.8 | horse | horse | [-13, -70, 11, 46] | horse | [-14, -70, 10, 48] | 33.02 |
| horse 1.jpg | rgb888 | horse | horse | [-7, -68, 7, 50] | horse | [-8, -68, 7, 50] | 32.94 |
| horse 2.jpg | original | horse | horse | [-19, -6, -7, 49] | horse | [-20, -6, -7, 48] | 32.93 |
| horse 2.jpg | mirror | horse | horse | [-33, -7, 8, 60] | horse | [-33, -7, 8, 61] | 33.15 |
| horse 2.jpg | crop-center | horse | horse | [-36, -10, 24, 53] | horse | [-35, -10, 24, 55] | 33.00 |
| horse 2.jpg | crop-tl | horse | horse | [-14, -14, 2, 55] | horse | [-14, -14, 4, 54] | 32.94 |
| horse 2.jpg | crop-tr | horse | horse | [-14, -12, 1, 54] | horse | [-14, -11, 1, 55] | 32.96 |
| horse 2.jpg | crop-bl | horse | horse | [-35, -14, 9, 54] | horse | [-34, -14, 9, 55] | 32.80 |
| horse 2.jpg | crop-br | horse | horse | [-16, -20, -8, 48] | horse | [-16, -18, -9, 45] | 33.02 |
| horse 2.jpg | bright-0.8 | horse | horse | [-27, -7, -8, 50] | horse | [-27, -6, -10, 48] | 33.15 |
| horse 2.jpg | bright-1.2 | horse | horse | [-22, -10, -4, 59] | horse | [-22, -11, -4, 58] | 32.79 |
| horse 2.jpg | rotate-8 | horse | horse | [-21, -22, 1, 58] | horse | [-21, -20, 2, 57] | 33.36 |
| horse 2.jpg | rotate+8 | horse | horse | [-19, -10, 11, 58] | horse | [-20, -10, 12, 58] | 33.10 |
| horse 2.jpg | mirror-crop | horse | horse | [-39, -15, 22, 64] | horse | [-40, -15, 20, 63] | 32.91 |
| horse 2.jpg | contrast-0.8 | horse | horse | [-25, -9, -6, 50] | horse | [-26, -8, -4, 49] | 33.03 |
| horse 2.jpg | rgb888 | horse | horse | [-19, -6, -7, 49] | horse | [-20, -6, -7, 48] | 32.91 |
