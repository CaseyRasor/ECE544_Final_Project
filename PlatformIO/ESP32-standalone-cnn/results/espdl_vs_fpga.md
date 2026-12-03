# ESP32-S3 vs FPGA: the same 128x128 MobileNet

Model: Verilog-MobileNet 9a02349, `mobilenet025-animals128-seed7`, SHA-256 9a1128ab01852c3c..., 13,315,072 MACs per image.
ESP32: ESP-DL (ESP-PPQ int8), tensors int<=96K, 2 cores, 240 MHz. FPGA: 8-lane `cnn_core`, 150 MHz.

112 images: the 8 demo photos, 12 variants of each (RGB565), and each original as RGB888.

| | ESP32-S3 | FPGA |
|---|---|---|
| Correct class (of 112) | 99 | 112 |
| CNN time per image | 31.33 ms (min 30.95, max 32.51) | 11.19 ms (1,678,363 cycles) |
| Speed-up | 1x | 2.8x |

- Same class on both: **99/112**
- ESP-DL runs its own ESP-PPQ quantization of the network (power-of-two scales), so its scores are on a different scale from the FPGA's; only classes compare
- ESP32 CNN input identical to the FPGA downscaler's (CRC-32): 112/112
- ESP32 downscale 18.68 ms (RGB565), input LUT 1.47 ms

ESP-DL model: scripts/espdl_convert.py (float rebuild of the FPGA weights,
ReLU, cross-layer equalization, bias correction, ESP-PPQ int8 for the ESP32-S3).

