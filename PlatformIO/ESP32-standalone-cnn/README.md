# ESP32-S3 standalone CNN

The FPGA system's animal classifier, rebuilt on an **ESP32-S3 N16R8** alone, as a
like-for-like software baseline for the hardware CNN accelerator.

| | FPGA system | This project |
|---|---|---|
| Network | int8 MobileNetV1-0.25, 128x128 RGB -> bird/cat/dog/horse (Verilog-MobileNet 9a02349, `mobilenet025-animals128-seed7`, 13.3 M MACs) | **the same `model.tflite`** (SHA-256 checked against the manifest and the RTL profile) |
| CNN arithmetic | RTL, verified bit-exact against the TFLite int8 interpreter | TensorFlow Lite Micro: same int8 layers and weights; requantization rounding differs slightly (see below) |
| Input | 320x320 upload, area filter 5 -> 2 (weights 2,2,1 / 1,2,2, `(sum+12)/25`) to 128x128, pixel LUT in hardware | the same filter in C, **bit-identical** CNN input (CRC-checked on 112 images), same LUT |
| Compute | 16-lane x 8-pixel CNN accelerator at 150 MHz (MicroBlaze for the rest) | 2x Xtensa LX7 at 240 MHz, ESP-NN int8 vector kernels on both cores (or plain C) |
| Image path | browser -> ESP32 (Wi-Fi) -> FPGA (SPI) | browser -> ESP32 (Wi-Fi) |

**Accuracy: the same.** On 112 images (the 8 demo photos, 12 variants of each:
mirror, crops, brightness, contrast, rotation; and each original as RGB888) the
ESP32 and the FPGA give **the same class 112/112 times**, both 112/112 correct.
The int8 scores are not bit-exact: the FPGA RTL (like TFLite's builtin kernels)
requantizes CONV_2D / FULLY_CONNECTED with *single* rounding, while TFLM and
ESP-NN use double rounding (ESP-NN has no other mode). A few values differ by one
from the first convolution on and this carries through: scores differ by at most
4 counts (2 images identical, 59 within 1, 42 within 2, 9 within 3-4).
Network, weights, MAC count and layer order are identical, so the timing
comparison holds. The FPGA side of this comparison is `scripts/fpga_reference.py`,
a NumPy model of `cnn_core.sv`'s arithmetic that reproduces all 5 of the FPGA's
golden fixtures exactly; full results in `results/esp32_vs_fpga.md`.

**Speed, per image (CNN only; self-test minimum, 240 MHz):**

| | CNN time | Cycles |
|---|---|---|
| ESP32-S3, ESP-NN, both cores, weights PSRAM, arena internal RAM (**used**) | **32.3 ms** (33.0 ms avg over 112 images with Wi-Fi up) | 7.75 M |
| same, PSRAM at 120 MHz (`env:esp32s3_cnn_psram120`, experimental) | 31.0 ms | 7.43 M |
| same, 88 KB of conv weights copied to internal RAM (measurement only: no room once Wi-Fi runs) | 30.5 ms | 7.32 M |
| ESP32-S3, ESP-NN, one core, weights PSRAM, arena internal RAM | 47.5 ms | 11.4 M |
| ESP32-S3, ESP-NN, one core, weights flash, arena PSRAM | 58.6 ms | 14.1 M |
| ESP-DL, both cores (`env:esp32s3_espdl`, *re-quantized model: 99/112 correct*) | 30.5 ms (31.3 ms avg) | 7.32 M |
| **FPGA accelerator, 16 lanes x 8 pixels, 150 MHz (current bitstream)** | **0.78 ms** | 117 k at 150 MHz |
| FPGA accelerator, 8 lanes, 150 MHz (earlier core) | 11.2 ms | 1.68 M at 150 MHz |

The FPGA's current 16x8 core is **~41x faster** than the ESP32's best build in
wall time with 0.63x the clock (the earlier 8-lane core was 3.0x faster). Both
FPGA figures are RTL simulation cycle counts at 150 MHz (116,974 and
1,678,363); the 16x8 core is bit-exact with the 8-lane one on the 5 golden
fixtures, so the accuracy comparison below still holds.

**ESP32 speed-ups** (each flashed and checked: 112/112 same class as the FPGA,
scores unchanged):

| Step | CNN time | What |
|---|---|---|
| Start | 47.4 ms | ESP-NN S3 vector kernels, one core |
| Both cores | 35.4 ms | `esp_nn_dual_core_enable()`: ESP-NN splits conv and depthwise rows between the cores |
| Depthwise strips + arena planner | 32.0 ms | `src/dw_conv.cpp`: the 8-channel depthwise layers (ESP-NN converts the whole 64 KB input to int16 on one core) convert 8-row strips per core into a 20 KB scratch; `src/arena_planner.cpp` replaces TFLM's greedy planner (arena 158 -> 126 KB); ESP-NN's dual-core scratch is placed in PSRAM so the freed internal RAM stays with Wi-Fi |
| PSRAM 120 MHz | 31.0 ms | optional env; experimental in ESP-IDF, flash drops to 40 MHz |
| `-O3` | no gain | the time is in ESP-NN's assembly kernels; reverted |
| Hot weights in internal RAM | 30.5 ms | measured in the self-test only; the 88 KB is what Wi-Fi needs |
| ESP-DL | 30.5 ms | Espressif's other inference library; needs its own quantization, see below |

`cnn_init` prints a per-layer profile at boot (cycles and cycles/MAC per
operator). With both cores, the largest are depthwise layer 2 (4.2 ms), the
first conv (3.0 ms) and conv 3 (3.5 ms).

**ESP-DL** cannot run the FPGA's model: on the S3 it only has per-tensor
power-of-two scales. `scripts/espdl_convert.py` rebuilds the network in float
from the FPGA's int8 weights (same class as the FPGA on 112/112), then quantizes
it with ESP-PPQ (calibrated on other augmentations of the demo photos, not the
112 test images). Straight int8 gets 33/112 right; ReLU instead of ReLU6,
cross-layer equalization and bias correction get 99/112 (simulation and board
agree). So ESP-DL is about as fast as the tuned TFLM build but loses accuracy;
the default build stays on TFLM + ESP-NN with the FPGA's exact model. Results:
`results/espdl_vs_fpga.md`.

The earlier 64x64 model took 14.9 ms on the ESP32 (one core) and 2.8 ms on the FPGA.

## Build and flash

PlatformIO with plain ESP-IDF 6.1 (no Arduino). The first build downloads
TensorFlow Lite Micro, ESP-NN, mDNS and LittleFS from the Espressif component
registry, so it needs internet access and takes a few minutes.

```powershell
cd PlatformIO\ESP32-standalone-cnn
pio run -e esp32s3_cnn -t upload        # firmware, ESP-NN vector kernels
pio run -e esp32s3_cnn -t uploadfs      # web page (once)
pio device monitor                      # self-test, address, per-image timing
```

`env:esp32s3_cnn_ansi` builds the same firmware with ESP-NN's plain C kernels
(no vector instructions), for a second software data point.

`env:esp32s3_cnn_psram120` runs the PSRAM at 120 MHz (experimental in ESP-IDF;
flash at 40 MHz). `env:esp32s3_espdl` builds the ESP-DL backend
(`components_espdl/`, model from `scripts/espdl_convert.py`, which needs torch
and esp-ppq).

The web page is the Wi-Fi uploader's (`../ESP32-image-uploader/data`, set as
`data_dir`). Build it there first if `data/` is missing (`npm run build` in its
`web` folder, Node.js 22.12+).

