# ESP32-S3 standalone CNN

The FPGA system's animal classifier, rebuilt on an **ESP32-S3 N16R8** alone, as a
like-for-like software baseline for the hardware CNN accelerator.

| | FPGA system | This project |
|---|---|---|
| Network | int8 MobileNetV1-0.25, 64x64 RGB -> bird/cat/dog/horse | **the same `model.tflite`** (SHA-256 checked) |
| CNN arithmetic | RTL, verified bit-exact against the TFLite int8 interpreter | TensorFlow Lite Micro: same int8 layers and weights; requantization rounding differs slightly (see below) |
| Input | 320x320 upload, 5x5 box average to 64x64, pixel LUT in hardware | same downscale code, same LUT |
| Compute | CNN accelerator at 100 MHz (MicroBlaze for the rest) | Xtensa LX7 at 240 MHz, ESP-NN int8 vector kernels (or plain C) |
| Image path | browser -> ESP32 (Wi-Fi) -> FPGA (SPI) | browser -> ESP32 (Wi-Fi) |

**Scores:** same classes as the FPGA, but not bit-exact. The reference (TensorFlow
2.20 desktop kernels) and the FPGA RTL requantize CONV_2D / FULLY_CONNECTED with
*single* rounding and DEPTHWISE / MEAN with double rounding; TFLM and ESP-NN use
double rounding everywhere (ESP-NN has no other mode). From the first convolution
on, a few values differ by one and this carries through: on the 5 reference images
the ESP32 gives the same class every time with scores within 4 counts of the FPGA.
Network, weights, MAC count and layer order are identical, so the timing
comparison holds. (`scripts/compare_trace.py` with `CNN_TRACE_LAYERS 1` in
`src/cnn.cpp` compares every layer with the bundle's `trace.npz`.)

**Measured on the ESP32-S3 N16R8 (240 MHz), per image:**

| | CNN time | Cycles |
|---|---|---|
| ESP-NN vector kernels, weights in PSRAM | **14.9 ms** | 3.58 M |
| ESP-NN vector kernels, weights in flash | 18.8 ms | 4.50 M |
| Plain C kernels | 207 ms | 49.6 M |
| FPGA accelerator, 8 lanes (150 MHz, since 2026-12-02) | **2.8 ms** | 0.42 M |
| FPGA accelerator, 4 lanes (100 MHz, earlier) | 14.2 ms | 1.42 M |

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

The web page is the Wi-Fi uploader's (`../ESP32-image-uploader/data`, set as
`data_dir`). Build it there first if `data/` is missing (`npm run build` in its
`web` folder, Node.js 22.12+).

Use the DevKitC's **UART** USB port (CH343, e.g. COM5); the console is on UART0.
If the board does not enter download mode: hold BOOT, tap RST, release BOOT.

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
[img 0] dog (expected dog) PASS: classified in 19.1 ms = receive 4.15 (downscale 4.10 + input LUT 0.05) + CNN 14.9 ms
          scores -59 -30 -20 -41, CNN 3580000 cycles at 240 MHz (ESP-NN S3 vector, weights in PSRAM)
```

(illustrative numbers). The same values come back to the page as JSON
(`class`, `scores`, `receiveMs`, `wifiMs`, `downscaleMs`, `cnnMs`, `cnnCycles`, ...).
The page itself is unchanged, so it still says "received by the FPGA"; the
result is on the console.

**Comparing with the FPGA** (the screen and "classified in" use the same
definitions on both systems):
- **Receive:** from the whole image sitting in ESP32 memory to the 64x64 CNN input being ready. On the FPGA system that is the SPI transfer from the uploader ESP32 plus CRC, conversion and downscale; here the image is already in memory, so it is the downscale and input LUT.
- **CNN:** TFLM `Invoke` here vs START to done interrupt on the FPGA.
- **Not counted on either:** the Wi-Fi upload from the browser (printed here as "Wi-Fi upload"; the uploader firmware does not time it).

## Files

| File | Purpose |
|---|---|
| `src/cnn.cpp` | TFLM interpreter, self-test, downscale, classification |
| `src/web.cpp` | HTTP server: web page, `/api/status`, `/api/image` |
| `src/network.cpp` | Wi-Fi station or access point, mDNS |
| `src/model_data.cc`, `cnn_input_lut.h`, `cnn_test_images.h`, `font8x16.h` | Generated by `scripts/gen_model.py` from the Verilog-MobileNet bundle, `sw/apps/cnn_test_images.h` and the FPGA LCD font |
| `sdkconfig.defaults`, `sdkconfig.ansi` | N16R8 flash/PSRAM, 240 MHz, caches, core pinning; kernel choice |
| `src/lcd.cpp`, `src/ui.cpp` | ILI9488 driver (SPI + DMA), screen layout |
| `partitions.csv` | 4 MB app, 1 MB LittleFS |