| Image | Variant | Label | FPGA | FPGA scores | ESP32 | ESP32 scores | ESP32 ms |
|---|---|---|---|---|---|---|---|
| bird 1.jpg | original | bird | bird | [76, -73, -52, -38] | bird | [18, -42, -40, -33] | 32.20 |
| bird 1.jpg | mirror | bird | bird | [74, -88, -44, -31] | bird | [24, -32, -42, -32] | 31.10 |
| bird 1.jpg | crop-center | bird | bird | [84, -64, -49, -48] | bird | [-3, -37, -41, -44] | 31.54 |
| bird 1.jpg | crop-tl | bird | bird | [93, -55, -52, -38] | bird | [10, -25, -31, -20] | 31.66 |
| bird 1.jpg | crop-tr | bird | bird | [84, -67, -71, -31] | bird | [11, -32, -44, -37] | 30.95 |
| bird 1.jpg | crop-bl | bird | bird | [79, -64, -52, -31] | bird | [9, -33, -43, -20] | 31.23 |
| bird 1.jpg | crop-br | bird | bird | [69, -62, -64, -29] | bird | [10, -27, -44, -29] | 31.32 |
| bird 1.jpg | bright-0.8 | bird | bird | [79, -75, -49, -41] | bird | [22, -39, -37, -41] | 31.25 |
| bird 1.jpg | bright-1.2 | bird | bird | [72, -70, -46, -32] | bird | [14, -34, -28, -25] | 31.15 |
| bird 1.jpg | rotate-8 | bird | bird | [83, -72, -64, -48] | bird | [-1, -34, -47, -37] | 31.23 |
| bird 1.jpg | rotate+8 | bird | bird | [74, -57, -43, -32] | bird | [5, -35, -28, -23] | 31.50 |
| bird 1.jpg | mirror-crop | bird | bird | [78, -88, -50, -31] | bird | [18, -30, -48, -33] | 31.12 |
| bird 1.jpg | contrast-0.8 | bird | bird | [72, -69, -50, -40] | bird | [14, -38, -34, -26] | 31.36 |
| bird 1.jpg | rgb888 | bird | bird | [76, -73, -52, -38] | bird | [18, -42, -40, -33] | 32.20 |
| bird 2.jpg | original | bird | bird | [70, -48, -33, -102] | bird | [12, -27, -13, -36] | 31.41 |
| bird 2.jpg | mirror | bird | bird | [83, -66, -29, -115] | bird | [19, -37, -27, -41] | 31.11 |
| bird 2.jpg | crop-center | bird | bird | [29, -36, -24, -113] | bird | [-1, -23, -16, -39] | 31.11 |
| bird 2.jpg | crop-tl | bird | bird | [54, -35, -23, -118] | bird | [-2, -19, -14, -44] | 31.07 |
| bird 2.jpg | crop-tr | bird | bird | [73, -52, -41, -114] | bird | [22, -40, -44, -68] | 31.45 |
| bird 2.jpg | crop-bl | bird | bird | [44, -48, -46, -128] | bird | [7, -25, -25, -61] | 31.15 |
| bird 2.jpg | crop-br | bird | bird | [56, -48, -47, -128] | bird | [1, -33, -23, -54] | 31.14 |
| bird 2.jpg | bright-0.8 | bird | bird | [54, -51, -23, -99] | bird | [14, -24, -24, -55] | 32.51 |
| bird 2.jpg | bright-1.2 | bird | bird | [72, -47, -34, -98] | bird | [8, -26, -13, -31] | 31.35 |
| bird 2.jpg | rotate-8 | bird | bird | [54, -59, -36, -119] | bird | [10, -29, -24, -49] | 31.08 |
| bird 2.jpg | rotate+8 | bird | bird | [56, -49, -30, -117] | bird | [11, -23, -22, -48] | 31.49 |
| bird 2.jpg | mirror-crop | bird | bird | [40, -40, -25, -127] | bird | [-2, -11, -28, -49] | 31.18 |
| bird 2.jpg | contrast-0.8 | bird | bird | [53, -47, -18, -86] | bird | [22, -28, -21, -43] | 31.21 |
| bird 2.jpg | rgb888 | bird | bird | [70, -48, -33, -102] | bird | [12, -27, -13, -36] | 31.16 |
| cat 1.jpg | original | cat | cat | [-83, 64, 35, -53] | cat | [-56, 36, 9, -17] | 31.23 |
| cat 1.jpg | mirror | cat | cat | [-79, 71, 39, -51] | cat | [-65, 34, 5, -20] | 31.61 |
| cat 1.jpg | crop-center | cat | cat | [-92, 57, 54, -46] | cat | [-55, 26, 4, -24] | 31.32 |
| cat 1.jpg | crop-tl | cat | cat | [-62, 61, 24, -50] | cat | [-52, 42, -4, -20] | 31.33 |
| cat 1.jpg | crop-tr | cat | cat | [-66, 81, 27, -53] | cat | [-41, 25, -20, -9] | 31.58 |
| cat 1.jpg | crop-bl | cat | cat | [-49, 51, 37, -63] | cat | [-29, 33, -7, -32] | 31.03 |
| cat 1.jpg | crop-br | cat | cat | [-67, 69, 50, -72] | cat | [-41, 35, 3, -22] | 31.26 |
| cat 1.jpg | bright-0.8 | cat | cat | [-87, 68, 34, -56] | cat | [-40, 28, 4, -31] | 31.34 |
| cat 1.jpg | bright-1.2 | cat | cat | [-95, 68, 41, -46] | cat | [-58, 36, 14, -35] | 31.21 |
| cat 1.jpg | rotate-8 | cat | cat | [-63, 74, 25, -68] | cat | [-46, 19, -14, -22] | 31.27 |
| cat 1.jpg | rotate+8 | cat | cat | [-67, 63, 39, -54] | cat | [-41, 32, -2, -20] | 31.29 |
| cat 1.jpg | mirror-crop | cat | cat | [-87, 68, 52, -58] | cat | [-47, 31, 8, -33] | 31.65 |
| cat 1.jpg | contrast-0.8 | cat | cat | [-88, 70, 36, -49] | cat | [-54, 32, 11, -22] | 31.16 |
| cat 1.jpg | rgb888 | cat | cat | [-83, 64, 35, -53] | cat | [-56, 36, 9, -17] | 31.20 |
| cat 2.jpg | original | cat | cat | [-63, 75, 19, -36] | cat | [-36, 2, -24, -10] | 31.03 |
| cat 2.jpg | mirror | cat | cat | [-55, 66, 9, -31] | cat | [-44, 10, -25, -14] | 31.42 |
| cat 2.jpg | crop-center | cat | cat | [-70, 64, 11, -28] | cat | [-56, 10, -26, -20] | 31.44 |
| cat 2.jpg | crop-tl | cat | cat | [-75, 51, 9, -32] | cat | [-46, -5, -22, -10] | 31.04 |
| cat 2.jpg | crop-tr | cat | cat | [-75, 50, 8, -41] | cat | [-57, 3, -22, -7] | 31.09 |
| cat 2.jpg | crop-bl | cat | cat | [-61, 60, 10, -32] | cat | [-32, -4, -25, -16] | 31.95 |
| cat 2.jpg | crop-br | cat | cat | [-71, 57, 14, -30] | cat | [-54, 0, -24, -26] | 31.11 |
| cat 2.jpg | bright-0.8 | cat | cat | [-57, 68, 14, -23] | cat | [-36, 8, -28, -16] | 31.36 |
| cat 2.jpg | bright-1.2 | cat | cat | [-65, 75, 19, -40] | cat | [-37, 6, -25, -21] | 31.52 |
| cat 2.jpg | rotate-8 | cat | cat | [-79, 58, 10, -42] | cat | [-40, -5, -21, -17] | 31.15 |
| cat 2.jpg | rotate+8 | cat | cat | [-74, 68, 16, -41] | cat | [-45, -1, -24, -21] | 31.14 |
| cat 2.jpg | mirror-crop | cat | cat | [-47, 59, -4, -41] | cat | [-47, -3, -31, -14] | 31.39 |
| cat 2.jpg | contrast-0.8 | cat | cat | [-50, 68, 12, -31] | cat | [-47, 4, -22, -19] | 31.25 |
| cat 2.jpg | rgb888 | cat | cat | [-63, 75, 19, -36] | cat | [-36, 2, -24, -10] | 31.11 |
| dog 1.webp | original | dog | dog | [26, -12, 32, -8] | dog | [-19, -21, 1, -16] | 31.29 |
| dog 1.webp | mirror | dog | dog | [22, -3, 38, -10] | cat | [-28, -2, -7, -14] | 31.23 |
| dog 1.webp | crop-center | dog | dog | [1, -21, 45, 14] | dog | [-34, 5, 14, 1] | 31.50 |
| dog 1.webp | crop-tl | dog | dog | [5, -5, 48, -4] | dog | [-25, 1, 8, -8] | 31.30 |
| dog 1.webp | crop-tr | dog | dog | [20, -22, 29, 17] | dog | [-14, -14, 0, -11] | 31.14 |
| dog 1.webp | crop-bl | dog | dog | [6, 1, 34, -18] | cat | [-29, 11, 4, -2] | 31.41 |
| dog 1.webp | crop-br | dog | dog | [-8, -2, 32, -5] | cat | [-42, 5, 2, -2] | 31.59 |
| dog 1.webp | bright-0.8 | dog | dog | [17, -11, 40, -3] | dog | [-20, -19, -1, -18] | 31.16 |
| dog 1.webp | bright-1.2 | dog | dog | [19, -8, 35, -13] | dog | [-26, -13, 3, -13] | 31.20 |
| dog 1.webp | rotate-8 | dog | dog | [-1, -27, 45, 16] | dog | [-20, 2, 8, -8] | 31.45 |
| dog 1.webp | rotate+8 | dog | dog | [6, -2, 34, -18] | horse | [-24, -9, -7, -5] | 31.54 |
| dog 1.webp | mirror-crop | dog | dog | [-6, -10, 53, 2] | horse | [-39, 1, 2, 16] | 31.27 |
| dog 1.webp | contrast-0.8 | dog | dog | [11, -14, 40, -11] | dog | [-10, -12, -4, -15] | 31.33 |
| dog 1.webp | rgb888 | dog | dog | [26, -12, 32, -8] | dog | [-19, -21, 1, -16] | 31.19 |
| dog 2.avif | original | dog | dog | [-80, -12, 85, 19] | dog | [-8, -13, 2, -5] | 31.66 |
| dog 2.avif | mirror | dog | dog | [-83, -21, 62, 11] | dog | [-18, -21, 3, -4] | 31.24 |
| dog 2.avif | crop-center | dog | dog | [-72, -11, 96, 19] | dog | [-17, -26, -4, -8] | 31.30 |
| dog 2.avif | crop-tl | dog | dog | [-84, -21, 81, 30] | horse | [-20, -21, 0, 1] | 31.34 |
| dog 2.avif | crop-tr | dog | dog | [-71, -18, 78, 10] | dog | [-19, -16, 9, -11] | 31.14 |
| dog 2.avif | crop-bl | dog | dog | [-72, -19, 76, 16] | dog | [-1, -15, 1, -6] | 31.20 |
| dog 2.avif | crop-br | dog | dog | [-74, -16, 81, 8] | dog | [-9, -21, 6, -12] | 31.63 |
| dog 2.avif | bright-0.8 | dog | dog | [-89, -13, 84, 9] | dog | [-17, -15, 10, -10] | 31.36 |
| dog 2.avif | bright-1.2 | dog | dog | [-87, -5, 69, 0] | dog | [-9, -12, -3, -10] | 31.10 |
| dog 2.avif | rotate-8 | dog | dog | [-76, -22, 85, 12] | dog | [-11, -15, 3, -11] | 31.49 |
| dog 2.avif | rotate+8 | dog | dog | [-73, -16, 82, 9] | cat | [-8, -5, -5, -13] | 31.20 |
| dog 2.avif | mirror-crop | dog | dog | [-69, -10, 81, 14] | bird | [-6, -25, -11, -6] | 31.29 |
| dog 2.avif | contrast-0.8 | dog | dog | [-87, -8, 82, 16] | dog | [-6, -10, -1, -8] | 31.42 |
| dog 2.avif | rgb888 | dog | dog | [-80, -12, 85, 19] | dog | [-8, -13, 2, -5] | 31.61 |
| horse 1.jpg | original | horse | horse | [-7, -68, 7, 50] | bird | [-8, -20, -11, -8] | 31.29 |
| horse 1.jpg | mirror | horse | horse | [-17, -57, 19, 54] | horse | [-5, -22, -4, 0] | 31.36 |
| horse 1.jpg | crop-center | horse | horse | [-40, -75, 7, 61] | horse | [-26, -11, -3, 8] | 31.30 |
| horse 1.jpg | crop-tl | horse | horse | [-20, -51, 3, 50] | dog | [-24, -6, -5, -5] | 31.39 |
| horse 1.jpg | crop-tr | horse | horse | [-47, -45, 23, 70] | horse | [-11, -21, -11, 15] | 31.20 |
| horse 1.jpg | crop-bl | horse | horse | [-8, -80, -8, 46] | horse | [-22, -21, -5, 20] | 31.21 |
| horse 1.jpg | crop-br | horse | horse | [-12, -74, 4, 55] | horse | [-18, -26, -17, 19] | 31.23 |
| horse 1.jpg | bright-0.8 | horse | horse | [-6, -66, -1, 37] | bird | [-4, -17, -15, -12] | 31.29 |
| horse 1.jpg | bright-1.2 | horse | horse | [-21, -62, 17, 51] | horse | [-23, -19, -7, -6] | 31.28 |
| horse 1.jpg | rotate-8 | horse | horse | [-47, -36, 29, 51] | horse | [-14, -11, -8, 6] | 31.46 |
| horse 1.jpg | rotate+8 | horse | horse | [-2, -71, -13, 31] | horse | [-16, -22, -15, -6] | 31.28 |
| horse 1.jpg | mirror-crop | horse | horse | [-30, -55, 14, 61] | dog | [-23, -6, 1, -1] | 31.06 |
| horse 1.jpg | contrast-0.8 | horse | horse | [-13, -70, 11, 46] | horse | [-8, -22, -9, -6] | 31.42 |
| horse 1.jpg | rgb888 | horse | horse | [-7, -68, 7, 50] | bird | [-8, -20, -11, -8] | 31.32 |
| horse 2.jpg | original | horse | horse | [-19, -6, -7, 49] | horse | [-32, -5, -15, 23] | 31.32 |
| horse 2.jpg | mirror | horse | horse | [-33, -7, 8, 60] | horse | [-32, -24, -24, 32] | 31.33 |
| horse 2.jpg | crop-center | horse | horse | [-36, -10, 24, 53] | horse | [-39, -15, -17, 28] | 31.16 |
| horse 2.jpg | crop-tl | horse | horse | [-14, -14, 2, 55] | horse | [-35, -7, -12, 21] | 31.45 |
| horse 2.jpg | crop-tr | horse | horse | [-14, -12, 1, 54] | horse | [-40, -3, -17, 28] | 31.26 |
| horse 2.jpg | crop-bl | horse | horse | [-35, -14, 9, 54] | horse | [-42, -15, -14, 29] | 31.16 |
| horse 2.jpg | crop-br | horse | horse | [-16, -20, -8, 48] | horse | [-47, -21, -20, 27] | 31.37 |
| horse 2.jpg | bright-0.8 | horse | horse | [-27, -7, -8, 50] | horse | [-34, -2, -25, 8] | 31.33 |
| horse 2.jpg | bright-1.2 | horse | horse | [-22, -10, -4, 59] | horse | [-39, -15, -9, 36] | 31.26 |
| horse 2.jpg | rotate-8 | horse | horse | [-21, -22, 1, 58] | horse | [-46, -4, -12, 15] | 31.41 |
| horse 2.jpg | rotate+8 | horse | horse | [-19, -10, 11, 58] | horse | [-39, -16, -24, 20] | 31.28 |
| horse 2.jpg | mirror-crop | horse | horse | [-39, -15, 22, 64] | horse | [-60, -22, -7, 37] | 31.31 |
| horse 2.jpg | contrast-0.8 | horse | horse | [-25, -9, -6, 50] | horse | [-33, -8, -26, 19] | 31.44 |
| horse 2.jpg | rgb888 | horse | horse | [-19, -6, -7, 49] | horse | [-32, -5, -15, 23] | 31.21 |