The console is on the S3's built-in **USB** port (USB-Serial-JTAG), which is
also the programming port on this board. Opening the port with DTR/RTS asserted
resets the chip; `pio device monitor` is fine, scripts should clear DTR and RTS
before opening.

### ESP32 vs FPGA comparison

```powershell
python scripts/compare_esp32_fpga.py COM14 --report results/esp32_vs_fpga.md
```

Needs numpy, Pillow and pyserial. It checks `fpga_reference.py` against the
FPGA's golden fixtures, sends each image to the board over the USB test link
(`src/test_link.cpp`: `CNNT` header + raw 320x320 image in, one `CNNRES` JSON
line out), runs the same image through the FPGA model, and compares classes,
scores, the CRC of the 128x128 CNN input, and timing.

### Memory

The tensor arena is 126 KB: 99 KB of activations at the peak (conv 3: 32 KB
in, 64 KB out), packed by `src/arena_planner.cpp`, plus kernel scratch. In
internal RAM it is ~16% faster than in PSRAM, but then Wi-Fi and the web server
have to fit in the rest, so `sdkconfig.defaults` moves Wi-Fi/lwIP buffers, mDNS,
LittleFS and ESP-NN's dual-core worker stack to PSRAM and keeps Wi-Fi code out
of IRAM; the start-up and test-link task stacks are in PSRAM too. With
everything running, 46 KB of internal RAM stays free (15 KB at the low point).
If less than 96 KB would be left after the arena, `cnn_init` falls back to a
PSRAM arena (about 7 ms slower).

After changing `sdkconfig.defaults`, delete `sdkconfig.esp32s3_cnn*` **and**
`.pio/build`: PlatformIO does not regenerate the bootloader's config otherwise
(a stale bootloader once kept the whole console on the unplugged USB port).

## Display

ILI9488 320x480 SPI module (18-bit colour over SPI):

