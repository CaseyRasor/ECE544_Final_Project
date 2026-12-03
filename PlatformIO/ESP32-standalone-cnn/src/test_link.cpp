#include "test_link.h"

#include <cstdio>
#include <cstring>

#include "cnn.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_heap_caps.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "sdkconfig.h"

namespace {

bool g_ready = false;
uint8_t* g_image = nullptr;   // 320x320 upload (PSRAM)
uint8_t* g_input = nullptr;   // 128x128 CNN input (PSRAM)

// Read exactly n bytes; false if the PC goes quiet for 2 s.
bool read_exact(uint8_t* dst, size_t n) {
  while (n > 0) {
    const int got = usb_serial_jtag_read_bytes(dst, n > 4096 ? 4096 : n, pdMS_TO_TICKS(2000));
    if (got <= 0) return false;
    dst += got;
    n -= size_t(got);
  }
  return true;
}

void serve(void*) {
  unsigned count = 0;
  for (;;) {
    // Find the "CNNT" header (resynchronizes after any noise).
    uint8_t c = 0;
    int matched = 0;
    while (matched < 4) {
      if (usb_serial_jtag_read_bytes(&c, 1, portMAX_DELAY) != 1) continue;
      matched = (c == "CNNT"[matched]) ? matched + 1 : (c == 'C' ? 1 : 0);
    }
    uint8_t hdr[4];
    if (!read_exact(hdr, sizeof(hdr))) continue;
    const int cmd = hdr[0], depth = hdr[1], label = hdr[2];
    if (cmd == 0) {
      printf("CNNRES {\"ping\":true,\"kernels\":\"%s\",\"placement\":\"%s\",\"cpuMhz\":%d,"
             "\"input\":%d}\n",
             cnn_kernels(), cnn_model_location(), CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ, kCnnW);
      continue;
    }
    if (cmd != 1 || (depth != 16 && depth != 24)) {
      printf("CNNRES {\"error\":\"bad command\"}\n");
      continue;
    }
    const size_t bytes = size_t(kImgW) * kImgH * depth / 8;
    if (!read_exact(g_image, bytes)) {
      printf("CNNRES {\"error\":\"image timeout\"}\n");
      continue;
    }
    const int64_t t0 = esp_timer_get_time();
    cnn_downscale(g_image, depth, g_input);
    const int64_t t1 = esp_timer_get_time();
    CnnResult r;
    if (!cnn_classify(g_input, r)) {
      printf("CNNRES {\"error\":\"CNN failed\"}\n");
      continue;
    }
    const uint32_t crc = esp_rom_crc32_le(0, g_input, kCnnInputBytes);
    printf("CNNRES {\"n\":%u,\"label\":%d,\"class\":%d,\"scores\":[%d,%d,%d,%d],"
           "\"downscaleMs\":%.3f,\"lutMs\":%.3f,\"cnnMs\":%.3f,\"cnnCycles\":%lu,"
           "\"inputCrc\":\"%08lx\",\"stackFree\":%u}\n",
           count++, label, r.cls, r.scores[0], r.scores[1], r.scores[2], r.scores[3],
           (t1 - t0) / 1000.0, r.lut_us / 1000.0, r.invoke_us / 1000.0,
           (unsigned long)r.invoke_cycles, (unsigned long)crc,
           unsigned(uxTaskGetStackHighWaterMark(nullptr)));   // bytes never used
  }
}

}  // namespace

void test_link_init() {
  usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
  cfg.rx_buffer_size = 4096;
  cfg.tx_buffer_size = 1024;
  if (usb_serial_jtag_driver_install(&cfg) != ESP_OK) return;
  usb_serial_jtag_vfs_use_driver();
  g_ready = true;
}

void test_link_start() {
  if (!g_ready) {
    printf("Test link: USB-Serial-JTAG driver not installed\n");
    return;
  }
  g_image = static_cast<uint8_t*>(heap_caps_malloc(size_t(kImgW) * kImgH * 3, MALLOC_CAP_SPIRAM));
  g_input = static_cast<uint8_t*>(heap_caps_malloc(kCnnInputBytes, MALLOC_CAP_SPIRAM));
  if (!g_image || !g_input) {
    printf("Test link: no PSRAM for its buffers\n");
    return;
  }
  // Core 1 with the web server and the CNN; Wi-Fi stays on core 0.  Its stack
  // is in PSRAM (internal RAM is spent on the tensor arena); the task never
  // touches flash, which is what makes an external stack safe.
  if (xTaskCreatePinnedToCoreWithCaps(serve, "test_link", 8192, nullptr, 5, nullptr, 1,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
    printf("Test link: could not create its task\n");
    return;
  }
  printf("Test link: ready on the USB-Serial-JTAG port (scripts/compare_esp32_fpga.py)\n");
}