| Module | ESP32-S3 | | Module | ESP32-S3 |
|---|---|---|---|---|
| VCC | 3V3 | | SPI_MOSI (SDI) | GPIO12 |
| GND | GND | | SPI_SCK | GPIO11 |
| LCD_CS | GPIO21 | | SPI_MISO (SDO) | GPIO9 |
| LCD_RST | GPIO14 | | LCD_LED | GPIO10 |
| LCD_RS (DC) | GPIO13 | | SD_CS | GPIO1 (held high) |
| CTP_INT | GPIO2 | | CTP_RST | GPIO6 |
| CTP_SDA | GPIO5 | | CTP_SCL | GPIO7 |

The touch controller (CTP_*) is wired but not used by the firmware. The SD
card shares the SPI bus, so its CS is held high.

Pins, SPI clock (40 MHz) and `LCD_MADCTL` (colour order / mirroring) are at the
top of `src/lcd.h`. The layout is the FPGA app's: image number and expected class,
the image with the result bar, then PASS/FAIL, times and scores. The boot screen
shows the address, the self-test result and the kernels.

## Wi-Fi

Copy `include/secrets.example.h` to `include/secrets.h` (Git-ignored) and set
your 2.4 GHz network. Without it the board starts its own access point
`ESP32-Animal-CNN` (password `animal320`). Open `http://animal-cnn.local`, or
the address printed on the serial console (`http://192.168.4.1` on the access
point).

## What it prints

At boot, the CNN self-test: each reference image's class and scores next to the
FPGA's, and the inference time with the weights read from flash and from PSRAM
(the faster one is kept). Then, for every uploaded image:

```
[img 0] Wi-Fi upload: 204800 bytes in 312.4 ms (not counted, as on the FPGA system)
[img 0] dog (expected dog) PASS: classified in 53.0 ms = receive 20.0 (downscale 18.5 + input LUT 1.5) + CNN 33.0 ms
          scores -84 -20 81 30, CNN 7920000 cycles at 240 MHz (ESP-NN S3 vector, weights PSRAM, arena internal, 2 cores)
```

(illustrative numbers). The same values come back to the page as JSON
(`class`, `scores`, `receiveMs`, `wifiMs`, `downscaleMs`, `cnnMs`, `cnnCycles`, ...).
The page itself is unchanged, so it still says "received by the FPGA"; the
result is on the console.

**Comparing with the FPGA** (the screen and "classified in" use the same
definitions on both systems):
- **Receive:** from the whole image sitting in ESP32 memory to the 128x128 CNN input being ready. On the FPGA system that is the SPI transfer from the uploader ESP32 plus CRC, conversion and downscale; here the image is already in memory, so it is the downscale and input LUT.
- **CNN:** TFLM `Invoke` here vs START to done interrupt on the FPGA.
- **Not counted on either:** the Wi-Fi upload from the browser (printed here as "Wi-Fi upload"; the uploader firmware does not time it).

## Files

| File | Purpose |
|---|---|
| `src/cnn.cpp` | TFLM interpreter, self-test, per-layer profile, arena/weights/cores placement, classification |
| `src/dw_conv.cpp` | Depthwise conv: strip-wise int16 conversion split over both cores for the 8-channel layers, ESP-NN otherwise |
| `src/arena_planner.cpp` | Tensor arena planner (tries several orders, keeps the smallest) |
| `src/downscale.cpp` | 320x320 -> 128x128 area filter (the FPGA's), shared by both backends |
| `components_espdl/`, `scripts/espdl_convert.py`, `espdl/` | ESP-DL backend, converter and model (`env:esp32s3_espdl`) |
| `src/test_link.cpp` | USB test link for `scripts/compare_esp32_fpga.py` |
| `scripts/fpga_reference.py` | Bit-exact NumPy model of the FPGA CNN core and downscaler, read from the pinned Verilog-MobileNet commit |
| `scripts/compare_esp32_fpga.py`, `results/esp32_vs_fpga.md` | ESP32 vs FPGA comparison and its latest results |
| `src/web.cpp` | HTTP server: web page, `/api/status`, `/api/image` |
| `src/network.cpp` | Wi-Fi station or access point, mDNS |
| `src/model_data.cc`, `cnn_input_lut.h`, `cnn_test_images.h`, `font8x16.h` | Generated by `scripts/gen_model.py` from the Verilog-MobileNet bundle at the commit the parent repo pins (read with `git show`, so the submodule checkout does not matter), `sw/apps/cnn_test_images.h` and the FPGA LCD font |
| `sdkconfig.defaults`, `sdkconfig.ansi`, `sdkconfig.psram120` | N16R8 flash/PSRAM, 240 MHz, caches, core pinning; kernel choice |
| `src/lcd.cpp`, `src/ui.cpp` | ILI9488 driver (SPI + DMA), screen layout |
| `partitions.csv` | 4 MB app, 1 MB LittleFS |
